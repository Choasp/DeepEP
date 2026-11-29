/* 功能：执行阶段四累计本地发送逻辑，用延迟搬入/乱序搬出检查片Flag、UB生命周期和逐专家字节参考。
 * 边界：CPU只验证软件执行顺序，不模拟NPU缓存、真实MTE事件或peer-memory可见性。 */
#include "ubx/local_sender_engine.h"
#include "ubx/vector_local_plan.h"
#include "ubx/vector_send_addresses.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#define CHECK(x)                                            \
    do {                                                    \
        if (!(x)) {                                         \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x); \
            std::abort();                                   \
        }                                                   \
    } while (0)
namespace {
uint64_t Address(const void* p)
{
    return reinterpret_cast<uint64_t>(p);
}
struct Region {
    uint64_t start;
    size_t bytes;
};
struct Fixture {
    uint32_t rank, bs;
    std::vector<uint32_t> routes;
    // 设备输入独立分配，长度严格为本rank的BS×K；全局数组仅用于CPU oracle。
    std::vector<uint32_t> localRoutes;
    std::vector<uint8_t> hidden, scales, weights;
    std::array<uint64_t, 16> peers{};
    std::map<uint64_t, std::vector<uint8_t>> received, expected;
    std::vector<Region> regions;
    ubx::LocalSenderLaunchArgs args{};

