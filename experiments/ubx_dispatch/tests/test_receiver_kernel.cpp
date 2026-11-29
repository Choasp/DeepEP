/* 功能：回归接收入口和56核派发，校验中转分工、路由WQE及跨轮QP进度。
 * 组内四卡各保留四个来源槽；事件及NIC替身不构成设备同步或网络传输证明。 */
#include "../kernel/dispatch.cpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <vector>
#include <thread>
#include <functional>
#include <sys/mman.h>
namespace {
constexpr uint32_t hits = ubx::ActiveTopology::maxHits;
constexpr uint32_t expertBegin = ubx::kExpertsPerRank - hits;
uint64_t Address(const void* p)
{
    return reinterpret_cast<uint64_t>(p);
}
// 本地16源分别分配，组内四卡各有连续四槽；全局向量只用于CPU参考。
struct RouteFixture {
    struct Queue {
        alignas(64) std::array<uint8_t, 128U * 64U> sq{}, cq{};
        alignas(64) TileXRRDMADeviceState state{};
        alignas(64) std::array<uint64_t, 128> pending{};
        alignas(8) std::array<uint64_t, 256> doorbell{};
        uint32_t sqDbr = 0U, cqDbr = 0U;
    };
    uint32_t bs, rank;
    std::array<std::vector<uint32_t>, 16> local;
    // incoming[p]对应本rank所在组的卡4×(rank%16/4)+p，每卡四个来源槽。
    std::array<std::vector<uint32_t>, 4> incoming, destinations, sendRegions;
    std::array<uint32_t*, 16> remote{};
    std::array<uint64_t, 16> localBases{}, remoteBases{};
    std::array<uint64_t, 4> remoteOffsets{};
    // 未用通知区保留为哨兵，确认接收核不再扇出或轮询通知。
    alignas(32) std::array<uint32_t, ubx::kReceiverCores * 512U / 4U> notifications{};
    std::array<Queue, 4> queues{};
    std::array<TileXRRDMADeviceView, 4> views{};
    RouteFixture(uint32_t bs, uint32_t rank) : bs(bs), rank(rank)
    {
        for (uint32_t card = 0U; card < 4U; ++card) {
            incoming[card].resize(4U * ubx::RouteSlotBytes(bs) / 4U);
            destinations[card].resize(4U * ubx::RouteSlotBytes(bs) / 4U);
            sendRegions[card].resize(ubx::RouteRoundBytes(bs) / 4U + (card + 1U) * 8U);
        }
        for (uint32_t lane = 0U; lane < 16U; ++lane) {
            local[lane].resize(bs * 8U + 4U * 128U);
            localBases[lane] = Address(local[lane].data());
            remote[lane] = incoming[lane % 4U].data() + (lane / 4U) * ubx::RouteSlotBytes(bs) / 4U;
            remoteBases[lane] = Address(remote[lane]);
        }
        // 四个目标组各有独占QP，目标只作为WQE地址，不模拟NIC将数据送回本组。
        for (uint32_t lane = 0U; lane < 4U; ++lane) {
            remoteOffsets[lane] = (rank % 16U / 4U) * ubx::RouteSlotBytes(bs);
            auto& view = views[lane];
            auto& queue = queues[lane];
            view.version = TILEXR_RDMA_DEVICE_VERSION;
            view.structBytes = sizeof(view);
            view.localAddress = Address(sendRegions[lane].data());
            view.remoteAddress = Address(destinations[lane].data());
            view.localBytes = sendRegions[lane].size() * 4U;
            view.remoteBytes = destinations[lane].size() * 4U;
            view.localKey = 0x12345678U;
            view.remoteKey = 0x87654321U;
            auto& q = view.queue;
            q.sq = Address(queue.sq.data());
            q.cq = Address(queue.cq.data());
            q.state = Address(&queue.state);
            q.doorbell = Address(queue.doorbell.data());
            q.doorbellBytes = sizeof(queue.doorbell);
            q.qpn = 7U + lane;
            q.sqDbr = Address(&queue.sqDbr);
            q.cqDbr = Address(&queue.cqDbr);
            q.sqDepth = q.cqDepth = 128U;
            q.sqEntryBytes = q.cqEntryBytes = 64U;
            q.maxSendSge = TILEXR_RDMA_DEVICE_MAX_SGE;
            q.maxSendWr = 128U;
            q.pendingBatches = Address(queue.pending.data());
            q.pendingCapacity = queue.pending.size();
            q.queueAbi = TILEXR_RDMA_QUEUE_ABI_UBNIC_V2;
            q.dbMode = TILEXR_RDMA_DB_HARD;
            q.sqDbValue = TileXR::RdmaWire::MakeSqDbValue(q.qpn, 1U, 5U, 0U);
            for (uint32_t i = 0U; i < 128U; ++i) {
                queue.cq[i * 64U] = uint8_t(q.qpn);
                queue.cq[i * 64U + 7U] = 0x24U;
                queue.cq[i * 64U + 30U] = uint8_t(i);
            }
        }
    }
    uint32_t* SendBody(uint32_t core)
    {
        return sendRegions[core].data() + (core + 1U) * 8U;
    }
    uint32_t* SendFlag(uint32_t core)
    {
        return SendBody(core) + ubx::RouteFlagOffset(bs) / 4U;
    }
    uint32_t* RemoteFlag(uint32_t lane)
    {
        return remote[lane] + ubx::RouteFlagOffset(bs) / 4U;
    }
    void Prepare(const std::vector<uint32_t>& oracle, uint32_t epoch, ubx::DispatchLaunchArgs& args)
    {
        const uint32_t server = rank / 16U;
        const uint32_t entries = bs * ubx::kTopK;
        const auto pack = [&](const uint32_t* source, uint32_t* destination) {
            const std::vector<uint16_t> compact(source, source + entries);
            std::memcpy(destination, compact.data(), ubx::RdmaRouteBytes(bs));
        };
        for (uint32_t lane = 0U; lane < 16U; ++lane) {
            std::copy_n(oracle.data() + (server * 16U + lane) * bs * 8U, bs * 8U, local[lane].data());
            pack(oracle.data() + ((1U - server) * 16U + lane) * entries, remote[lane]);
            std::fill_n(RemoteFlag(lane), 8U, epoch);
        }
        for (uint32_t core = 0U; core < 4U; ++core) pack(local[rank % 16U].data(), SendBody(core));
        args.sender.remote.expertIds = localBases[rank % 16U];
        args.sender.local.expertIds = localBases[rank % 16U];
        args.routes = {Address(localBases.data()),
                       Address(remoteBases.data()),
                       ubx::RouteRoundBytes(bs),
                       Address(views.data()),
                       0U,
                       Address(remoteOffsets.data())};
    }
};
// 前四核各敲自己的门铃，两个对端源组的路由都要到齐，CQ 在业务结束后读取。
void RelayRouteSynchronization()
{
    constexpr uint32_t bs = 32U, rank = 3U, value = 7U;
    RouteFixture fixture(bs, rank);
    std::vector<uint32_t> oracle(32U * bs * 8U);
    for (uint32_t i = 0U; i < oracle.size(); ++i)
        oracle[i] = i % 7U == 0U ? UINT32_MAX : (i + 17U) % (ubx::kRanks * ubx::kExpertsPerRank);
    ubx::DispatchLaunchArgs args{};
    fixture.Prepare(oracle, value, args);
    constexpr uint32_t adjacentSlot = 0xa7a7a7a7U;
    for (uint32_t core = 0U; core < 4U; ++core) {
        assert(fixture.SendFlag(core) == fixture.SendBody(core) + bs * 8U * sizeof(uint16_t) / sizeof(uint32_t));
        fixture.SendFlag(core)[8U] = adjacentSlot;
    }
    std::fill_n(fixture.RemoteFlag(rank), 8U, value - 1U);
    alignas(32) std::array<uint32_t, 8> completed;
    completed.fill(value - 1U);
    alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes + ubx::kVectorEpochBytes> storage{};
    const AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
    std::array<RouteSendState, 16> sends;
    const uint64_t initialRings = RdmaWriteTest::ActivityLog().rings;
    uint32_t polls = 0U, cqReads = 0U, currentCore = 0U;
    Stage2KernelTest::ReadObserver() = [&](uint64_t address, uint32_t) {
        for (const auto& queue : fixture.queues)
            if (address >= Address(queue.cq.data()) && address < Address(queue.cq.data()) + queue.cq.size()) ++cqReads;
        if (address == Address(fixture.RemoteFlag(rank))) {
            assert(RdmaWriteTest::ActivityLog().rings == initialRings + std::min(currentCore + 1U, 4U));
            if (currentCore < 4U) assert(sends[currentCore].queueState.producer == 1U);
            assert(cqReads == 0U);
            for (const auto& queue : fixture.queues) {
                assert(queue.state.producer == 0U && queue.state.cqConsumer == 0U);
                assert(queue.pending.front() == 0U);
            }
            if (++polls == 2U) std::fill_n(fixture.RemoteFlag(rank), 8U, value);
        }
    };
    for (uint32_t core = 0U; core < 16U; ++core) {
        currentCore = core;
        assert((RouteQpAddress(args.routes, core) != 0U) == (core < 4U));
        ubx::VectorEpoch epoch(w[ubx::kRelayWorkspaceBytes]);
        epoch.Begin(Address(completed.data()));
        PrepareRelayRoutes(args.routes, rank, bs, core, w, epoch, sends[core]);
        for (uint32_t sourceGroup = 0U; sourceGroup < ubx::kPayloadRankGroups; ++sourceGroup) {
            const auto routes =
                w[ubx::kRelayRoutesOffset + sourceGroup * ubx::kFullRouteBytes].ReinterpretCast<uint32_t>();
            const uint32_t source = 16U + rank + sourceGroup * ubx::kPayloadGroupRanks;
            for (uint32_t i = 0U; i < bs * 8U; ++i) assert(routes.GetValue(i) == oracle[source * bs * 8U + i]);
        }
        epoch.Join();
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
        epoch.Release();
    }
    assert(polls == 17U && cqReads == 0U);
    for (uint32_t core = 0U; core < 4U; ++core) {
        assert(fixture.queues[core].state.cqConsumer == 0U);
        assert(fixture.SendFlag(core)[8U] == adjacentSlot);
        for (uint32_t word = 0U; word < 8U; ++word) assert(fixture.SendFlag(core)[word] == value);
    }
    // 发送临时UB已被复用；逐核CQ等待使用发送时留在本核的队列状态。
    std::fill(storage.begin(), storage.begin() + ubx::kRelayRoutesOffset, uint8_t(0xccU));
    for (uint32_t core = 0U; core < 4U; ++core) {
        FinishRouteSend(sends[core], w);
        const auto& state = fixture.queues[core].state;
        assert(state.producer == 1U && state.completed == 1U && state.cqConsumer == 1U);
        assert(state.reserved[1] == 1U && state.reserved[2] == 1U && state.reserved[3] == 0U);
    }
    assert(cqReads == 4U);
    Stage2KernelTest::ReadObserver() = {};
}
// 每核只读自己的本地源和组内来源槽；旧epoch先阻塞，其他来源不能阻塞本核。
void RouteSynchronization(uint32_t core)
{
    constexpr uint32_t bs = 32U, rank = 19U, value = 0x01020304U;
    RouteFixture fixture(bs, rank);
    std::vector<uint32_t> oracle(32U * bs * 8U);
    for (uint32_t i = 0U; i < oracle.size(); ++i)
        oracle[i] = i % 7U == 0U ? UINT32_MAX : (i + 17U) % (ubx::kRanks * ubx::kExpertsPerRank);
    ubx::DispatchLaunchArgs args{};
    fixture.Prepare(oracle, value, args);
    for (uint32_t lane = 0U; lane < 16U; ++lane) std::fill_n(fixture.RemoteFlag(lane), 8U, value - 1U);
    alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes + ubx::kVectorEpochBytes> storage{};
    alignas(32) std::array<uint32_t, 8> completed;
    completed.fill(value - 1U);
    AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
    ubx::VectorEpoch epoch(w[ubx::kReceiverWorkspaceBytes]);
    epoch.Begin(Address(completed.data()));
    uint32_t externalPolls = 0U, localReads = 0U, remoteReads = 0U, localWaits = UINT32_MAX;
    Stage2KernelTest::ReadObserver() = [&](uint64_t address, uint32_t bytes) {
        for (uint32_t lane = 0U; lane < 16U; ++lane) {
            if (address == fixture.localBases[lane] && bytes == bs * 32U) {
                assert(lane == core);
                if (localWaits == UINT32_MAX) localWaits = Stage2KernelTest::ScalarMte2Waits();
                assert(localWaits == Stage2KernelTest::ScalarMte2Waits());
                ++localReads;
            }
            if (address == Address(fixture.RemoteFlag(lane)) && bytes == 32U) {
                assert(lane == core);
                ++externalPolls;
                if (externalPolls == 2U) std::fill_n(fixture.RemoteFlag(lane), 8U, value);
            }
            if (address == fixture.remoteBases[lane] && bytes == ubx::RdmaRouteBytes(bs)) {
                assert(lane == core && externalPolls == 2U);
                ++remoteReads;
            }
        }
        assert(address < Address(fixture.notifications.data()) ||
               address >= Address(fixture.notifications.data()) + sizeof(fixture.notifications));
    };
    args.receiver.rank = rank;
    args.receiver.bs = bs;
    const uint32_t publications = RdmaWriteTest::ActivityLog().publications;
    PrepareReceiverRoutes(args.routes, args.receiver, core, w, epoch);
    Stage2KernelTest::ReadObserver() = {};
    assert(RdmaWriteTest::ActivityLog().publications == publications);
    assert(localReads == 1U && remoteReads == 1U);
    assert(externalPolls == 2U);
    for (auto word : fixture.notifications) assert(word == 0U);
    const auto snapshot = w.ReinterpretCast<uint32_t>();
    for (uint32_t server = 0U; server < 2U; ++server)
        for (uint32_t i = 0U; i < bs * 8U; ++i)
            assert(snapshot.GetValue(server * bs * 8U + i) == oracle[(server * 16U + core) * bs * 8U + i]);
    epoch.Join();
    epoch.Release();
}
void RouteFlagDirectComparison()
{
    constexpr uint32_t bytes = 32U;
    for (uint32_t value : {0x01020304U, 0x80000000U, UINT32_MAX - 1U}) {
        alignas(32) std::array<uint8_t, 4096U + ubx::kVectorEpochBytes> storage{};
        alignas(32) std::array<uint32_t, 128> input;
        input.fill(value);
        alignas(32) std::array<uint32_t, 8> completed;
        completed.fill(value - 1U);
        const AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
        ubx::VectorEpoch epoch(w[4096U]);
        epoch.Begin(Address(completed.data()));
        const uint32_t stale = bytes / 4U - 1U;
        input[stale] = value - 1U;
        uint32_t polls = 0U;
        Stage2KernelTest::ReadObserver() = [&](uint64_t address, uint32_t count) {
            if (address != Address(input.data())) return;
            assert(count == bytes && ++polls <= 2U);
            if (polls == 2U) {
                // 上一次失败比较后，UB仍保留原始采样，而不是flag-epoch的差值。
                for (uint32_t i = 0U; i < bytes / 4U; ++i)
                    assert(w.ReinterpretCast<uint32_t>().GetValue(i) == input[i]);
                input[stale] = value;
            }
        };
        WaitRouteFlag(Address(input.data()), w, epoch);
        Stage2KernelTest::ReadObserver() = {};
        assert(polls == 2U);
        for (uint32_t i = 0U; i < bytes / 4U; ++i) assert(w.ReinterpretCast<uint32_t>().GetValue(i) == value);
        epoch.Join();
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
        epoch.Release();
    }
}
// 轮询次数不受任务数约束；事件写满后必须保住后邻epoch/参数，截断由验收拒绝。
void ProfileEventBounds(uint32_t capacity)
{
    alignas(32) std::array<uint8_t, ubx::kDispatchRelayEventBytes + ubx::kVectorEpochBytes + 32U> storage;
    storage.fill(0x5aU);
    AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
    ubx::SenderProfileRecord record{};
    DeviceSenderProfile trace{&record, w.ReinterpretCast<uint64_t>(), false, capacity};
    for (uint32_t i = 0U; i < capacity + 3U; ++i) trace.MarkAt(i + 1U, ubx::profile::RelayWatchActiveBegin, i);
    assert(record.eventCount == capacity && record.eventDropped == 3U);
    const auto events = w.ReinterpretCast<uint64_t>();
    for (uint32_t i = 0U; i < capacity; ++i) {
        assert(events.GetValue(i * 2U) == (ubx::profile::RelayWatchActiveBegin | (uint64_t(i) << 16U)));
        assert(events.GetValue(i * 2U + 1U) == i + 1U);
    }
    for (uint32_t i = capacity * 16U; i < storage.size(); ++i) assert(storage[i] == 0x5aU);
}
// 直接运行真实kernel的全部启动核，硬件SyncAll由有界CPU线程屏障替代。
template <class F>
void Launch(uint32_t cores, F run, uint32_t delayed = UINT32_MAX, std::function<void()> inspect = {})
{
    auto& barrier = Stage2KernelTest::CoreBarrier();
    barrier.cores = cores;
    const auto generation = barrier.generation;
    std::vector<std::thread> threads;
    for (uint32_t c = 0U; c < cores; ++c)
        threads.emplace_back([&, c] {
            Stage2KernelTest::Core() = c;
            if (c == delayed) {
                std::unique_lock<std::mutex> lock(barrier.mutex);
                assert(barrier.changed.wait_for(lock, std::chrono::seconds(30),
                                                [&] { return barrier.arrived == cores - 1U; }));
                if (inspect) inspect();
            }
            run();
        });
    for (auto& thread : threads) thread.join();
    assert(barrier.generation == generation + 1U);
    barrier.cores = 0U;
}
void Receiver(uint32_t bs)
{
    constexpr uint32_t rank = 19U, source = ubx::kRanks - 1U;
    const uint32_t token = bs - 1U;
    const uint64_t recvBytes = ubx::LocalRecvBytes(bs);
    void* recv = mmap(nullptr, recvBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(recv != MAP_FAILED);
    // 全区先填非零哨兵：输出完成后不修改任何Flag，无任务槽的payload也保持不变。
    std::memset(recv, 0x5a, recvBytes);
    std::vector<uint32_t> routes(ubx::kRanks * bs * 8U, UINT32_MAX);
    alignas(32) std::array<uint8_t, ubx::kReceiverCores * hits * ubx::kReceiverRowBytes> output{};
    std::array<uint32_t, ubx::kReceiverCores> status{};
    std::array<ubx::OutputSegment, ubx::kReceiverCores> segments{};
    std::vector<uint8_t> planStorage(ubx::ReceiverPlanBytes(bs) + 31U, 0U);
    auto* plan = reinterpret_cast<uint8_t*>((Address(planStorage.data()) + 31U) & ~uint64_t(31U));
    ubx::ReceiverLaunchArgs a{
        Address(recv), Address(output.data()), Address(segments.data()), Address(status.data()), hits, rank, bs,
        Address(plan)};
    RouteFixture routeFixture(bs, rank);
    ubx::DispatchLaunchArgs complete{};
    for (uint32_t round = 0U; round < 2U; ++round) {
        // 独立诊断入口固定等待输入epoch 1；没有规划ready需要复位。
        std::array<uint8_t, 3840> payload{};
        for (uint32_t b = 0U; b < payload.size(); ++b) payload[b] = uint8_t((b * 7U + round * 13U) % 251U);
        std::array<uint32_t, 8> weights{};
        for (uint32_t k = 0U; k < 8U; ++k) weights[k] = 0x3f000000U + round * 8U + k;
        std::memcpy(payload.data() + 3712U, weights.data(), 32U);
        for (uint32_t e = 0U; e < hits; ++e) {
            const uint32_t k = (e + round) % 8U;
            routes[(source * bs + token) * 8U + k] = rank * ubx::kExpertsPerRank + expertBegin + e;
            auto* slot = reinterpret_cast<uint8_t*>(recv) + ubx::LocalSlotOffset(expertBegin + e, source, token, bs);
            for (uint32_t f = 0U; f < 8U; ++f) {
                std::memcpy(slot + f * 512U, payload.data() + f * 480U, 480U);
                for (uint32_t word = 0U; word < 8U; ++word) {
                    const uint32_t flag = 1U;
                    std::memcpy(slot + f * 512U + 480U + word * 4U, &flag, 4U);
                }
            }
        }
        status.fill(99U);
        complete.receiver = a;
        routeFixture.Prepare(routes, 1U, complete);
        Launch(ubx::kReceiverCores, [&] {
            Stage2KernelTest::UbAllocations().clear();
            ubx_dispatch_receiver(reinterpret_cast<GM_ADDR>(&complete));
            const auto& allocations = Stage2KernelTest::UbAllocations();
            assert(allocations.size() == 2U && allocations[0] == kDispatchArgumentBytes);
            assert(allocations[1] == ubx::ReceiverUbLayout(bs).bytes + ubx::kVectorEpochBytes);
        });
        for (auto code : status) assert(code == 0U);
        for (uint32_t c = 0U; c < ubx::kReceiverCores; ++c) {
            assert(segments[c].begin == Address(output.data()) + uint64_t(c) * hits * ubx::kReceiverRowBytes);
            assert(segments[c].end - segments[c].begin == uint64_t(c == source % 16U) * hits * ubx::kReceiverRowBytes);
        }
        for (uint32_t e = 0U; e < hits; ++e) {
            const uint32_t k = (e + round) % 8U;
            const auto* p = output.data() + (source % 16U * hits + e) * ubx::kReceiverRowBytes;
            assert(std::memcmp(p, payload.data(), ubx::kReceiverIdentityOffset) == 0);
            std::array<uint32_t, 4> tail{};
            std::memcpy(tail.data(), p + ubx::kReceiverIdentityOffset, 16U);
            assert(tail[0] == rank * ubx::kExpertsPerRank + expertBegin + e && tail[1] == source && tail[2] == token &&
                   tail[3] == k);
            const auto* slot =
                reinterpret_cast<uint8_t*>(recv) + ubx::LocalSlotOffset(expertBegin + e, source, token, bs);
            for (uint32_t f = 0U; f < 8U; ++f) {
                assert(std::memcmp(slot + f * 512U, payload.data() + f * 480U, 480U) == 0);
                for (uint32_t b = 480U; b < 512U; ++b) assert(slot[f * 512U + b] == uint8_t((b % 4U) == 0U));
            }
        }
        std::fill(routes.begin(), routes.end(), UINT32_MAX);
        for (uint32_t slot = 0U; slot < ubx::kExpertsPerRank * ubx::kRanks * bs; ++slot) {
            const auto* p = reinterpret_cast<const uint8_t*>(recv) + uint64_t(slot) * 4096U;
            const bool active =
                slot % (ubx::kRanks * bs) == source * bs + token && slot / (ubx::kRanks * bs) >= expertBegin;
            for (uint32_t f = 0U; f < 8U; ++f) {
                for (uint32_t b = 480U; b < 512U; ++b)
                    assert(p[f * 512U + b] == (active ? uint8_t((b % 4U) == 0U) : 0x5aU));
                if (!active) {
                    assert(p[f * 512U] == 0x5aU);
                    assert(p[f * 512U + 479U] == 0x5aU);
                }
            }
        }
    }
    assert(munmap(recv, recvBytes) == 0);
}
// 直接读取真实向量检查结果，核验分片完整性，不依赖任务调度实现。
uint32_t CheckedCopies(const AscendC::LocalTensor<uint8_t>& w, uint32_t count, uint32_t value = UINT32_MAX,
                       ubx::VectorEpoch* epoch = nullptr)
{
    ubx::ReceiverCheckFlags(w, ubx::ReceiverUbLayout(ubx::kMaxBs), count, value, epoch);
    uint32_t ready = 0U;
    for (uint32_t i = 0U; i < count; ++i)
        ready += w[ubx::ReceiverUbLayout(ubx::kMaxBs).copyReady].ReinterpretCast<uint32_t>().GetValue(i) == 255U;
    return ready;
}
// 旧轮次/半写32 B均不能就绪；0xFF只表示比较掩码完整，与数据epoch数值无关。
void EpochFlagComparison()
{
    alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes> storage{};
    const AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
    const auto flags = w[ubx::ReceiverUbLayout(ubx::kMaxBs).flags].ReinterpretCast<uint32_t>();
    for (uint32_t epoch : {1U, 2U, 0x01020304U, UINT32_MAX - 1U}) {
        AscendC::Duplicate(flags, epoch - 1U, 2048U);
        assert(CheckedCopies(w, 1U, epoch) == 0U);
        AscendC::Duplicate(flags, epoch, 64U);
        flags.SetValue(63U, epoch - 1U);
        assert(CheckedCopies(w, 1U, epoch) == 0U);
        flags.SetValue(63U, epoch);
        assert(CheckedCopies(w, 1U, epoch) == 1U);
        // 不足32副本的尾部即使全匹配也不能进入结果；有效采样每轮覆盖旧差值。
        for (uint32_t count : {1U, 17U, 31U, 32U}) {
            AscendC::Duplicate(flags, epoch, 2048U);
            for (uint32_t c = 0U; c < count; ++c) flags.SetValue(c * 64U + 63U, epoch - 1U);
            assert(CheckedCopies(w, count, epoch) == 0U);
            AscendC::Duplicate(flags, epoch, 2048U);
            assert(CheckedCopies(w, count, epoch) == count);
        }
    }
}
// 延迟首条payload搬入，检查16槽回绕、短批边界及4096 B完整weights输出。
void ReceiverVectorTail()
{
    alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes> storage{};
    alignas(32) std::array<uint8_t, 4096U> source{};
    alignas(32) std::array<uint8_t, 35U * ubx::kReceiverRowBytes + 64U> output{};
    std::array<uint8_t, 3840U> packed{};
    for (uint32_t b = 0U; b < packed.size(); ++b) packed[b] = uint8_t((b * 7U) % 251U);
    std::array<uint32_t, 8> weights{};
    for (uint32_t k = 0U; k < 8U; ++k) weights[k] = 0x3f000000U + k;
    std::memcpy(packed.data() + 3712U, weights.data(), 32U);
    for (uint32_t f = 0U; f < 8U; ++f) std::memcpy(source.data() + f * 512U, packed.data() + f * 480U, 480U);
    AscendC::TPipe pipe;
    const AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
    const uint32_t waits = Stage2KernelTest::ScalarMte2Waits();
    for (uint32_t count : {1U, 2U, 3U, 4U, 17U, 19U, 35U}) {
        // 每次试验重新分配事件，验证上一轮全部事件编号已归还。
        ReceiverDeviceIo io{w, &pipe, {}};
        io.Init();
        io.BeginTokens();
        output.fill(0xa5U);
        const auto publications = RdmaWriteTest::ActivityLog().publications;
        uint32_t groups = 0U;
        for (uint32_t first = 0U; first < count; first += ubx::kReceiverBatchRows) {
            const uint32_t n = std::min(ubx::kReceiverBatchRows, count - first);
            const uint32_t group = groups++ % ubx::kReceiverGroups, baseSlot = group * ubx::kReceiverBatchRows;
            io.Acquire(group);
            io.BeforeTail();
            for (uint32_t index = 0U; index < n; ++index) {
                const uint32_t row = first + index, channel = row % ubx::kReceiverLoadChannels;
                if (index == 0U) Stage2KernelTest::DeferNextMte2() = true;
                io.Load(Address(source.data()), (baseSlot + index) * ubx::kSlotBytes, channel);
                if (index == 0U) assert(Stage2KernelTest::DeferredMte2());
                io.WaitLoad(channel);
                assert(!Stage2KernelTest::DeferredMte2());
                ubx::PrepareReceiverTail(w[(baseSlot + index) * ubx::kSlotBytes], 19U, 127U - row, (row + count) % 8U,
                                         239U - row);
            }
            io.Output(Address(output.data()) + uint64_t(first) * ubx::kReceiverRowBytes, baseSlot * ubx::kSlotBytes, n);
            io.Record(group);
        }
        assert(RdmaWriteTest::ActivityLog().publications == publications + groups);
        for (uint32_t index = 0U; index < count; ++index) {
            const auto* row = output.data() + index * ubx::kReceiverRowBytes;
            assert(std::memcmp(row, packed.data(), ubx::kReceiverIdentityOffset) == 0);
            std::array<uint32_t, 4> tail{};
            std::memcpy(tail.data(), row + ubx::kReceiverIdentityOffset, 16U);
            assert(tail[0] == 239U - index && tail[1] == 19U && tail[2] == 127U - index &&
                   tail[3] == (index + count) % 8U);
            assert(std::memcmp(row + 3760U, packed.data() + 3760U, 80U) == 0);
        }
        for (uint32_t b = count * ubx::kReceiverRowBytes; b < output.size(); ++b) assert(output[b] == 0xa5U);
        io.Finish();
    }
    assert(!Stage2KernelTest::DeferredMte2() && Stage2KernelTest::ScalarMte2Waits() == waits);
}
// 延迟真实入口使用的32 B搬运，检验Vector首次消费及高位epoch比较。
void VectorEpochConsumption()
{
    for (uint32_t value : {1U, 2U, 0x01020304U, 0x7fffffffU, 0x80000000U, UINT32_MAX - 1U}) {
        alignas(32) std::array<uint32_t, 8> completed;
        completed.fill(value - 1U);
        alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes + ubx::kVectorEpochBytes> storage;
        storage.fill(0xa5);
        const AscendC::LocalTensor<uint8_t> w(storage.data(), storage.size());
        ubx::VectorEpoch epoch(w[ubx::kReceiverWorkspaceBytes]);
        const uint32_t waits = Stage2KernelTest::ScalarMte2Waits();
        Stage2KernelTest::DeferNextMte2() = true;
        epoch.Begin(Address(completed.data()));
        assert(Stage2KernelTest::DeferredMte2());
        const auto flags = w[ubx::ReceiverUbLayout(ubx::kMaxBs).flags].ReinterpretCast<uint32_t>();
        AscendC::Duplicate(flags, uint32_t(7), 2048U);  // 独立Vector工作不依赖epoch。
        assert(Stage2KernelTest::DeferredMte2());
        assert(storage[ubx::kReceiverWorkspaceBytes] == 0xa5);
        epoch.Copy(flags, 8U);
        assert(!Stage2KernelTest::DeferredMte2());
        for (uint32_t i = 0U; i < 64U; ++i) assert(epoch.Values().GetValue(i) == value);
        for (uint32_t i = 0U; i < 8U; ++i) assert(flags.GetValue(i) == value);
        AscendC::Duplicate(flags, value - 1U, 2048U);
        assert(CheckedCopies(w, 1U, UINT32_MAX, &epoch) == 0U);
        AscendC::Duplicate(flags, value, 2048U);
        flags.SetValue(63U, value - 1U);
        assert(CheckedCopies(w, 1U, UINT32_MAX, &epoch) == 0U);
        AscendC::Duplicate(flags, value, 2048U);
        assert(CheckedCopies(w, 1U, UINT32_MAX, &epoch) == 1U);
        // 无效尾部保留匹配epoch，Vector路径也只能返回有效采样范围内的副本。
        for (uint32_t count : {1U, 17U, 31U, 32U}) {
            AscendC::Duplicate(flags, value, 2048U);
            for (uint32_t c = 0U; c < count; ++c) flags.SetValue(c * 64U + 63U, value - 1U);
            assert(CheckedCopies(w, count, UINT32_MAX, &epoch) == 0U);
            AscendC::Duplicate(flags, value, 2048U);
            assert(CheckedCopies(w, count, UINT32_MAX, &epoch) == count);
        }
        epoch.Copy(flags, 8U);  // 模板重复消费不再次加一。
        for (uint32_t i = 0U; i < 8U; ++i) assert(flags.GetValue(i) == value);
        epoch.Join();
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
        epoch.Release();
        assert(Stage2KernelTest::ScalarMte2Waits() == waits);
    }
}
// 参数DMA延迟到首次消费：独立初始化仍可执行；各拓扑封套均只读真实GM长度。
template <class Envelope>
void DispatchArgumentPrefetch()
{
    alignas(32) ubx::DispatchProfileArgs source;
    auto* bytes = reinterpret_cast<uint8_t*>(&source);
    for (uint32_t i = 0U; i < sizeof(source); ++i) bytes[i] = uint8_t(i * 37U + 11U);
    source.dispatch.receiver.bs = 128U;
    source.dispatch.receiver.planWorkspace = 0x123456780000ULL;
    const auto expected = source;
    alignas(32) std::array<uint8_t, kDispatchArgumentBytes + 32U> storage;
    storage.fill(0x5a);
    alignas(32) std::array<uint8_t, ubx::kReceiverWorkspaceBytes> business{};
    AscendC::TPipe pipe;
    DispatchArguments parameters({storage.data(), storage.size()}, pipe);
    const uint32_t waits = Stage2KernelTest::ScalarMte2Waits();
    Stage2KernelTest::DeferNextMte2() = true;
    parameters.Begin<Envelope>(reinterpret_cast<GM_ADDR>(&source));
    ReceiverDeviceIo io{{business.data(), business.size()}, &pipe, {}};
    io.Init();
    assert(Stage2KernelTest::DeferredMte2() && Stage2KernelTest::ScalarMte2Waits() == waits);
    for (auto byte : storage) assert(byte == 0x5a);
    parameters.Finish();
    io.BeginTokens();
    assert(!Stage2KernelTest::DeferredMte2() && Stage2KernelTest::ScalarMte2Waits() == waits + 1U);
    source = {};  // 后续读取必须使用已搬入UB的快照。
    const auto loaded = parameters.Load<Envelope>(0U);
    assert(std::memcmp(&loaded, &expected, sizeof(Envelope)) == 0);
    const auto local = parameters.Load<ubx::LocalSenderLaunchArgs>(offsetof(ubx::DispatchLaunchArgs, sender) +
                                                                   offsetof(ubx::SenderWithLocalLaunchArgs, local));
    const auto remote = parameters.Load<ubx::SenderLaunchArgs>(offsetof(ubx::DispatchLaunchArgs, sender) +
                                                               offsetof(ubx::SenderWithLocalLaunchArgs, remote));
    const auto relay = parameters.Load<ubx::RelayLaunchArgs>(offsetof(ubx::DispatchLaunchArgs, relay));
    const auto receiver = parameters.Load<ubx::ReceiverLaunchArgs>(offsetof(ubx::DispatchLaunchArgs, receiver));
    assert(std::memcmp(&local, &expected.dispatch.sender.local, sizeof(local)) == 0);
    assert(std::memcmp(&remote, &expected.dispatch.sender.remote, sizeof(remote)) == 0);
    assert(std::memcmp(&relay, &expected.dispatch.relay, sizeof(relay)) == 0);
    assert(std::memcmp(&receiver, &expected.dispatch.receiver, sizeof(receiver)) == 0);
    assert(parameters.EpochAddress() == ubx::ReceiverEpochAddress(expected.dispatch.receiver));
    for (uint32_t i = kDispatchArgumentBytes; i < storage.size(); ++i) assert(storage[i] == 0x5a);
    io.Finish();
}
void RelayDoubleLoad()
{
    alignas(32) std::array<uint8_t, 7520U> packet{};
    alignas(32) std::array<uint8_t, 8192U> storage{};
    std::array<std::array<uint8_t, 3744U>, 2U> input{};
    for (uint32_t token = 0U; token < 2U; ++token) {
        for (uint32_t byte = 0U; byte < 3744U; ++byte) input[token][byte] = uint8_t((byte * 3U + token * 17U) % 251U);
        std::memcpy(packet.data() + token * 3584U, input[token].data(), 3584U);
        std::memcpy(packet.data() + 7168U + token * 128U, input[token].data() + 3584U, 128U);
        std::memcpy(packet.data() + 7424U + token * 32U, input[token].data() + 3712U, 32U);
    }
    AscendC::TPipe pipe;
    RelayDeviceIo io{{storage.data(), uint32_t(storage.size())}, &pipe};
    io.Init();
    io.BeginTokens();
    for (uint32_t token = 0U; token < 2U; ++token) {
        const uint32_t kind = token == 0U ? ubx::kRelayDoubleFirst : ubx::kRelayDoubleSecond;
        io.Load(Address(packet.data()), token * 4096U, token, kind);
        io.WaitLoad(token);
        for (uint32_t frag = 0U; frag < 8U; ++frag) {
            const auto* actual = storage.data() + token * 4096U + frag * 512U;
            const uint32_t bytes = frag < 7U ? 480U : 384U;
            assert(std::memcmp(actual, input[token].data() + frag * 480U, bytes) == 0);
            assert(actual[480U] == 0U);
        }
    }
    io.Finish();
}
void FlagAudit()
{
    constexpr uint32_t bs = 32U;
    const uint64_t bytes = ubx::LocalRecvBytes(bs);
    auto* recv =
        static_cast<uint8_t*>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(recv != MAP_FAILED);
    std::vector<uint8_t> relay(ubx::kServers * bs * 3776U, 0U);
    recv[bytes - 1U] = 1U;
    constexpr uint32_t lowerOffset = 7488U, upperOffset = 3744U;
    relay[3744U] = 0xffU;  // 双包首槽的旧 Flag 字节属于 payload。
    relay[bs * 3776U + upperOffset + 28U] = 1U;
    const std::array<uint32_t, 2U> packetFlags{lowerOffset, upperOffset};
    std::array<uint64_t, 56U * 4U> errors{};
    ubx::DispatchFlagAuditArgs audit{Address(recv),
                                     Address(relay.data()),
                                     Address(errors.data()),
                                     bs,
                                     0U,
                                     Address(relay.data() + bs * 3776U),
                                     Address(packetFlags.data()),
                                     1U,
                                     1U};
    for (uint32_t c = 0U; c < 56U; ++c) {
        Stage2KernelTest::Core() = c;
        ubx_dispatch_flag_audit(reinterpret_cast<GM_ADDR>(&audit));
    }
    uint64_t total = 0U;
    for (uint32_t c = 0U; c < 56U; ++c) total += errors[c * 4U];
    assert(total == 2U);
    assert(munmap(recv, bytes) == 0);
}
// 只延迟最后一片，验证BS128不会在前八片到达后提前读取正文。
void LocalRouteFragments()
{
    constexpr uint32_t epochValue = 258U;
    for (uint32_t bs : {32U, 64U, 128U}) {
        const uint32_t fragments = ubx::LocalRouteFragmentCount(bs);
        const uint32_t slotBytes = ubx::LocalRouteCopySlotBytes(bs);
        std::vector<uint32_t> route(bs * 8U), slots(ubx::LocalRouteCopyBytes(bs) / 4U, 0U);
        for (uint32_t word = 0U; word < route.size(); ++word) route[word] = word + 7U;
        alignas(32) std::array<uint8_t, 8192U> storage{};
        alignas(32) std::array<uint32_t, 8> completed;
        completed.fill(epochValue - 1U);
        const AscendC::LocalTensor<uint8_t> workspace(storage.data(), storage.size());
        ubx::VectorEpoch epoch(workspace[6144U]);
        epoch.Begin(Address(completed.data()));
        const uint32_t sourceLane = 3U;
        auto* slot = slots.data() + sourceLane * slotBytes / 4U;
        PublishLocalRoute(Address(route.data()), Address(slot), bs, workspace, epoch, ubx::NoSenderProfile{});
        auto* last = slot + (fragments - 1U) * 128U + 120U;
        std::fill_n(last, 8U, epochValue - 1U);
        uint32_t polls = 0U;
        Stage2KernelTest::ReadObserver() = [&](uint64_t address, uint32_t) {
            if (address == Address(slot + 120U) && ++polls == 2U) std::fill_n(last, 8U, epochValue);
            if (address == Address(slot)) assert(polls == 2U);
        };
        ReadLocalRoute(Address(route.data()), Address(slots.data()), bs, 0U, sourceLane, workspace, epoch,
                       ubx::NoSenderProfile{});
        Stage2KernelTest::ReadObserver() = {};
        assert(polls == 2U && std::memcmp(storage.data(), route.data(), route.size() * 4U) == 0);
        std::fill_n(storage.data(), route.size() * 4U, uint8_t(0));
        ReadLocalRoute(Address(route.data()), 0U, bs, 0U, 0U, workspace, epoch, ubx::NoSenderProfile{});
        assert(std::memcmp(storage.data(), route.data(), route.size() * 4U) == 0);
        epoch.ReleaseInput();
    }
}
// 中转使用BS128的两组路由和规划临时区时，机内MTE3的八个源槽仍可读。
void RelayPlanPreservesLocalSlots()
{
    constexpr uint32_t bs = 128U, rank = 0U, worker = ubx::kDispatchRelayWorkers - 1U;
    std::vector<uint32_t> routes(ubx::GlobalRouteBytes(bs) / 4U, UINT32_MAX);
    for (uint32_t source : {16U, 24U})
        for (uint32_t token = 0U; token < bs; ++token) routes[(source * bs + token) * ubx::kTopK] = rank;
    RouteFixture fixture(bs, rank);
    ubx::DispatchLaunchArgs launch{};
    fixture.Prepare(routes, 1U, launch);
    alignas(32) std::array<uint8_t, ubx::kRelayWorkspaceBytes + ubx::kVectorEpochBytes> storage{};
    std::fill_n(storage.data(), ubx::kRelayRoutesOffset, uint8_t(0x5a));
    alignas(32) std::array<uint32_t, 8> completed{};
    std::array<uint64_t, ubx::kRanksPerServer> bases{};
    ubx::RelayLaunchArgs args{};
    args.recvBases = Address(bases.data());
    args.rank = rank;
    args.bs = bs;
    const AscendC::LocalTensor<uint8_t> workspace(storage.data(), storage.size());
    ubx::VectorEpoch epoch(workspace[ubx::kRelayWorkspaceBytes]);
    epoch.Begin(Address(completed.data()));
    AscendC::TPipe pipe;
    RelayDeviceIo io{workspace, &pipe};
    ubx::RelayProfile profile{};
    ubx::NoSenderProfile trace;
    PrepareRelayRoutes(launch.routes, rank, bs, worker, workspace, epoch, io.routeSend, trace);
    ubx::PrepareRelayWork<ubx::kDispatchRelayWorkers>(io, args, worker, workspace, profile, trace);
    io.VectorToScalar();
    assert(profile.totalDeliveries == 2U * bs && profile.ownedDeliveries != 0U);
    assert(std::all_of(storage.begin(), storage.begin() + ubx::kRelayRoutesOffset,
                       [](uint8_t byte) { return byte == 0x5aU; }));
    epoch.Join();
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
    epoch.Release();
}

template <uint32_t bs = 32U>
void Dispatch(bool nonempty, bool relayInput = false, bool capture = false, bool coreTotal = false, bool split = false,
              uint32_t rank = 0U)
{
    // 空路由、本地发送和预填relay三种来源：真实56核转发/接收并发及收尾。
    const uint32_t peerRank = ubx::kRanksPerServer - rank;
    const uint32_t upperPeer = peerRank + 8U;
    const uint32_t sourceRank = relayInput ? peerRank : rank;
    const bool extraTokens = rank == ubx::kRanksPerServer;
    constexpr uint32_t capacity = 3U * hits + 2U;
    std::vector<uint32_t> routes(ubx::kRanks * bs * 8U, UINT32_MAX);
    alignas(32) std::array<uint8_t, capacity * ubx::kReceiverRowBytes> output{};
    std::vector<uint8_t> hidden(bs * 3584U, 13U), scales(bs * 128U, 0U);
    std::vector<uint32_t> weights(bs * 8U);
    for (uint32_t i = 0U; i < weights.size(); ++i) weights[i] = 0x3f000000U + i;
    std::array<ubx::DispatchOutputSegment, ubx::kDispatchOutputSegments> segments{};
    std::array<uint64_t, 16> bases{};
    std::array<TileXRRDMADeviceView, ubx::kActiveSenderCores> views{};
    alignas(64) std::array<uint64_t, 8> qpState{};
    for (auto& view : views) {
        view.version = TILEXR_RDMA_DEVICE_VERSION;
        view.structBytes = sizeof(view);
        view.queue.state = Address(qpState.data());
        view.queue.pendingCapacity = 128U;
    }
    const uint64_t recvBytes = ubx::LocalRecvBytes(bs);
    void* recv = mmap(nullptr, recvBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(recv != MAP_FAILED);
    alignas(32) std::array<uint8_t, ubx::kServers * bs * 3776U> relay{};
    alignas(32) std::array<uint8_t, bs * 3776U> upperRelay{};
    std::vector<uint8_t> planStorage(ubx::kDispatchPlanBytes + 31U, 0U);
    auto* plan = reinterpret_cast<uint8_t*>((Address(planStorage.data()) + 31U) & ~uint64_t(31U));
    ubx::DispatchLaunchArgs a{};
    a.sender.remote.qpViews = Address(views.data());
    a.sender.remote.config.rank = rank;
    a.sender.remote.config.bs = bs;
    // 无任务发送也下发QP state预取，提供合法的空队列配置。
    a.sender.remote.config.layout = {0U, 0x20000U, 0x30000U, 0x40000U, 0x40220U, 0x50000U};
    bases.fill(Address(recv));
    // 两个sender的本rank路由地址由RouteFixture在每轮启动前填入。
    a.sender.local = {
        0U, Address(hidden.data()), Address(scales.data()), Address(weights.data()), Address(bases.data()), rank, bs};
    a.relay.relayBuffer = Address(relay.data() + bs * 3776U);
    a.relay.upperSourceBuffer = Address(upperRelay.data());
    a.relay.recvBases = Address(bases.data());
    a.relay.rank = rank;
    a.relay.bs = bs;
    a.receiver = {Address(recv), Address(output.data()), Address(segments.data()), 0U, capacity, rank, bs,
                  Address(plan)};
    constexpr uint32_t copyWords = ubx::LocalRouteCopySlotBytes(bs) / 4U;
    alignas(512) std::array<uint32_t, ubx::kRoutePeers * copyWords> localCopies{}, published{};
    std::array<uint64_t, ubx::kRoutePeers> localTargets{};
    for (uint32_t lane = 0U; lane < localTargets.size(); ++lane)
        localTargets[lane] = Address(published.data() + lane * copyWords);
    a.localRoutes = {Address(localTargets.data()), Address(localCopies.data())};
    std::array<ubx::SenderProfileRecord, 56> profiles{};
    std::vector<uint64_t> events(capture ? ubx::kDispatchEventStorageBytes / 8U : 0U);
    ubx::DispatchProfileArgs profiled{a, Address(profiles.data()), Address(events.data())};
    // 两侧哨兵检查32 B步长；首尾模式events为0，错误写入不能被完整事件区掩盖。
    std::array<ubx::CoreTotalRecord, 58> totals{};
    totals.front() = {7U, 8U, 9U, 10U};
    totals.back() = totals.front();
    if (coreTotal) {
        profiled.profiles = Address(totals.data() + 1U);
        profiled.events = 0U;
    }
    auto* completed = reinterpret_cast<uint32_t*>(ubx::ReceiverEpochAddress(a.receiver));
    // 预填对端同lane的中转输入，执行24核转发及16核接收。
    const auto fillRelay = [&](uint32_t round) {
        if (!relayInput) return;
        std::array<uint8_t, 3840> payload{};
        std::fill(payload.begin(), payload.begin() + 3584U, uint8_t(13U + round));
        std::fill(payload.begin() + 3584U, payload.begin() + 3696U, uint8_t(29U + round));
        std::memcpy(payload.data() + 3712U, weights.data() + (bs - 1U) * 8U, 32U);
        auto* slot = relay.data() + (bs + bs - 1U) * 3776U;
        std::memcpy(slot, payload.data(), 3744U);
        const uint32_t epoch = round + 1U;
        for (uint32_t word = 0U; word < 8U; ++word) std::memcpy(slot + 3744U + word * 4U, &epoch, 4U);
        if (split) {
            auto* upper = upperRelay.data() + (bs - 1U) * 3776U;
            std::memcpy(upper, slot, 3776U);
            std::fill_n(upper, 3584U, uint8_t(61U + round));
        }
    };
    RouteFixture routeFixture(bs, rank);
    // 不清status、不清recv，改变payload连跑9轮；空/有效路由交替，验证无陈旧Flag误命中。
    for (uint32_t round = 0U; round < 9U; ++round) {
        profiled.relayWatchDetail = round == 8U;
        if (coreTotal) std::fill(totals.begin() + 1U, totals.end() - 1U, ubx::CoreTotalRecord{});
        const bool active = nonempty && round % 2U == 0U;
        std::fill(routes.begin(), routes.end(), UINT32_MAX);
        if (active)
            for (uint32_t e = 0U; e < hits; ++e)
                routes[(sourceRank * bs + bs - 1U) * 8U + e] = rank * ubx::kExpertsPerRank + expertBegin + e;
        if (active && split)
            for (uint32_t e = 0U; e < hits; ++e) {
                const uint32_t expertId = rank * ubx::kExpertsPerRank + expertBegin + e;
                if (relayInput) routes[(upperPeer * bs + bs - 1U) * 8U + e] = expertId;
                routes[(rank * bs + bs - 1U) * 8U + e] = expertId;
            }
        if (active && extraTokens) {
            routes[(rank * bs + 0U) * 8U + 3U] = rank * ubx::kExpertsPerRank + expertBegin;
            routes[(rank * bs + 9U) * 8U + 5U] = rank * ubx::kExpertsPerRank + expertBegin;
        }
        std::fill(hidden.begin(), hidden.end(), uint8_t(13U + round));
        for (uint32_t token = 0U; token < bs; ++token) {
            std::fill_n(scales.data() + token * 128U, 112U, uint8_t(29U + round));
        }
        if (active) fillRelay(round);
        routeFixture.Prepare(routes, round + 1U, a);
        profiled.dispatch = a;
        // 模拟其他机内生产rank写来的分片；当前rank的发布由完整入口真实执行。
        for (uint32_t source = 1U; source < ubx::kRoutePeers; ++source) {
            auto* slot = localCopies.data() + source * copyWords;
            for (uint32_t fragment = 0U; fragment < ubx::LocalRouteFragmentCount(bs); ++fragment) {
                auto* dest = slot + fragment * 128U;
                const uint32_t offset = fragment * 120U;
                std::copy_n(routes.data() + (rank + source) * bs * 8U + offset, std::min(120U, bs * 8U - offset), dest);
                std::fill_n(dest + 120U, 8U, round + 1U);
            }
        }
        Launch(
            56U,
            [&] {
                // 完整入口的首条参数搬入延迟到消费者等待，覆盖四种角色及生产/打点入口。
                Stage2KernelTest::DeferNextMte2() = true;
                Stage2KernelTest::UbAllocations().clear();
                if (coreTotal) {
                    ubx_dispatch_core_total(reinterpret_cast<GM_ADDR>(&profiled));
                    // 每条真实业务分支恰好读两次时钟；第三次仅在测试中读取以核验。
                    assert(AscendC::GetSystemCycle() == 3U);
                    assert(Stage2KernelTest::UbAllocations().size() == 2U);
                } else if (capture)
                    ubx_dispatch_profile(reinterpret_cast<GM_ADDR>(&profiled));
                else
                    ubx_dispatch(reinterpret_cast<GM_ADDR>(&a));
                assert(!Stage2KernelTest::DeferredMte2());
            },
            active ? UINT32_MAX : ubx::kDispatchRelayBegin + 4U,
            [&] {
                // 首尾记录必须在全核汇合之后写回，迟到核未进入时不能提前完成。
                if (coreTotal)
                    for (uint32_t c = 0U; c < 56U; ++c) assert(totals[c + 1U].end == 0U);
                // 无任务的跨server核也属于56核屏障；它迟到时recv绝不能提前清理。
                if (active)
                    for (uint32_t e = 0U; e < hits; ++e) {
                        const auto* slot = reinterpret_cast<const uint8_t*>(recv) +
                                           ubx::LocalSlotOffset(expertBegin + e, sourceRank, bs - 1U, bs);
                        for (uint32_t f = 0U; f < 8U; ++f)
                            for (uint32_t word = 0U; word < 8U; ++word) {
                                uint32_t value;
                                std::memcpy(&value, slot + f * 512U + 480U + word * 4U, 4U);
                                assert(value == round + 1U);
                            }
                    }
            });
        // 前四核每轮各发布一个BB，四个QP回收后整轮才完成。
        for (uint32_t core = 0U; core < 4U; ++core) {
            const auto& queue = routeFixture.queues[core];
            const auto& view = routeFixture.views[core];
            assert(queue.state.producer == round + 1U);
            assert(queue.state.completed == queue.state.producer);
            assert(queue.state.cqConsumer == round + 1U && queue.state.reserved[3] == 0U);
            assert(queue.state.reserved[1] == round + 1U && queue.state.reserved[2] == round + 1U);
            const uint8_t* wire = queue.sq.data() + round * 64U;
            const auto be = [&](uint32_t offset, uint32_t count) {
                uint64_t value = 0U;
                for (uint32_t i = 0U; i < count; ++i) value = (value << 8U) | wire[offset + i];
                return value;
            };
            const uint32_t routeBytes = bs * 8U * sizeof(uint16_t) + 32U;
            assert(be(20U, 4U) == routeBytes);
            assert(be(32U, 8U) == view.remoteAddress + routeFixture.remoteOffsets[core]);
            assert(be(48U, 8U) == Address(routeFixture.SendBody(core)));
            assert(be(56U, 4U) == routeBytes && be(60U, 4U) == (view.localKey | 0x80000000U));
            assert(queue.sq[(round + 1U) * 64U] == 0xffU);
            for (uint32_t word = 0U; word < 8U; ++word) assert(routeFixture.SendFlag(core)[word] == round + 1U);
        }
        for (uint32_t target = 1U; target < ubx::kRoutePeers; ++target) {
            const auto* slot = published.data() + target * copyWords;
            for (uint32_t fragment = 0U; fragment < ubx::LocalRouteFragmentCount(bs); ++fragment) {
                const auto* data = slot + fragment * 128U;
                const uint32_t offset = fragment * 120U;
                assert(
                    std::equal(data, data + std::min(120U, bs * 8U - offset), routes.data() + rank * bs * 8U + offset));
                assert(std::all_of(data + 120U, data + 128U, [&](uint32_t word) { return word == round + 1U; }));
            }
        }
        if (coreTotal) {
            for (uint32_t c = 0U; c < 56U; ++c) {
                const auto& p = totals[c + 1U];
                assert(p.start == 1U && p.end == 2U && p.status == 0U && p.active == 1U);
            }
            assert(totals.front().start == 7U && totals.front().active == 10U);
            assert(totals.back().start == 7U && totals.back().active == 10U);
        }
        if (capture)
            for (uint32_t c = 0U; c < 56U; ++c) {
                const auto& p = profiles[c];
                assert(p.status == 0U && p.active == 1U && p.eventDropped == 0U && p.eventCount >= 4U &&
                       p.eventCount <= ubx::DispatchEventCapacity(c));
                uint64_t previous = p.start;
                bool planDone = false, readyDone = false, clearDone = false;
                bool watchDetail = false, watchBegin = false, watchEnd = false;
                uint32_t routeBegin = 0U, routeEnd = 0U, routeObserved = 0U, localConfirmed = 0U, allPeersReady = 0U;
                uint32_t infoBegin = 0U, infoEnd = 0U, prefixBegin = 0U, prefixEnd = 0U, countPublishBegin = 0U,
                         countPublishEnd = 0U, countReadBegin = 0U, countReadEnd = 0U;
                uint32_t segmentBegin = 0U, segmentEnd = 0U;
                const bool receiver = c < ubx::kDispatchLocalBegin || c >= ubx::kDispatchReceiverBegin;
                const bool localSender = c >= ubx::kDispatchLocalBegin && c < ubx::kDispatchRelayBegin;
                uint64_t localDrainBegin = 0U, localDrainEnd = 0U, relayPlanBegin = 0U, relayPlanEnd = 0U;
                uint64_t relayWatchBegin = 0U, peerRouteWaitBegin = 0U;
                uint32_t routeSends = 0U;
                uint32_t groups = 0U, firstReady = 0U, loadSources = 0U, outputSources = 0U, allIssued = 0U;
                for (uint32_t e = 0U; e < p.eventCount; ++e) {
                    const uint64_t packed = events[ubx::DispatchEventOffset(c) / 8U + e * 2U];
                    const uint32_t event = uint32_t(packed & 0xffffU);
                    watchDetail |= event >= 1400U && event <= 1425U;
                    watchBegin |= event == ubx::profile::WatchBegin;
                    watchEnd |= event == ubx::profile::WatchEnd;
                    // 路由打点仅随末轮detail开启；全部16个接收核各报告自己的外部Flag。
                    routeBegin += event == ubx::profile::RouteSyncBegin;
                    routeEnd += event == ubx::profile::RouteSyncEnd;
                    routeObserved += event == ubx::profile::RoutePeerFlagObserved;
                    localConfirmed += event == ubx::profile::RouteLocalPrefetchConfirmed;
                    allPeersReady += event == ubx::profile::RouteAllPeersReady;
                    infoBegin += event == ubx::profile::ReceiverInfoSyncBegin;
                    infoEnd += event == ubx::profile::ReceiverInfoSyncEnd;
                    prefixBegin += event == ubx::profile::ReceiverPrefixPublishBegin;
                    prefixEnd += event == ubx::profile::ReceiverPrefixPublishEnd;
                    if (c == ubx::kDispatchReceiverBegin && event == ubx::profile::RoutePeerFlagWaitBegin)
                        assert(prefixEnd == 1U);
                    countPublishBegin += event == ubx::profile::ReceiverCountPublishBegin;
                    countPublishEnd += event == ubx::profile::ReceiverCountPublishEnd;
                    countReadBegin += event == ubx::profile::ReceiverCountReadBegin;
                    countReadEnd += event == ubx::profile::ReceiverCountReadEnd;
                    assert(event != ubx::profile::ReceiverTailPublishBegin &&
                           event != ubx::profile::ReceiverTailPublishEnd);
                    segmentBegin += event == ubx::profile::ReceiverSegmentPublishBegin;
                    segmentEnd += event == ubx::profile::ReceiverSegmentPublishEnd;
                    if (event == ubx::profile::PlanEnd) groups = uint32_t((packed >> 16U) & 0xffffU);
                    firstReady += event == ubx::profile::ReceiverFirstDataReady;
                    loadSources += event == ubx::profile::ReceiverLoadIssued;
                    if (event == ubx::profile::LocalIssueEnd && receiver) {
                        const uint32_t first = uint32_t((packed >> 16U) & 0xffffU),
                                       rows = uint32_t((packed >> 32U) & 0xffU);
                        assert(first == outputSources && rows >= 1U && rows <= ubx::kReceiverBatchRows);
                        outputSources += rows;
                    }
                    if (event == ubx::profile::ReceiverPayloadsIssued) {
                        assert(uint32_t((packed >> 16U) & 0xffffU) == groups);
                        ++allIssued;
                    }
                    planDone |= event == ubx::profile::ReceiverStateInitEnd;
                    readyDone |= event == ubx::profile::ReceiverReadyWaitEnd;
                    clearDone |= event == ubx::profile::ReceiverClearDrainEnd;
                    const uint64_t timestamp = events[ubx::DispatchEventOffset(c) / 8U + e * 2U + 1U];
                    if (event == ubx::profile::LocalSenderDrainBegin) localDrainBegin = timestamp;
                    routeSends += event == ubx::profile::RouteSendEnd;
                    if (event == ubx::profile::LocalSenderDrainEnd) localDrainEnd = timestamp;
                    if (!receiver && event == ubx::profile::PlanBegin) relayPlanBegin = timestamp;
                    if (!receiver && event == ubx::profile::PlanEnd) {
                        const uint32_t worker = localSender ? ubx::kRelayCores + c - ubx::kDispatchLocalBegin
                                                            : c - ubx::kDispatchRelayBegin;
                        const uint32_t total = active && relayInput ? hits * (split ? 2U : 1U) : 0U;
                        const uint32_t owned = (worker + 1U) * total / ubx::kDispatchRelayWorkers -
                                               worker * total / ubx::kDispatchRelayWorkers;
                        assert(((packed >> 32U) & 0xffU) == owned);
                    }
                    if (event == ubx::profile::PlanEnd) relayPlanEnd = timestamp;
                    if (event == ubx::profile::WatchBegin) relayWatchBegin = timestamp;
                    if (event == ubx::profile::RoutePeerFlagWaitBegin && peerRouteWaitBegin == 0U)
                        peerRouteWaitBegin = timestamp;
                    assert(timestamp >= p.start && timestamp <= p.end);
                    assert(timestamp >= previous);
                    previous = timestamp;
                }
                // 完整入口detail=false保留规划事件，epoch模式不生成清理事件。
                const bool routeDetail = round == 8U && c >= ubx::kDispatchLocalBegin;
                assert(routeBegin == uint32_t(routeDetail) && routeEnd == uint32_t(routeDetail));
                assert(routeSends == uint32_t(routeDetail && c >= ubx::kDispatchRelayBegin &&
                                              c < ubx::kDispatchRelayBegin + ubx::kRouteGroups));
                assert(routeObserved == (routeDetail ? (!receiver ? 2U : 1U) : 0U));
                assert(localConfirmed == 0U);
                assert(allPeersReady == 0U);
                const uint32_t publications = round == 8U && c == ubx::kDispatchReceiverBegin ? 2U : 0U;
                const uint32_t receiverDetail = uint32_t(round == 8U && receiver);
                assert(infoBegin == receiverDetail && infoEnd == infoBegin);
                assert(segmentBegin == publications / 2U && segmentEnd == segmentBegin);
                assert(prefixBegin == publications && prefixEnd == prefixBegin);
                assert(countPublishBegin == receiverDetail && countPublishEnd == countPublishBegin);
                assert(countReadBegin == 0U && countReadEnd == 0U);
                if (receiver) {
                    assert(planDone && !readyDone && !clearDone);
                    assert(firstReady == uint32_t(groups != 0U) && loadSources == groups && outputSources == groups &&
                           allIssued == 1U);
                } else
                    assert(!planDone && !readyDone && !clearDone);
                if (!receiver) {
                    assert(watchDetail == (round == 8U));
                    assert(watchBegin && watchEnd);
                }
                if (localSender) {
                    const uint64_t localIssued = p.points[ubx::ProfileLocalIssued];
                    assert(localIssued > 0U && localIssued <= relayPlanBegin && relayPlanBegin <= relayPlanEnd &&
                           relayPlanEnd <= localDrainBegin && localDrainBegin <= localDrainEnd &&
                           localDrainEnd <= relayWatchBegin);
                    if (routeDetail) assert(localIssued <= peerRouteWaitBegin && peerRouteWaitBegin <= relayPlanBegin);
                }
            }
        for (uint32_t word = 0U; word < 8U; ++word) assert(completed[word] == round + 1U);
        const uint32_t localRows = active && (!relayInput || split) ? hits : 0U;
        const uint32_t peerRows = active && relayInput ? hits * (split ? 2U : 1U) : 0U;
        const uint64_t begin = Address(output.data());
        assert(segments[0].begin == begin);
        uint32_t row = 0U;
        for (uint32_t expert = 0U; expert < ubx::kExpertsPerRank; ++expert) {
            assert(segments[0].expertPrefix[expert] == row);
            const uint32_t expertId = rank * ubx::kExpertsPerRank + expert;
            for (uint32_t source = 0U; source < ubx::kRanks; ++source) {
                for (uint32_t token = 0U; token < bs; ++token) {
                    for (uint32_t topk = 0U; topk < ubx::kTopK; ++topk) {
                        if (routes[(source * bs + token) * ubx::kTopK + topk] != expertId) continue;
                        const auto* data = output.data() + row++ * ubx::kReceiverRowBytes;
                        const uint8_t hiddenByte = uint8_t((source == upperPeer ? 61U : 13U) + round);
                        assert(std::all_of(data, data + 3584U, [&](uint8_t value) { return value == hiddenByte; }));
                        assert(std::all_of(data + 3584U, data + 3696U,
                                           [&](uint8_t value) { return value == 29U + round; }));
                        assert(std::memcmp(data + 3712U, weights.data() + token * 8U, 32U) == 0);
                        std::array<uint32_t, 4> tail{};
                        std::memcpy(tail.data(), data + ubx::kReceiverIdentityOffset, 16U);
                        assert(tail[0] == expertId && tail[1] == source && tail[2] == token && tail[3] == topk);
                    }
                }
            }
        }
        assert(row == localRows + peerRows + 2U * uint32_t(active && extraTokens));
        assert(segments[0].expertPrefix[ubx::kExpertsPerRank] == row);
        assert(segments[0].end == begin + uint64_t(row) * ubx::kReceiverRowBytes);
        if (relayInput && active) {
            const auto* slot = relay.data() + (bs + bs - 1U) * 3776U;
            for (uint32_t word = 0U; word < 8U; ++word) {
                uint32_t value;
                std::memcpy(&value, slot + 3744U + word * 4U, 4U);
                assert(value == round + 1U);
            }
        }
        // 不清Flag；空轮保留上一有效轮epoch，但不得误当作本轮已到达。
        const uint32_t retained = nonempty ? (active ? round + 1U : round) : 0U;
        for (uint32_t e = 0U; e < hits; ++e)
            for (uint32_t f = 0U; f < 8U; ++f) {
                const auto* slot = reinterpret_cast<const uint8_t*>(recv) +
                                   ubx::LocalSlotOffset(expertBegin + e, sourceRank, bs - 1U, bs);
                uint32_t value;
                std::memcpy(&value, slot + f * 512U + 480U, 4U);
                assert(value == retained);
            }
    }
    assert(munmap(recv, recvBytes) == 0);
}
}  // namespace
int main()
{
    LocalRouteFragments();
    ProfileEventBounds(ubx::kDispatchEventCapacity);
    ProfileEventBounds(ubx::kDispatchRelayEventCapacity);
    // CPU和Host共用布局，逐核区间连续且最后一核不得超出GM分配。
    for (uint32_t core = 0U; core < ubx::kDispatchCores; ++core)
        assert(ubx::DispatchEventOffset(core) + ubx::DispatchEventCapacity(core) * 16U ==
               ubx::DispatchEventOffset(core + 1U));
    assert(ubx::DispatchEventOffset(ubx::kDispatchCores) == ubx::kDispatchEventStorageBytes);
    DispatchArgumentPrefetch<ubx::DispatchLaunchArgs>();
    DispatchArgumentPrefetch<ubx::DispatchProfileArgs>();
    for (uint32_t bs : {32U, 64U, 128U}) Receiver(bs);
    RelayRouteSynchronization();
    RelayPlanPreservesLocalSlots();
    RouteFlagDirectComparison();
    RouteSynchronization(0U);
    RouteSynchronization(15U);
    for (uint32_t core = 1U; core < 15U; ++core) RouteSynchronization(core);
    EpochFlagComparison();
    ReceiverVectorTail();
    VectorEpochConsumption();
    RelayDoubleLoad();
    FlagAudit();
    Dispatch(false);
    Dispatch(true);
    Dispatch(true, true);
    Dispatch(true, true, true);
    Dispatch(false, false, false, true);
    Dispatch(true, false, false, true);
    Dispatch(true, true, false, true);
    Dispatch(true, true, true, false, true);
    Dispatch(true, true, true, false, true, 16U);
    Dispatch<64U>(true, true, false, false, true, 16U);
    Dispatch<128U>(true, true, false, true, true, 16U);
}
