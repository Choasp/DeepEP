/* 功能：执行生产向量规划/中转主循环，独立核对源身份、包尾、专家分配、完整 Flag 与延迟读取 UB。 */
#include "stubs/kernel_operator.h"
#include "ubx/relay_engine.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>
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
// 每个对端大组取与本卡组内序号相同的源 lane。
void PrepareRoutes(const AscendC::LocalTensor<uint8_t>& w, const std::vector<uint32_t>& routes, uint32_t rank,
                   uint32_t bs)
{
    const uint32_t source = (rank / 16U) ^ 1U;
    for (uint32_t group = 0U; group < 2U; ++group) {
        const uint32_t peer = source * 16U + group * 8U + rank % 8U;
        std::memcpy(reinterpret_cast<void*>(w.GetPhyAddr() + ubx::kRelayRoutesOffset + group * ubx::kFullRouteBytes),
                    routes.data() + peer * bs * 8U, bs * 32U);
    }
}
struct Io {
    AscendC::LocalTensor<uint8_t> w;
    uint64_t relay;
    uint32_t bs;
    bool delayed;
    uint64_t ticks = 0;
    struct Copy {
        uint64_t address;
        uint32_t offset;
    };
    std::vector<Copy> copies;
    std::array<size_t, 8> fence{};
    std::array<bool, 8> pending{};
    std::map<uint64_t, std::array<uint8_t, 512>> expected;
    std::set<uint64_t> seen;
    std::map<uint64_t, uint32_t> probes;
    size_t drained = 0;
    uint32_t reuseWaits = 0, maxPrefetched = 0;
    struct Inbound {
        uint64_t address;
        uint32_t offset, kind;
    };
    std::vector<Inbound> inbound;
    size_t consumed = 0U;
    void BeginTokens() {}
    void SampleToVector() {}
    void BeforeTail() {}
    Io(AscendC::LocalTensor<uint8_t> ub, uint64_t r, uint32_t b, bool d) : w(ub), relay(r), bs(b), delayed(d) {}
    uint64_t Now()
    {
        return ++ticks;
    }
    void Read(uint64_t a, uint32_t o, uint32_t n)
    {
        std::memcpy(reinterpret_cast<void*>(w.GetPhyAddr() + o), reinterpret_cast<void*>(a), n);
    }
    void ReadVector(uint64_t a, uint32_t o, uint32_t n)
    {
        Read(a, o, n);
    }
    void ScalarToVector() {}
    void VectorToScalar() {}
    void VectorToMte2() {}
    void Mte2ToVector() {}
    void VectorToMte3() {}
    void CopyIn(uint64_t a, uint32_t o, uint32_t n)  // codespell:ignore copyin
    {
        CHECK(n == 32U && ((a - relay) % 3776U == 3744U || (a - relay) % 3776U == 3712U));
        Read(a, o, n);
        // 前两次返回缺一个字的片尾，防止只测首字或把任意非零误当完整 Flag。
        if (delayed && ++probes[a] < 3U) w[o + 28U].ReinterpretCast<uint32_t>().SetValue(0U, 0U);
    }
    void Drain(size_t end)
    {
        for (; drained < end; ++drained) {
            const auto& c = copies[drained];
            // 每条命令覆盖完整槽；继续逐片对照独立oracle，延迟读源以检查UB复用。
            for (uint32_t f = 0U; f < 8U; ++f) {
                const uint64_t address = c.address + f * 512U;
                const auto found = expected.find(address);
                CHECK(found != expected.end() && seen.insert(address).second);
                CHECK(std::memcmp(reinterpret_cast<const void*>(w.GetPhyAddr() + c.offset + f * 512U),
                                  found->second.data(), 512) == 0);
            }
        }
    }
    void Acquire(uint32_t slot)
    {
        CHECK(slot < 8U);
        if (pending[slot]) {
            Drain(fence[slot]);
            pending[slot] = false;
            ++reuseWaits;
        }
    }
    void Load(uint64_t a, uint32_t o, uint32_t slot, uint32_t kind)
    {
        CHECK(slot < 8U && o == slot * 4096U);
        for (size_t i = drained; i < copies.size(); ++i) CHECK(copies[i].offset != o);
        inbound.push_back({a, o, kind});
        maxPrefetched = std::max(maxPrefetched, uint32_t(inbound.size() - consumed));
        CHECK(inbound.size() - consumed <= 8U);
    }
    void WaitLoad(uint32_t slot)
    {
        const auto input = inbound.at(consumed++);
        const uint64_t a = input.address;
        const uint32_t o = input.offset;
        CHECK(o == slot * 4096U);
        if (input.kind == ubx::kRelaySingle) {
            for (uint32_t f = 0; f < 7; ++f) Read(a + f * 480U, o + f * 512U, 480U);
            Read(a + 3360U, o + 3584U, 384U);
        } else {
            const uint32_t token = input.kind == ubx::kRelayDoubleSecond ? 1U : 0U;
            const uint64_t hidden = a + token * 3584U;
            for (uint32_t f = 0; f < 7; ++f) Read(hidden + f * 480U, o + f * 512U, 480U);
            Read(hidden + 3360U, o + 3584U, 224U);
            Read(a + 7168U + token * 128U, o + 3808U, 128U);
            Read(a + 7424U + token * 32U, o + 3936U, 32U);
        }
    }
    void Issue(uint64_t a, uint32_t o)
    {
        copies.push_back({a, o});
    }
    void Record(uint32_t g)
    {
        CHECK(!pending[g]);
        pending[g] = true;
        fence[g] = copies.size();
    }
    void Armed(uint64_t, uint32_t, uint32_t) {}
    void SyncRound(uint32_t status)
    {
        CHECK(status == 0U);
    }
    void Finish()
    {
        CHECK(consumed == inbound.size());
        Drain(copies.size());
    }
};
// 延迟最后一核采样或装入，验证轮末汇合前包尾 Flag 保持可读。
struct SharedReads {
    std::mutex mutex;
    std::condition_variable changed;
    uint32_t arrived = 0U;
};
struct ConcurrentIo : Io {
    SharedReads& shared;
    bool slow, sample;
    ConcurrentIo(AscendC::LocalTensor<uint8_t> w, uint64_t r, uint32_t bs, SharedReads& s, bool late, bool probe)
        : Io(w, r, bs, false), shared(s), slow(late), sample(probe)
    {
    }
    void Delay()
    {
        std::unique_lock<std::mutex> lock(shared.mutex);
        CHECK(shared.changed.wait_for(lock, std::chrono::seconds(5), [&] { return shared.arrived == 15U; }));
    }
    void CopyIn(uint64_t a, uint32_t o, uint32_t n)  // codespell:ignore copyin
    {
        if (slow && sample) Delay();
        std::lock_guard<std::mutex> lock(shared.mutex);
        Io::CopyIn(a, o, n);  // codespell:ignore copyin
    }
    void Load(uint64_t a, uint32_t o, uint32_t slot, uint32_t kind)
    {
        if (slow && !sample) Delay();
        std::lock_guard<std::mutex> lock(shared.mutex);
        Io::Load(a, o, slot, kind);
    }
    void SyncRound(uint32_t status)
    {
        std::unique_lock<std::mutex> lock(shared.mutex);
        ++shared.arrived;
        shared.changed.notify_all();
        CHECK(shared.changed.wait_for(lock, std::chrono::seconds(5), [&] { return shared.arrived == 16U; }));
        CHECK(status == 0U);
    }
};
void SharedFlagRace(bool sample)
{
    const uint32_t bs = 32U;
    std::vector<uint32_t> routes(ubx::kRanks * bs * 8U, UINT32_MAX);
    std::vector<uint8_t> relay(ubx::kServers * bs * 3776U, 0U);
    for (uint32_t i = 0; i < 16U; ++i) routes[i] = 16U * ubx::kExpertsPerRank + i % 8U;
    for (uint32_t t = 0; t < 2; ++t) {
        std::memset(relay.data() + t * 3584U, 23 + int(t), 3584U);
        std::memset(relay.data() + 7168U + t * 128U, 23 + int(t), 128U);
        std::memset(relay.data() + 7424U + t * 32U, 23 + int(t), 32U);
    }
    std::memset(relay.data() + 7488U, 255, 32U);
    std::array<uint64_t, 16> bases{};
    for (uint32_t i = 0; i < 16; ++i) bases[i] = 0x1000fffff000ULL + uint64_t(i) * 0x100000000ULL;
    SharedReads shared;
    std::vector<std::thread> workers;
    for (uint32_t c = 0; c < 16; ++c)
        workers.emplace_back([&, c] {
            alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes> workspace{};
            AscendC::LocalTensor<uint8_t> tensor(workspace.data(), workspace.size());
            ConcurrentIo io(tensor, Addr(relay.data()), bs, shared, c == 15U, sample);
            const uint32_t t = c / 8U, e = 16U * ubx::kExpertsPerRank + c % 8U;
            const uint64_t address = bases[e / ubx::kExpertsPerRank % 16U] +
                                     ((uint64_t(e % ubx::kExpertsPerRank) * ubx::kRanks) * bs + t) * 4096U;
            for (uint32_t f = 0; f < 8; ++f) {
                auto& expected = io.expected[address + f * 512U];
                expected.fill(uint8_t(23U + t));
                if (f == 7U) std::memset(expected.data() + 384U, 0, 96U);
                std::memset(expected.data() + 480U, 255, 32U);
            }
            ubx::RelayLaunchArgs args{};
            args.rank = 16;
            args.bs = bs;
            PrepareRoutes(tensor, routes, args.rank, bs);
            args.relayBuffer = Addr(relay.data());
            args.upperSourceBuffer = Addr(relay.data() + bs * 3776U);
            args.recvBases = Addr(bases.data());
            ubx::RelayProfile p{};
            CHECK(ubx::RunRelay(io, args, c, tensor, p) == 0U);
            CHECK(io.seen.size() == 8U && io.copies.size() == 1U);
        });
    for (auto& worker : workers) worker.join();
    CHECK(shared.arrived == 16U);
    for (uint32_t i = 0U; i < 32U; ++i) CHECK(relay[7488U + i] == 0xffU);
}
// 独立64位算术oracle：覆盖所有专家、非零server内rank、源server及跨4 GiB进位。
void AddressDescriptors()
{
    alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes> bytes{};
    AscendC::LocalTensor<uint8_t> w(bytes.data(), bytes.size());
    const auto peers = w[ubx::kRelayPeerOffset].ReinterpretCast<uint64_t>();
    for (uint32_t p = 0; p < 16U; ++p) peers.SetValue(p, 0x2345fffff000ULL + (uint64_t(p) << 32U));
    for (uint32_t bs : {32U, 64U, 128U})
        for (uint32_t rank : {0U, 15U, 16U, ubx::kRanks - 1U}) {
            ubx::RelayLaunchArgs a{};
            a.bs = bs;
            a.rank = rank;
            a.relayBuffer = 0x1234fffffff0ULL;
            a.upperSourceBuffer = 0x5678fffffff0ULL;
            for (uint32_t first = 0U; first < 384U; first += ubx::kRelayMaxDeliveries) {
                const uint32_t n = std::min(384U - first, ubx::kRelayMaxDeliveries);
                for (uint32_t i = 0U; i < n; ++i) {
                    const uint32_t slot = i % (ubx::kServers * bs);
                    w[ubx::kRelaySourceSlots].ReinterpretCast<uint32_t>().SetValue(i, slot);
                    w[ubx::kRelayTargetsOffset].ReinterpretCast<uint32_t>().SetValue(i, first + i);
                    const auto d = w[ubx::kRelayDirectoryOffset].ReinterpretCast<uint32_t>();
                    const uint32_t kind =
                        slot % bs < bs - 1U && slot % 3U == 0U ? 1U : (slot % bs != 0U && slot % 3U == 1U ? 2U : 0U);
                    d.SetValue(i * 4U, slot);
                    d.SetValue(i * 4U + 1U, (slot + uint32_t(kind == 1U)) | (kind << 8U));
                }
                ubx::BuildRelaySendAddresses(w, a, n, n);
                for (uint32_t i = 0U; i < n; ++i) {
                    const uint32_t e = first + i, slot = i % (ubx::kServers * bs);
                    const uint32_t source = ((rank / 16U) ^ 1U) * 16U + slot / bs * 8U + rank % 8U;
                    const uint64_t expected =
                        peers.GetValue(e / ubx::kExpertsPerRank % 16U) +
                        ((uint64_t(e % ubx::kExpertsPerRank) * ubx::kRanks + source) * bs + slot % bs) * 4096U;
                    CHECK(w[ubx::kRelaySendTargets].ReinterpretCast<uint64_t>().GetValue(i) == expected);
                    const uint64_t base = slot < bs ? a.relayBuffer : a.upperSourceBuffer;
                    const uint32_t kind =
                        slot % bs < bs - 1U && slot % 3U == 0U ? 1U : (slot % bs != 0U && slot % 3U == 1U ? 2U : 0U);
                    const uint32_t head = slot % bs - uint32_t(kind == 2U);
                    CHECK(w[ubx::kRelayLoadAddresses].ReinterpretCast<uint64_t>().GetValue(i) ==
                          base + uint64_t(head) * 3776U);
                    const uint64_t flag = base + uint64_t(head) * 3776U + (kind == 0U ? 3744U : 7488U);
                    CHECK(w[ubx::kRelayFlagAddresses].ReinterpretCast<uint64_t>().GetValue(i) == flag);
                }
            }
        }
}
struct Delivery {
    uint32_t source, token, expert;
};
// 两个源使用不同的连续命中起点，覆盖跨 63/64 配对、跨块奇偶和跨源任务区间。
void RankGroupPlan(uint32_t bs)
{
    constexpr uint32_t workers = ubx::kRelayCores + ubx::kLocalCores;
    alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes> bytes;
    bytes.fill(0xa5U);
    AscendC::LocalTensor<uint8_t> w(bytes.data(), bytes.size());
    alignas(32) std::array<uint64_t, ubx::kRanksPerServer> bases{};
    ubx::RelayLaunchArgs args{};
    args.bs = bs;
    args.recvBases = Addr(bases.data());
    Io io(w, 0U, bs, false);

    std::vector<Delivery> tasks;
    std::array<uint32_t, 2U * ubx::kMaxBs> expectedPackets{};
    const auto hits = [bs](uint32_t group, uint32_t token) {
        return group == 0U ? token >= (bs == 128U ? 63U : 1U) : token != 3U && token < bs - 2U;
    };
    for (uint32_t group = 0U; group < 2U; ++group) {
        const auto routes = w[ubx::kRelayRoutesOffset + group * ubx::kFullRouteBytes].ReinterpretCast<uint32_t>();
        for (uint32_t token = 0U; token < bs; ++token) {
            for (uint32_t k = 0U; k < ubx::kTopK; ++k) {
                const bool hit = hits(group, token) && (k == 0U || (group == 1U && k == 3U));
                routes.SetValue(token * ubx::kTopK + k, hit ? k : UINT32_MAX);
                if (hit) {
                    tasks.push_back({group, token, k});
                }
            }
        }
        for (uint32_t token = 0U; token < bs; ++token) {
            if (!hits(group, token)) {
                continue;
            }
            const uint32_t slot = group * bs + token;
            const bool paired = token + 1U < bs && hits(group, token + 1U);
            expectedPackets[slot] = paired ? ((slot + 1U) | (1U << 8U)) : slot;
            if (paired) {
                expectedPackets[slot + 1U] = (slot + 1U) | (2U << 8U);
                ++token;
            }
        }
    }

    const auto directory = w[ubx::kRelayDirectoryOffset].ReinterpretCast<uint32_t>();
    const auto targets = w[ubx::kRelayTargetsOffset].ReinterpretCast<uint32_t>();
    for (uint32_t worker = 0U; worker < workers; ++worker) {
        uint32_t directories = 0U, owned = 0U, total = 0U;
        ubx::BuildRelayPlan<workers>(io, args, worker, w, directories, owned, total);
        const uint32_t begin = worker * tasks.size() / workers;
        const uint32_t end = (worker + 1U) * tasks.size() / workers;
        CHECK(total == tasks.size() && owned == end - begin);
        uint32_t task = begin;
        for (uint32_t d = 0U; d < directories; ++d) {
            const uint32_t slot = directory.GetValue(d * 4U);
            CHECK(slot < 2U * bs && directory.GetValue(d * 4U + 1U) == expectedPackets[slot]);
            CHECK(directory.GetValue(d * 4U + 2U) == task - begin);
            for (uint32_t j = 0U; j < directory.GetValue(d * 4U + 3U); ++j, ++task) {
                CHECK(task < end && tasks[task].source * bs + tasks[task].token == slot);
                CHECK(targets.GetValue(task - begin) == tasks[task].expert);
            }
        }
        CHECK(task == end);
    }
}