    Fixture(uint32_t source, uint32_t batch, const std::string& mode)
        : rank(source),
          bs(batch),
          routes(ubx::kRanks * bs * 8U),
          hidden(bs * 3584U),
          scales(bs * 128U),
          weights(bs * 32U)
    {
        // 每个peer使用不重叠的虚拟接收地址；只保存实际写入槽位，避免为CPU参考分配全稀疏区。
        for (uint32_t peer = 0U; peer < 16U; ++peer) {
            peers[peer] = 0x1000fffff000ULL + (uint64_t(peer) << 32U);
        }
        for (uint32_t token = 0U; token < bs; ++token) {
            uint32_t copies = 8U;
            if (mode == "empty") {
                copies = 0U;
            } else if (mode == "sparse") {
                copies = token % 5U == 0U && token < 30U ? 1U : 0U;
            } else if (mode == "self") {
                copies = ubx::ActiveTopology::maxHits;
            } else if (mode == "burst") {
                copies = token < bs / 2U ? 8U : 1U;
            } else if (mode == "unbalanced") {
                copies = token % 17U == 0U ? 8U : 1U;
            }
            for (uint32_t k = 0U; k < 8U; ++k) {
                uint32_t expert;
                if (mode == "masks" ? (token & (1U << k)) != 0U : k < copies) {
                    expert = mode == "self" ? rank * ubx::kExpertsPerRank + k
                                            : (rank / 16U) * (16U * ubx::kExpertsPerRank) +
                                                  (token * 7U + k) % (16U * ubx::kExpertsPerRank);
                } else {
                    expert = ((rank / 16U + 1U) % ubx::kServers) * (16U * ubx::kExpertsPerRank) + k;
                }
                routes[(rank * bs + token) * 8U + k] = expert;
            }
        }
        // 将token编号编码到字节模式，避免紧凑跨度使不同token恰好具有相同payload。
        for (size_t i = 0U; i < hidden.size(); ++i) {
            hidden[i] = uint8_t(i * 13U + i / 3584U * 7U + rank * 7U + 3U);
        }
        for (uint32_t token = 0U; token < bs; ++token) {
            for (uint32_t byte = 0U; byte < 112U; ++byte) {
                scales[token * 128U + byte] = uint8_t(byte * 17U + token * 11U + 29U);
            }
        }
        for (size_t i = 0U; i < weights.size(); ++i) {
            weights[i] = uint8_t(i * 23U + i / 32U * 17U + 71U);
        }
        localRoutes.assign(routes.begin() + rank * bs * 8U, routes.begin() + (rank + 1U) * bs * 8U);
        args = {Address(localRoutes.data()),
                Address(hidden.data()),
                Address(scales.data()),
                Address(weights.data()),
                Address(peers.data()),
                rank,
                bs};
        regions = {{Address(localRoutes.data()), localRoutes.size() * 4U},
                   {Address(hidden.data()), hidden.size()},
                   {Address(scales.data()), scales.size()},
                   {Address(weights.data()), weights.size()},
                   {Address(peers.data()), sizeof(peers)}};
        BuildReference();
    }
    // 独立参考直接遍历路由，不复用生产分核和目标地址函数。
    void BuildReference()
    {
        for (uint32_t token = 0U; token < bs; ++token) {
            for (uint32_t k = 0U; k < 8U; ++k) {
                const uint32_t expert = routes[(rank * bs + token) * 8U + k];
                if (expert / (16U * ubx::kExpertsPerRank) != rank / 16U) {
                    continue;
                }
                const uint64_t target =
                    peers[(expert / ubx::kExpertsPerRank) % 16U] +
                    ((uint64_t(expert % ubx::kExpertsPerRank) * ubx::kRanks + rank) * bs + token) * 4096U;
                std::vector<uint8_t> payload(3840U, 0U), slot(4096U, 0U);
                std::memcpy(payload.data(), hidden.data() + token * 3584U, 3584U);
                std::memcpy(payload.data() + 3584U, scales.data() + token * 128U, 112U);
                std::memcpy(payload.data() + 3712U, weights.data() + token * 32U, 32U);
                // 独立参考按480+32字节组片，不调用生产逻辑偏移函数。
                for (uint32_t part = 0U; part < 8U; ++part) {
                    std::memcpy(slot.data() + part * 512U, payload.data() + part * 480U, 480U);
                    std::fill(slot.begin() + part * 512U + 480U, slot.begin() + (part + 1U) * 512U, 0xffU);
                }
                CHECK(expected.emplace(target, std::move(slot)).second);
            }
        }
    }
    void GmRange(uint64_t address, uint32_t bytes) const
    {
        for (const auto& region : regions) {
            if (address >= region.start && address - region.start <= region.bytes &&
                bytes <= region.bytes - size_t(address - region.start)) {
                return;
            }
        }
        CHECK(false);  // 搬运必须落在已分配的源区间内。
    }
};

struct CpuIo {
    Fixture& f;
    std::vector<uint32_t> ub = std::vector<uint32_t>(ubx::kLocalWorkspaceBytes / 4U, 0xa5a5a5a5U);
    struct Pending {
        uint64_t address;
        uint32_t offset, bytes;
    };
    std::vector<Pending> pending;
    struct Input {
        uint64_t address;
        uint32_t offset, blocks, bytes, stride, padding;
    };
    std::vector<Input> inputs;
    uint32_t core, transfers = 0U, routeReads = 0U, reuses = 0U;
    std::vector<uint32_t> assigned, issued;
    std::vector<uint32_t> loadedTokens;
    explicit CpuIo(Fixture& fixture, uint32_t owner) : f(fixture), core(owner)
    {
        // 独立参考用stable_sort，不复用生产分桶/蛇形helper。
        std::vector<uint32_t> tokens, loads(f.bs, 0U);
        for (uint32_t t = 0; t < f.bs; ++t) {
            tokens.push_back(t);
            for (uint32_t k = 0; k < 8U; ++k)
                loads[t] += f.routes[(f.rank * f.bs + t) * 8U + k] / (16U * ubx::kExpertsPerRank) == f.rank / 16U;
        }
        std::stable_sort(tokens.begin(), tokens.end(), [&](uint32_t a, uint32_t b) { return loads[a] > loads[b]; });
        for (uint32_t pos = 0; pos < f.bs; ++pos) {
            const uint32_t lane = pos % (2U * ubx::kLocalCores),
                           owner = lane < ubx::kLocalCores ? lane : 2U * ubx::kLocalCores - 1U - lane;
            if (owner != core) continue;
            const uint32_t t = tokens[pos];
            for (uint32_t k = 0; k < 8U; ++k) {
                if (f.routes[(f.rank * f.bs + t) * 8U + k] / (16U * ubx::kExpertsPerRank) == f.rank / 16U)
                    assigned.push_back(t * 8U + k);
            }
        }
    }
    uint32_t PlanLocal(uint32_t bs, uint32_t rank, uint32_t owner)
    {
        return ubx::BuildLocalTaskPlan(bs, rank, owner,
                                       AscendC::LocalTensor<uint8_t>{Data(0), ubx::kLocalWorkspaceBytes});
    }
    void PlanAddresses(uint32_t count, uint32_t rank, uint32_t bs)
    {
        ubx::BuildLocalSendAddresses(AscendC::LocalTensor<uint8_t>{Data(0), ubx::kLocalWorkspaceBytes}, count, rank,
                                     bs);
    }
    uint32_t maxPrefetched = 0U;
    bool recorded[ubx::kLocalBatchTokens] = {};
    uint32_t initialized = 0U;
    void BeginTokens() {}
    void AddressesReady() {}
    void Acquire(uint32_t slot)
    {
        CHECK(slot < ubx::kLocalBatchTokens);
        if (recorded[slot]) {
            ++reuses;
            CompleteWrites(ubx::kLocalTokenOffset + slot * 4096U);
            recorded[slot] = false;
        }
    }
    void Record(uint32_t slot)
    {
        CHECK(!recorded[slot]);
        recorded[slot] = true;
    }
    void TokenLoaded(uint32_t)
    {
        maxPrefetched = std::max(maxPrefetched, uint32_t(inputs.size() / 4U));
        CHECK(inputs.size() / 4U <= 8U);
    }
    uint8_t* Data(uint32_t offset)
    {
        return reinterpret_cast<uint8_t*>(ub.data()) + offset;
    }
    void Range(uint32_t offset, uint32_t bytes)
    {
        CHECK(offset <= ubx::kLocalWorkspaceBytes && bytes <= ubx::kLocalWorkspaceBytes - offset);
    }
    uint32_t Load32(uint32_t offset)
    {
        Range(offset, 4U);
        CHECK(offset % ubx::kServers == 0U);
        return ub.at(offset / 4U);
    }
    uint64_t Load64(uint32_t offset)
    {
        Range(offset, 8U);
        uint64_t v;
        std::memcpy(&v, Data(offset), 8U);
        return v;
    }
    void InitializeToken(uint32_t offset)
    {
        Range(offset, 4096U);
        CHECK(offset % 32U == 0U);
        for (const auto& input : inputs) CHECK(input.offset < offset || input.offset >= offset + 4096U);
        // 每轮每槽仅初始化一次；毒值payload由随后的MTE2覆盖，不能靠整槽清零凑出正确结果。
        const uint32_t bit = 1U << ((offset - ubx::kLocalTokenOffset) / 4096U);
        CHECK(!(initialized & bit));
        initialized |= bit;
        for (const auto& p : pending) {
            CHECK(offset + 4096U <= p.offset || offset >= p.offset + p.bytes);
        }
        std::memset(Data(offset + 3968U), 0, 96U);
        for (uint32_t part = 0U; part < 8U; ++part) std::memset(Data(offset + part * 512U + 480U), 0xff, 32U);
    }
    void ReadTokenBlocks(uint64_t address, uint32_t offset, uint16_t blocks, uint32_t bytes, uint32_t stride,
                         uint8_t padding)
    {
        CHECK(offset % 32U == 0U);
        for (const auto& p : pending) CHECK(offset < p.offset || offset >= p.offset + p.bytes);
        f.GmRange(address, blocks * bytes);
        const uint32_t step = ((bytes + padding + 31U) & ~31U) + stride * 32U;
        Range(offset, (blocks - 1U) * step + ((bytes + padding + 31U) & ~31U));
        if (address >= f.args.hidden && address < f.args.hidden + uint64_t(f.bs) * 3584U) {
            const uint32_t token = uint32_t((address - f.args.hidden) / 3584U);
            CHECK(std::any_of(assigned.begin(), assigned.end(), [token](uint32_t slot) { return slot / 8U == token; }));
            if ((address - f.args.hidden) % 3584U == 0U) loadedTokens.push_back(token);
        }
        // 搬入延迟到本槽WaitLoad才完成；布局来自生产共享helper，不在测试中重写四条搬运参数。
        inputs.push_back({address, offset, blocks, bytes, step, padding});
    }
    void TokenInitReady(uint32_t) {}
    void WaitLoad(uint32_t slot)
    {
        const uint32_t offset = ubx::kLocalTokenOffset + slot * 4096U;
        CHECK(!inputs.empty() && inputs.size() % 4U == 0U);
        for (const auto& p : inputs) {
            if (p.offset < offset || p.offset >= offset + 4096U) continue;
            for (uint32_t block = 0U; block < p.blocks; ++block) {
                auto* dst = Data(p.offset + block * p.stride);
                std::memcpy(dst, reinterpret_cast<const void*>(p.address + block * p.bytes), p.bytes);
                const uint32_t aligned = (p.bytes + p.padding + 31U) & ~31U;
                // 未显式补零的对齐尾部使用毒值，不能依赖初始化后DMA未触碰这些字节。
                std::memset(dst + p.bytes, p.padding ? 0 : 0xa7, aligned - p.bytes);
            }
        }
        inputs.erase(std::remove_if(inputs.begin(), inputs.end(),
                                    [&](const Input& p) { return p.offset >= offset && p.offset < offset + 4096U; }),
                     inputs.end());
    }
    void Read(uint64_t address, uint32_t offset, uint32_t bytes)
    {
        CHECK(pending.empty());
        Range(offset, bytes);
        CHECK(offset % 32U == 0U);
        f.GmRange(address, bytes);
        std::memcpy(Data(offset), reinterpret_cast<const void*>(address), bytes);
        if (offset == ubx::kLocalRouteOffset) {
            ++routeReads;
            CHECK(address == Address(f.localRoutes.data()) && address == f.args.expertIds);
            CHECK(bytes == f.bs * 32U);
        }
    }
    void ReadVector(uint64_t address, uint32_t offset, uint32_t bytes)
    {
        Read(address, offset, bytes);
    }
    template <class Trace>
    void Issue(uint64_t address, uint32_t offset, uint32_t bytes, Trace&, uint32_t token, uint32_t route,
               uint32_t fragment)
    {
        for (const auto& input : inputs) CHECK(input.offset < offset || input.offset >= offset + bytes);
        CHECK(!recorded[(offset - ubx::kLocalTokenOffset) / 4096U]);
        Range(offset, bytes);
        CHECK(offset % 32U == 0U);
        CHECK(bytes == 4096U && address % 4096U == 0U && fragment == 0U);
        CHECK(f.expected.count(address) == 1U);
        CHECK(std::find(assigned.begin(), assigned.end(), token * 8U + route) != assigned.end());
        issued.push_back(token * 8U + route);
        for (uint32_t part = 0U; part < 8U; ++part) {
            for (uint32_t i = 480U; i < 512U; ++i) {
                CHECK(Data(offset)[part * 512U + i] == 0xffU);
            }
        }
        ++transfers;
        pending.push_back({address, offset, bytes});
    }
    void CompleteWrites(uint32_t offset = UINT32_MAX)
    {
        // 一条4096 B命令仍模拟内部512 B片逆序到达；末片先到不能认定整个token就绪。
        // 到核结束才读取源UB，仍能发现前序MTE尚未读完就覆盖缓冲的错误。
        for (auto it = pending.rbegin(); it != pending.rend(); ++it) {
            const auto& p = *it;
            if (offset != UINT32_MAX && p.offset != offset) continue;
            auto& slot = f.received[p.address];
            if (slot.empty()) {
                slot.resize(4096U, 0U);
            }
            const auto& expected = f.expected.at(p.address);
            for (uint32_t remaining = 8U; remaining != 0U; --remaining) {
                const uint32_t part = (remaining - 1U) * 512U;
                std::memcpy(slot.data() + part, Data(p.offset + part), 512U);
                CHECK(std::equal(slot.begin() + part, slot.begin() + part + 512U, expected.begin() + part));
                bool ready = true;
                for (uint32_t fragment = 0U; fragment < 8U; ++fragment) {
                    for (uint32_t i = 480U; i < 512U; ++i) {
                        ready &= slot[fragment * 512U + i] == 0xffU;
                    }
                }
                if (part == 7U * 512U) {
                    CHECK(!ready);
                }
                if (ready) {
                    CHECK(slot == expected);
                }
            }
        }
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](const Pending& p) { return offset == UINT32_MAX || p.offset == offset; }),
                      pending.end());
    }
};

