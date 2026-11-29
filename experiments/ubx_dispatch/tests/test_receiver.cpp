/* 功能：以独立核分段/行序参考检查真实SIMD规划与接收主循环，延迟读取UB保护实际生命周期。 */
#include "stubs/kernel_operator.h"
#include "ubx/receiver_engine.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <map>
#include <random>
#include <set>
#include <vector>
#define CHECK(x)                                            \
    do {                                                    \
        if (!(x)) {                                         \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x); \
            std::abort();                                   \
        }                                                   \
    } while (0)
namespace {
uint64_t Addr(const void* p)
{
    return reinterpret_cast<uint64_t>(p);
}
constexpr uint64_t kRecv = 0x100000000ULL, kOut = 0x200000000ULL;
struct Entry {
    uint32_t source, mask = 0;
    std::array<uint32_t, ubx::kExpertsPerRank> k{}, row{};
};
struct Reference {
    uint32_t bs, rank, mode;
    std::vector<uint32_t> routes;
    std::array<uint32_t, ubx::kExpertsPerRank> counts{};
    std::array<uint32_t, ubx::kReceiverCores> ends{};
    std::array<std::map<uint32_t, Entry>, ubx::kReceiverCores> own;
    std::vector<std::pair<uint32_t, uint32_t>> rows;
    Reference(uint32_t b, uint32_t m) : bs(b), rank(19U), mode(m), routes(ubx::kRanks * b * 8U, UINT32_MAX)
    {
        std::mt19937 rng(721U + b + mode);
        for (uint32_t i = 0U; i < ubx::kRanks * b; ++i) {
            // 十二次到达分别含1/2/3/4条，超过四组回绕；单源归属便于独立核验短批。
            if (mode == 5U) {
                if (i / b < 16U && i % b < 30U) {
                    uint32_t token = i % b, expert = 0U;
                    while (token >= expert % 4U + 1U) {
                        token -= expert % 4U + 1U;
                        ++expert;
                    }
                    routes[i * 8U] = rank * ubx::kExpertsPerRank + expert;
                }
                continue;
            }
            std::array<uint32_t, 8> choices{};
            for (uint32_t k = 0U; k < 8U; ++k) choices[k] = k;
            std::shuffle(choices.begin(), choices.end(), rng);
            // 2×2实测拓扑只启用0/1/16/17；其余整块为空，必须保持全局源号和专家前缀。
            const uint32_t sourceRank = i / b;
            if (mode == 4U && sourceRank != 0U && sourceRank != 1U && sourceRank != 16U && sourceRank != 17U) continue;
            const uint32_t hits = mode == 0U                   ? 0U
                                  : mode == 1U                 ? ubx::ActiveTopology::maxHits
                                  : (mode == 2U || mode == 4U) ? rng() % (ubx::ActiveTopology::maxHits + 1U)
                                                               : 1U;
            std::array<uint32_t, ubx::kExpertsPerRank> experts{};
            for (uint32_t e = 0U; e < experts.size(); ++e) experts[e] = e;
            std::shuffle(experts.begin(), experts.end(), rng);
            for (uint32_t e = 0U; e < hits; ++e) routes[i * 8U + choices[e]] = rank * ubx::kExpertsPerRank + experts[e];
        }
        // 独立枚举核/expert/server/token/top-k，输出按核连续，每核只处理同lane两源。
        for (uint32_t core = 0U; core < ubx::kReceiverCores; ++core) {
            for (uint32_t e = 0U; e < ubx::kExpertsPerRank; ++e)
                for (uint32_t server = 0U; server < 2U; ++server)
                    for (uint32_t token = 0U; token < b; ++token)
                        for (uint32_t k = 0U; k < 8U; ++k) {
                            const uint32_t i = (server * 16U + core) * b + token;
                            if (routes[i * 8U + k] != rank * ubx::kExpertsPerRank + e) continue;
                            Entry task;
                            task.source = i;
                            task.mask = 1U << e;
                            task.k[e] = k;
                            task.row[e] = rows.size();
                            own[core].emplace(e * ubx::kRanks * b + i, task);
                            rows.push_back({i, e});
                            ++counts[e];
                        }
            ends[core] = rows.size();
        }
    }
};
// 共享GM替身只用锁保护CPU字节访问；不模拟NPU缓存/异步事件，调用方初始化规划ready。
struct Exchange {
    std::vector<uint8_t> storage;
    uint64_t address;
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<uint32_t> routeOwners;
    uint32_t arrived = 0U, finishedPlans = 0U;
    std::array<ubx::OutputSegment, ubx::kReceiverCores> segments{};
    std::array<bool, ubx::kReceiverCores> published{};
    bool delayConsume = false;
    explicit Exchange(uint32_t bs)
        : storage(ubx::ReceiverPlanBytes(bs) + 64U, 0U),
          address((Addr(storage.data()) + 31U) & ~uint64_t(31U)),
          routeOwners(ubx::kRanks * bs, 0U)
    {
    }
    void VerifyRoutes() const
    {
        for (auto count : routeOwners) CHECK(count == 0U);  // EP32规划不触碰GM全局路由。
    }
};
struct Io {
    AscendC::LocalTensor<uint8_t> w;
    const Reference& ref;
    uint32_t core;
    bool late;
    Exchange& exchange;
    bool delayed = false;
    uint32_t loads = 0U, consumedLoads = 0U, maxPrefetched = 0U, reuses = 0U, partialReuses = 0U, routeReads = 0U,
             routeBytes = 0U;
    struct Copy {
        uint64_t address;
        uint32_t offset, rows;
    };
    std::vector<Copy> copies;
    // 搬入延迟到Vector消费；保留输出描述符，验证逐条计算及事件复用不覆盖在途输出。
    struct Inbound {
        uint32_t source, offset, channel;
    };
    std::vector<Inbound> inbound;
    size_t drained = 0U;
    uint32_t pending = 0U;
    std::array<size_t, ubx::kReceiverGroups> groupEnd{};
    std::array<uint32_t, ubx::kReceiverLoadChannels> loadOwner{};
    uint32_t outputCount = 0U;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> probes;
    std::set<uint32_t> loaded, outputRows, outputTasks;
    Io(AscendC::LocalTensor<uint8_t> t, const Reference& r, uint32_t c, bool l, Exchange& x)
        : w(t), ref(r), core(c), late(l), exchange(x)
    {
        loadOwner.fill(ubx::kReceiverGroups);
        // 只提供本核两个源的紧凑快照；其他路由不存在，避免算法偷偷依赖全局数据。
        for (uint32_t server = 0U; server < 2U; ++server)
            std::memcpy(reinterpret_cast<void*>(w.GetPhyAddr() + server * ref.bs * 32U),
                        ref.routes.data() + (server * 16U + core) * ref.bs * 8U, ref.bs * 32U);
    }
    void Write(uint64_t a, uint32_t o, uint32_t n)
    {
        // 只允许发布本核描述符，且所有异步搬出均已实际读取UB并完成。
        CHECK(a == Addr(&exchange.segments[core]) && n == sizeof(ubx::OutputSegment));
        CHECK(drained == copies.size() && !pending && !exchange.published[core]);
        ubx::OutputSegment descriptor{};
        std::memcpy(&descriptor, reinterpret_cast<void*>(w.GetPhyAddr() + o), n);
        const uint64_t begin = kOut + uint64_t(core) * ubx::ReceiverSegmentRows(ref.bs) * ubx::kReceiverRowBytes;
        CHECK(descriptor.begin == begin && descriptor.end == begin + uint64_t(loads) * ubx::kReceiverRowBytes);
        CHECK(descriptor.reserved[0] == 0U && descriptor.reserved[1] == 0U);
        std::lock_guard<std::mutex> lock(exchange.mutex);
        exchange.segments[core] = descriptor;
        exchange.published[core] = true;
    }
    void ScalarToVector() {}
    void VectorToScalar() {}
    void VectorToMte2() {}
    void Mte2ToVector() {}
    void Mte2ToScalar() {}
    uint32_t Gate(uint32_t e) const
    {
        return late ? (ref.mode == 5U ? e + 1U : (e == 0U ? 4U : 2U)) : 1U;
    }
    void Sample(uint64_t a, uint32_t o)
    {
        if (exchange.delayConsume && core == ubx::kReceiverCores - 1U && !delayed) {
            std::unique_lock<std::mutex> lock(exchange.mutex);
            CHECK(exchange.changed.wait_for(lock, std::chrono::seconds(30),
                                            [&] { return exchange.arrived == ubx::kReceiverCores - 1U; }));
            // 末核尚未读取任何payload，其他核已经独立写完并发布有效区间。
            for (uint32_t c = 0U; c < ubx::kReceiverCores - 1U; ++c) CHECK(exchange.published[c]);
            delayed = true;
        }
        const uint32_t slot = uint32_t((a - kRecv) / 4096U), e = slot / (ubx::kRanks * ref.bs),
                       i = slot % (ubx::kRanks * ref.bs);
        CHECK(ref.own[core].count(slot));
        // 本专家任务已触发搬入后，此任务不再采样，包括最后输出之后的尾段。
        CHECK(!loaded.count(slot));
        const uint32_t call = ++probes[{i, e}];
        std::memset(reinterpret_cast<void*>(w.GetPhyAddr() + o), 255, 256U);
        // 任选一片仅最后一个字未到：所有片、所有32 B都必须被检查。
        if (call < Gate(e)) w[o + ((i + e) % 8U) * 32U + 28U].ReinterpretCast<uint32_t>().SetValue(0U, 0U);
    }
    static uint32_t Weight(uint32_t i, uint32_t k)
    {
        return 0x3f000000U + i * 8U + k;
    }
    static uint8_t Byte(uint32_t i, uint32_t b)
    {
        return uint8_t((i * 13U + b * 7U) % 251U);
    }
    void Drain(size_t end)
    {
        for (; drained < end; ++drained) {
            const auto c = copies[drained];
            CHECK(c.address >= kOut && (c.address - kOut) % ubx::kReceiverRowBytes == 0U);
            for (uint32_t index = 0U; index < c.rows; ++index) {
                const uint32_t row = uint32_t((c.address - kOut) / ubx::kReceiverRowBytes) + index;
                CHECK(outputRows.insert(row).second);
                const auto* p = reinterpret_cast<const uint8_t*>(w.GetPhyAddr() + c.offset + index * ubx::kSlotBytes);
                std::array<uint32_t, 4> tail{};
                std::memcpy(tail.data(), p + ubx::kReceiverIdentityOffset, 16U);
                CHECK(row >= core * ubx::ReceiverSegmentRows(ref.bs) &&
                      row < core * ubx::ReceiverSegmentRows(ref.bs) + ref.own[core].size());
                CHECK(tail[1] < ubx::kRanks && tail[2] < ref.bs && tail[0] >= ref.rank * ubx::kExpertsPerRank);
                const uint32_t i = tail[1] * ref.bs + tail[2], e = tail[0] - ref.rank * ubx::kExpertsPerRank;
                const uint32_t task = e * ubx::kRanks * ref.bs + i;
                CHECK(ref.own[core].count(task) && outputTasks.insert(task).second);
                const uint32_t k = ref.own[core].at(task).k[e];
                // 全部payload（含八个weights）原位保留；身份之外的尾部不应被Vector清零。
                for (uint32_t b = 0U; b < 3712U; ++b) CHECK(p[b] == Byte(i, b));
                for (uint32_t j = 0U; j < 8U; ++j) {
                    uint32_t weight;
                    std::memcpy(&weight, p + 3712U + 4U * j, 4U);
                    CHECK(weight == Weight(i, j));
                }
                CHECK(tail[0] == ref.rank * ubx::kExpertsPerRank + e && tail[1] == i / ref.bs &&
                      tail[2] == i % ref.bs && tail[3] == k);
                for (uint32_t b = 3760U; b < 3840U; ++b) CHECK(p[b] == Byte(i, b));
            }
        }
    }
    void Acquire(uint32_t group)
    {
        if (pending & (1U << group)) {
            // 模拟MTE3顺序完成到本组即可，后续组保持在途，禁止退化成全部排空。
            if (groupEnd[group] < copies.size()) ++partialReuses;
            Drain(groupEnd[group]);
            pending &= ~(1U << group);
            ++reuses;
            for (auto& owner : loadOwner)
                if (owner == group) owner = ubx::kReceiverGroups;
        }
    }
    void Load(uint64_t a, uint32_t o, uint32_t channel)
    {
        const uint32_t slot = uint32_t((a - kRecv) / 4096U), e = slot / (ubx::kRanks * ref.bs),
                       i = slot % (ubx::kRanks * ref.bs);
        CHECK(channel == loads % ubx::kReceiverLoadChannels);
        if (loadOwner[channel] < ubx::kReceiverGroups) Acquire(loadOwner[channel]);
        loadOwner[channel] = o / (ubx::kReceiverBatchRows * ubx::kSlotBytes);
        CHECK(!(pending & (1U << (o / (ubx::kReceiverBatchRows * ubx::kSlotBytes)))));
        for (size_t n = drained; n < copies.size(); ++n)
            CHECK(o < copies[n].offset || o >= copies[n].offset + copies[n].rows * ubx::kSlotBytes);
        CHECK(probes.at({i, e}) >= Gate(e) && loaded.insert(slot).second);
        ++loads;
        inbound.push_back({i, o, channel});
        maxPrefetched = std::max(maxPrefetched, loads - consumedLoads);
        CHECK(loads - consumedLoads == 1U);
    }
    void WaitLoad(uint32_t channel)
    {
        CHECK(consumedLoads < inbound.size());
        const auto copy = inbound[consumedLoads++];
        CHECK(copy.channel == channel);
        const uint32_t i = copy.source, o = copy.offset;
        auto* p = reinterpret_cast<uint8_t*>(w.GetPhyAddr() + o);
        for (uint32_t b = 0U; b < 3840U; ++b) p[b] = Byte(i, b);
        for (uint32_t k = 0U; k < 8U; ++k) w[o + 3712U + 4U * k].ReinterpretCast<uint32_t>().SetValue(0U, Weight(i, k));
    }
    void BeforeTail() {}
    void BeginTokens() {}
    void SampleToVector() {}
    void Output(uint64_t a, uint32_t offset, uint32_t count)
    {
        CHECK(count >= 1U && count <= ubx::kReceiverBatchRows);
        CHECK(a == kOut + uint64_t(core * ubx::ReceiverSegmentRows(ref.bs) + outputCount) * ubx::kReceiverRowBytes);
        CHECK(offset == (copies.size() % ubx::kReceiverGroups) * ubx::kReceiverBatchRows * ubx::kSlotBytes);
        CHECK(consumedLoads == outputCount + count);
        copies.push_back({a, offset, count});
        outputCount += count;
    }
    void Record(uint32_t group)
    {
        CHECK(!(pending & (1U << group)) && copies.back().offset == group * ubx::kReceiverBatchRows * ubx::kSlotBytes);
        groupEnd[group] = copies.size();
        pending |= 1U << group;
    }
    void Finish()
    {
        CHECK(consumedLoads == loads);
        Drain(copies.size());
        pending = 0U;
    }
    void WaitRound(uint32_t status)
    {
        CHECK(drained == copies.size());
        if (!status) CHECK(loaded.size() == ref.own[core].size());
        std::unique_lock<std::mutex> lock(exchange.mutex);
        ++exchange.arrived;
        exchange.changed.notify_all();
        CHECK(exchange.changed.wait_for(lock, std::chrono::seconds(30),
                                        [&] { return exchange.arrived == ubx::kReceiverCores; }));
    }
    void Flush() {}
};
ubx::ReceiverLaunchArgs Args(const Reference& ref, Exchange& exchange)
{
    ubx::ReceiverLaunchArgs a{};
    a.rank = ref.rank;
    a.bs = ref.bs;
    a.recvBuffer = kRecv;
    a.output = kOut;
    a.capacityRows = ubx::ReceiverSegmentRows(ref.bs);
    a.outputSegments = Addr(exchange.segments.data());
    a.planWorkspace = exchange.address;
    return a;
}
void Plan(uint32_t bs, uint32_t mode)
{
    Reference ref(bs, mode);
    Exchange exchange(bs);
    const auto args = Args(ref, exchange);
    const ubx::ReceiverUbLayout layout(bs);
    std::vector<std::thread> threads;
    for (uint32_t c = 0U; c < ubx::kReceiverCores; ++c)
        threads.emplace_back([&, c] {
            alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes + 32U> storage;
            storage.fill(0xa5);
            AscendC::LocalTensor<uint8_t> w(storage.data(), layout.bytes);
            // 核0延迟至其他15核全部规划完成，证明后续核不依赖核0的计数。
            if (mode == 3U && c == 0U) {
                std::unique_lock<std::mutex> lock(exchange.mutex);
                CHECK(exchange.changed.wait_for(lock, std::chrono::seconds(30),
                                                [&] { return exchange.finishedPlans == ubx::kReceiverCores - 1U; }));
            }
            // 最后一核尚未启动时，核0也必须能完成规划；旧全体ready汇合会在此超时。
            if (mode == 4U && c == ubx::kReceiverCores - 1U) {
                std::unique_lock<std::mutex> lock(exchange.mutex);
                CHECK(exchange.changed.wait_for(lock, std::chrono::seconds(30),
                                                [&] { return exchange.finishedPlans > 0U; }));
            }
            Io io(w, ref, c, false, exchange);
            uint32_t groups = 0;
            CHECK(ubx::BuildReceiverLocalPlan(io, args, c, w, groups) == 0U);
            CHECK(groups == ref.own[c].size());
            auto expected = ref.own[c];
            const auto dir = w[layout.directory].ReinterpretCast<uint32_t>();
            for (uint32_t d = 0U; d < groups; ++d) {
                const uint32_t record = d * ubx::kReceiverRecordWords, input = dir.GetValue(record);
                const auto it = expected.find(input);
                CHECK(it != expected.end());
                const uint32_t e = input / (ubx::kRanks * bs);
                CHECK(dir.GetValue(record + 1U) == it->second.row[e] - (c ? ref.ends[c - 1U] : 0U));
                CHECK(dir.GetValue(record + 2U) == it->second.source);
                CHECK(dir.GetValue(record + 3U) == it->second.k[e]);
                CHECK(w[layout.pending].ReinterpretCast<uint32_t>().GetValue(d) == d);
                expected.erase(it);
            }
            CHECK(expected.empty());
            {
                std::lock_guard<std::mutex> lock(exchange.mutex);
                ++exchange.finishedPlans;
                exchange.changed.notify_all();
            }
            for (uint32_t i = layout.bytes; i < storage.size(); ++i) CHECK(storage[i] == 0xa5);
        });
    for (auto& thread : threads) thread.join();
    exchange.VerifyRoutes();
}
void Engine(uint32_t bs, uint32_t mode, bool late)
{
    Reference ref(bs, mode);
    Exchange exchange(bs);
    exchange.delayConsume = mode == 3U;
    auto a = Args(ref, exchange);
    const ubx::ReceiverUbLayout layout(bs);
    std::array<std::set<uint32_t>, ubx::kReceiverCores> rows;
    std::array<uint32_t, ubx::kReceiverCores> status{};
    std::array<bool, ubx::kReceiverCores> reused{};
    std::vector<std::thread> threads;
    for (uint32_t c = 0U; c < ubx::kReceiverCores; ++c)
        threads.emplace_back([&, c] {
            alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes> storage{};
            AscendC::LocalTensor<uint8_t> w(storage.data(), layout.bytes);
            Io io(w, ref, c, late, exchange);
            status[c] = ubx::RunReceiver(io, a, c, w);
            CHECK(io.loads == ref.own[c].size());
            CHECK(io.routeReads == 0U && io.routeBytes == 0U);
            if (mode == 1U) {
                CHECK(io.maxPrefetched == 1U);
                CHECK(io.partialReuses > 0U);
            }
            if (mode == 5U) {
                CHECK(io.copies.size() == 12U && io.reuses > 0U);
                for (uint32_t batch = 0U; batch < 12U; ++batch) CHECK(io.copies[batch].rows == batch % 4U + 1U);
            }
            rows[c] = io.outputRows;
            reused[c] = io.reuses > 0U;
            for (uint32_t i = layout.bytes; i < storage.size(); ++i) CHECK(storage[i] == 0U);
            CHECK(io.loads == io.outputRows.size() && io.loads == io.outputTasks.size());
            // 已完成任务不得再次采样；Sample中的loaded检查覆盖所有后续轮次。
            if (late)
                for (const auto& task : ref.own[c]) {
                    const uint32_t e = task.first / (ubx::kRanks * bs), source = task.second.source;
                    CHECK(io.probes.at({source, e}) == io.Gate(e));
                }
        });
    for (auto& thread : threads) thread.join();
    exchange.VerifyRoutes();
    std::set<uint32_t> all;
    for (uint32_t c = 0U; c < ubx::kReceiverCores; ++c) {
        CHECK(status[c] == 0U);
        for (auto row : rows[c]) CHECK(all.insert(row).second);
    }
    CHECK(all.size() == ref.rows.size());
    if (bs == 128U && mode) CHECK(std::find(reused.begin(), reused.end(), true) != reused.end());
    for (uint32_t c = 0U; c < ubx::kReceiverCores; ++c) {
        CHECK(exchange.published[c]);
        CHECK(exchange.segments[c].end - exchange.segments[c].begin == ref.own[c].size() * ubx::kReceiverRowBytes);
    }
}
// 容量不足在payload搬运之前失败，不能发布成功描述符或修改其他核输出。
void CapacityFailure()
{
    Reference ref(32U, 1U);
    Exchange exchange(32U);
    auto args = Args(ref, exchange);
    args.capacityRows = ubx::ReceiverSegmentRows(32U) - 1U;
    alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes> storage{};
    AscendC::LocalTensor<uint8_t> w(storage.data(), ubx::ReceiverUbLayout(32U).bytes);
    Io io(w, ref, 15U, false, exchange);
    uint32_t tasks = 0U;
    CHECK(ubx::RunReceiverWork(io, args, 15U, w, tasks, ubx::NoSenderProfile{}) == 1U);
    io.Finish();
    CHECK(tasks == ubx::ReceiverSegmentRows(32U) && io.loads == 0U && io.copies.empty());
    CHECK(std::none_of(exchange.published.begin(), exchange.published.end(), [](bool v) { return v; }));
}

}  // namespace
int main()
{
    // 元数据仍按BS紧排，token保留16槽；更大BS不能覆盖规划/采样区域。
    for (uint32_t bs : {32U, 64U, 128U}) {
        const ubx::ReceiverUbLayout layout(bs);
        CHECK(layout.capacity == 2U * bs * 8U);
        CHECK(layout.directory + layout.capacity * 16U == layout.control);
        CHECK(layout.bytes == layout.pending + layout.metadataBytes);
        CHECK(layout.bytes <= ubx::kReceiverWorkspaceBudget);
        CHECK(layout.slots + bs * 32U <= layout.mask);
    }
    CHECK(ubx::ReceiverUbLayout(32U).tokenSlots == 16U);
    for (uint32_t bs : {32U, 64U, 128U})
        for (uint32_t mode : {0U, 1U, 2U, 3U, 4U}) Plan(bs, mode);
    CapacityFailure();
    Engine(32U, 0U, false);
    Engine(32U, 1U, true);
    Engine(32U, 5U, true);
    Engine(128U, 2U, true);
    Engine(128U, 3U, false);
    std::puts(
        "receiver independent segments, no predecessor dependency, expert-labelled tasks and output-only drain: PASS");
}