void Run(uint32_t bs, uint32_t mode, bool delayed, bool detail = true)
{
    std::vector<uint32_t> routes(ubx::kRanks * bs * 8U, UINT32_MAX);
    std::vector<uint8_t> initial(ubx::kServers * bs * 3776U, 0xa5);
    std::vector<uint8_t> payload(ubx::kServers * bs * 3744U);
    std::vector<Delivery> tasks;
    std::mt19937 rng(20261109U + bs + mode);
    for (uint32_t s = 0U; s < ubx::kPayloadRankGroups; ++s) {
        std::vector<bool> hit(bs, false);
        for (uint32_t t = 0; t < bs; ++t) {
            uint32_t n = mode == 0   ? 0
                         : mode == 1 ? (t == 2 || t == 3 || t == 4 ? 1 : 0)
                         : mode == 2 ? 8
                         : mode == 3 ? (t < 40 ? 1 : 8)
                                     : rng() % 9;
            if (mode == 3 && s != 0U) n = 0U;
            for (uint32_t k = 0; k < n; ++k) {
                const uint32_t expert = 16U * ubx::kExpertsPerRank + (t + k) % 12U;
                routes[((s * 8U) * bs + t) * 8U + k] = expert;
                tasks.push_back({s, t, expert});
                hit[t] = true;
            }
            auto* token = payload.data() + (s * bs + t) * 3744U;
            for (uint32_t b = 0; b < 3744; ++b) token[b] = uint8_t((s * 43U + t * 13U + b * 7U) % 251U);
        }
        for (uint32_t t = 0; t < bs;) {
            if (!hit[t]) {
                ++t;
                continue;
            }
            const uint32_t count = t + 1U < bs && hit[t + 1U] ? 2U : 1U;
            auto* packet = initial.data() + (s * bs + t) * 3776U;
            const auto* first = payload.data() + (s * bs + t) * 3744U;
            for (uint32_t i = 0; i < count; ++i) {
                const auto* token = first + i * 3744U;
                std::memcpy(packet + i * 3584U, token, 3584U);
                std::memcpy(packet + count * 3584U + i * 128U, token + 3584U, 128U);
                std::memcpy(packet + count * 3712U + i * 32U, token + 3712U, 32U);
            }
            std::memset(packet + count * 3744U, 255, 32U);
            t += count;
        }
    }
    std::array<uint64_t, 16> bases{};
    for (uint32_t i = 0; i < 16; ++i) bases[i] = 0x1000fffff000ULL + uint64_t(i) * 0x100000000ULL;
    std::set<std::pair<uint32_t, uint32_t>> allTargets;
    bool reused = false;
    for (uint32_t core = 0; core < 16; ++core) {
        auto relay = initial;
        alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes + 32> workspace;
        workspace.fill(0xa5);
        AscendC::LocalTensor<uint8_t> tensor(workspace.data(), ubx::kRelayWorkspaceBytes);
        Io io(tensor, Addr(relay.data()), bs, delayed);
        const uint32_t begin = core * uint32_t(tasks.size()) / 16U, end = (core + 1U) * uint32_t(tasks.size()) / 16U;
        std::set<uint32_t> tokens;
        for (uint32_t i = begin; i < end; ++i) {
            const auto& d = tasks[i];
            tokens.insert(d.source * bs + d.token);
            CHECK(allTargets.insert({d.source * bs + d.token, d.expert}).second);
            const uint64_t address =
                bases[d.expert / ubx::kExpertsPerRank % 16] +
                ((uint64_t(d.expert % ubx::kExpertsPerRank) * ubx::kRanks + d.source * 8U) * bs + d.token) * 4096U;
            for (uint32_t f = 0; f < 8; ++f) {
                auto& out = io.expected[address + f * 512U];
                out.fill(0U);
                const uint32_t n = f < 7U ? 480U : 384U;
                std::memcpy(out.data(), payload.data() + (d.source * bs + d.token) * 3744U + f * 480U, n);
                std::memset(out.data() + 480U, 0xff, 32U);
            }
        }
        ubx::RelayLaunchArgs args{};
        args.rank = 16;
        args.bs = bs;
        PrepareRoutes(tensor, routes, args.rank, bs);
        args.relayBuffer = Addr(relay.data());
        args.upperSourceBuffer = Addr(relay.data() + bs * 3776U);
        args.recvBases = Addr(bases.data());
        args.detail = detail;
        ubx::RelayProfile p{};
        CHECK(ubx::RunRelay(io, args, core, tensor, p) == 0U);
        CHECK(p.totalDeliveries == tasks.size() && p.ownedDeliveries == end - begin && p.tokens == tokens.size());
        CHECK(io.seen.size() == size_t(end - begin) * 8U && io.seen.size() == io.expected.size());
        CHECK(io.copies.size() == end - begin);
        CHECK(p.reuses == io.reuseWaits);
        if (!delayed && tokens.size() >= 8U) CHECK(io.maxPrefetched == 8U);
        if (!detail) CHECK(io.ticks == 0U);  // 未请求诊断时不得读硬件时钟或维护detail记录。
        if (!p.reuses) CHECK(p.reuseTicks == 0U);
        reused |= p.reuses != 0;
        if (delayed && !tokens.empty()) CHECK(p.scans >= 2U);
        CHECK(relay == initial);
        for (uint32_t b = ubx::kRelayWorkspaceBytes; b < workspace.size(); ++b) CHECK(workspace[b] == 0xa5);
    }
    CHECK(allTargets.size() == tasks.size());
    if (bs == 128 && mode == 3) CHECK(reused);
}
}  // namespace
int main()
{
    AddressDescriptors();
    SharedFlagRace(false);
    SharedFlagRace(true);
    for (uint32_t bs : {32U, 64U, 128U}) {
        RankGroupPlan(bs);
        for (uint32_t mode : {0U, 1U, 2U, 4U}) {
            Run(bs, mode, true);
        }
    }
    Run(128U, 3U, false, false);
    std::puts("relay source identity, split experts, double packets, partial flags and deferred UB reads: PASS");
}