// 同槽复用前延迟MTE3读取所有专家源；Flag/padding只初始化一次，后续MTE2直接覆盖payload。
void TestSlotReuse()
{
    Fixture f(0U, 32U, "multi");
    CpuIo sender(f, 0U);
    ubx::NoSenderProfile trace;
    sender.Read(f.args.expertIds, ubx::kLocalRouteOffset, f.bs * 32U);
    sender.Read(f.args.recvBases, ubx::kLocalPeerBases, 16U * 8U);
    const uint32_t count = sender.PlanLocal(f.bs, f.rank, 0U);
    sender.PlanAddresses(count, f.rank, f.bs);
    const uint32_t first = sender.assigned.front() / 8U, last = sender.assigned.back() / 8U;
    CHECK(first != last);
    sender.InitializeToken(ubx::kLocalTokenOffset);
    sender.TokenInitReady(0U);
    for (uint32_t token : {first, last}) {
        sender.Acquire(0U);
        ubx::ReadLocalToken(sender, f.args, token, ubx::kLocalTokenOffset);
        sender.TokenLoaded(0U);
        sender.WaitLoad(0U);
        for (uint32_t task = 0U; task < count; ++task)
            if (sender.assigned[task] / 8U == token) {
                sender.ub[(ubx::kLocalSendBuffers + task * 4U) / 4U] = ubx::kLocalTokenOffset;
                ubx::IssueLocalTask(sender, task, trace);
            }
        sender.Record(0U);
    }
    auto expected = sender.assigned;
    expected.erase(std::remove_if(expected.begin(), expected.end(),
                                  [&](uint32_t slot) { return slot / 8U != first && slot / 8U != last; }),
                   expected.end());
    sender.CompleteWrites();
    CHECK(sender.reuses == 1U && sender.issued == expected);
}

void Run(uint32_t rank, uint32_t bs, const std::string& mode)
{
    Fixture f(rank, bs, mode);
    uint32_t totalTransfers = 0U;
    std::vector<uint32_t> reads(bs, 0U);
    // 从尾核开始执行，各核独立生成发送任务。
    for (uint32_t n = 0U; n < ubx::kLocalCores; ++n) {
        CpuIo sender(f, ubx::kLocalCores - 1U - n);
        ubx::SendLocalTokens(sender, f.args, ubx::kLocalCores - 1U - n);
        CHECK(sender.routeReads == 1U && sender.issued == sender.assigned);
        std::vector<uint32_t> tokens;
        for (auto slot : sender.assigned)
            if (tokens.empty() || tokens.back() != slot / 8U) tokens.push_back(slot / 8U);
        CHECK(sender.loadedTokens == tokens && tokens.size() <= bs / ubx::kLocalCores);
        for (uint32_t token : tokens) ++reads[token];
        CHECK(sender.reuses == (tokens.size() > 8U ? tokens.size() - 8U : 0U));
        CHECK(sender.initialized == (1U << std::min(tokens.size(), size_t(8U))) - 1U);
        if (tokens.size() >= 8U) CHECK(sender.maxPrefetched == 8U);
        // 引擎返回时末片仍在途；测试外层模拟kernel/stream结束，不在发送循环增加等待。
        sender.CompleteWrites();
        totalTransfers += sender.transfers;
    }
    CHECK(f.received == f.expected && totalTransfers == f.expected.size());
    for (uint32_t t = 0; t < bs; ++t) {
        bool local = false;
        for (uint32_t k = 0; k < 8U; ++k)
            local |= f.routes[(rank * bs + t) * 8U + k] / (16U * ubx::kExpertsPerRank) == rank / 16U;
        CHECK(reads[t] == uint32_t(local));  // 零任务不读，非零token全局只读取一次。
    }
    // 消费后清完8个片Flag，再发送下一轮；保留payload以检查下一轮覆盖与复位。
    for (auto& slot : f.received) {
        for (uint32_t part = 0U; part < 8U; ++part) {
            std::fill(slot.second.begin() + part * 512U + 480U, slot.second.begin() + (part + 1U) * 512U, 0U);
        }
    }
    f.hidden[0] ^= 0x5aU;
    f.expected.clear();
    f.BuildReference();
    for (uint32_t core = 0U; core < ubx::kLocalCores; ++core) {
        CpuIo sender(f, core);
        ubx::SendLocalTokens(sender, f.args, core);
        sender.CompleteWrites();
    }
    CHECK(f.received == f.expected);
}
}  // namespace
int main()
{
    TestSlotReuse();
    CHECK(ubx::kLocalWorkspaceBytes == 57U * 1024U && ubx::kLocalBatchTokens == 8U);
    CHECK(ubx::LocalRecvBytes(128U) == 192U * 1024U * 1024U);
    CHECK(ubx::ValidLocalConfig((ubx::kRanks - 1U), 256U));
    for (uint32_t rank : {0U, 15U, 16U, (ubx::kRanks - 1U)}) {
        for (uint32_t bs : {32U, 64U, 128U, 256U}) {
            for (const char* mode : {"empty", "sparse", "self", "multi", "unbalanced", "burst", "masks"}) {
                Run(rank, bs, mode);
            }
        }
    }
    std::puts("stage4 local: four-copy input, routing, slot bytes, delayed output, UB bounds and reuse passed");
}
