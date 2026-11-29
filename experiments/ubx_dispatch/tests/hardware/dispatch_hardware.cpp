/* 功能：准备完整EP32的payload及组内分片路由复制连接，连续运行并保留逐轮原始记录。
 * 前四个中转核各独占一个目标组QP，验证每轮的单块路由WQE和CQ完成进度。 */
#include "control.h"
#include "dispatch_fixture.h"
#include "../sender_reference.h"
#include "ubx/dispatch_profile.h"
#include "ubx/round_barrier.h"
#include "ubx/route_sync.h"
#include "ep32_transport.h"
#include "clock_wait.h"
#ifdef UBX_DEEPEP_RDMA
#include <deep_ep/comm/rdma_wire.hpp>
#endif
#include <acl/acl.h>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <map>
namespace {
using fixture::require;
void Check(int rc, const char* text)
{
    if (rc) throw std::runtime_error(std::string(text) + ": " + std::to_string(rc));
}
uint64_t Addr(const void* p)
{
    return reinterpret_cast<uint64_t>(p);
}
void* Allocate(size_t bytes)
{
    void* p = nullptr;
    Check(aclrtMalloc(&p, bytes, ACL_MEM_MALLOC_HUGE_FIRST), "allocate");
    return p;
}
void Upload(void* p, const void* data, size_t bytes)
{
    Check(aclrtMemcpy(p, bytes, data, bytes, ACL_MEMCPY_HOST_TO_DEVICE), "upload");
}
void Download(void* p, uint64_t address, size_t bytes)
{
    Check(aclrtMemcpy(p, bytes, reinterpret_cast<void*>(address), bytes, ACL_MEMCPY_DEVICE_TO_HOST), "download");
}
// Keep the existing queue evidence schema while reading the selected backend's
// actual persistent state. The independent payload/output oracle is unchanged.
int CopyQueueState(TileXRRDMADeviceState& out, uint64_t address)
{
#ifdef UBX_DEEPEP_RDMA
    deep_ep::rdma::QueueState state{};
    const int rc =
        aclrtMemcpy(&state, sizeof(state), reinterpret_cast<void*>(address), sizeof(state), ACL_MEMCPY_DEVICE_TO_HOST);
    if (rc) return rc;
    out.producer = state.sq_head;
    out.completed = state.sq_completed;
    out.cqConsumer = state.cq_completed;
    out.error = uint32_t(state.error);
    out.syndrome = state.syndrome;
    out.reserved[1] = state.wr_head;
    out.reserved[2] = state.cq_head;
    out.reserved[3] = state.wr_head - state.wr_completed;
    return 0;
#else
    return aclrtMemcpy(&out, sizeof(out), reinterpret_cast<void*>(address), sizeof(out), ACL_MEMCPY_DEVICE_TO_HOST);
#endif
}
#ifdef UBX_DEEPEP_RDMA
// Read only after the original stream failure. Keep descriptor bytes in the
// local evidence file so diagnostics do not change successful kernel timing.
void WriteQueueWire(std::ostream& out, const TileXRRDMADeviceView& view, const TileXRRDMADeviceState& state)
{
    std::array<uint32_t, 16> cqe{};
    std::array<uint32_t, 64> sq{};
#ifdef UBX_RDMA_CAPTURE_VIEW
    deep_ep::rdma::QueueState captured{};
    const int captureCopy = aclrtMemcpy(&captured, sizeof(captured), reinterpret_cast<void*>(view.queue.state),
                                        sizeof(captured), ACL_MEMCPY_DEVICE_TO_HOST);
#endif
    const auto& queue = view.queue;
    const uint64_t cqSlot = state.cqConsumer & (queue.cqDepth - 1U);
    const uint64_t sqSlot = state.completed & (queue.sqDepth - 1U);
    const int cqCopy =
        aclrtMemcpy(cqe.data(), sizeof(cqe), reinterpret_cast<void*>(queue.cq + cqSlot * queue.cqEntryBytes),
                    sizeof(cqe), ACL_MEMCPY_DEVICE_TO_HOST);
    const size_t first = std::min(sizeof(sq), size_t(queue.sqDepth - sqSlot) * 64U);
    int sqCopy = aclrtMemcpy(sq.data(), sizeof(sq), reinterpret_cast<void*>(queue.sq + sqSlot * 64U), first,
                             ACL_MEMCPY_DEVICE_TO_HOST);
    if (!sqCopy && first < sizeof(sq))
        sqCopy = aclrtMemcpy(reinterpret_cast<uint8_t*>(sq.data()) + first, sizeof(sq) - first,
                             reinterpret_cast<void*>(queue.sq), sizeof(sq) - first, ACL_MEMCPY_DEVICE_TO_HOST);
    out << ",\"wire\":{\"cq_copy_error\":" << cqCopy << ",\"sq_copy_error\":" << sqCopy << ",\"qpn\":" << queue.qpn
        << ",\"local_base\":" << view.localAddress << ",\"local_bytes\":" << view.localBytes
        << ",\"remote_base\":" << view.remoteAddress << ",\"remote_bytes\":" << view.remoteBytes
        << ",\"local_key\":" << view.localKey << ",\"remote_key\":" << view.remoteKey
        << ",\"sq_start\":" << state.completed << ",\"wr_start\":" << state.reserved[1] - state.reserved[3]
        << ",\"cq_words\":[";
    if (!cqCopy)
        for (size_t i = 0; i < cqe.size(); ++i) {
            if (i) out << ',';
            out << cqe[i];
        }
    out << "],\"sq_words\":[";
    if (!sqCopy)
        for (size_t i = 0; i < sq.size(); ++i) {
            if (i) out << ',';
            out << sq[i];
        }
    out << ']';
#ifdef UBX_RDMA_CAPTURE_VIEW
    out << ",\"capture_copy_error\":" << captureCopy;
    if (!captureCopy)
        out << ",\"loaded_local\":" << captured.reserved[2] << ",\"loaded_keys\":" << captured.reserved[3];
#endif
    out << '}';
}
#endif
void Transport(bool memory, const std::string& bootstrap, const char* nic)
{
    setenv("TILEXR_ENABLE_IPC", memory ? "1" : "0", 1);
    setenv("TILEXR_ENABLE_RDMA", memory ? "0" : "1", 1);
    setenv("TILEXR_ENABLE_CREDIT_IPC", "0", 1);
    setenv("TILEXR_ENABLE_UDMA", "0", 1);
    setenv("TILEXR_ENABLE_SDMA", "0", 1);
    setenv("TILEXR_COMM_ID", bootstrap.c_str(), 1);
    setenv("TILEXR_RDMA_DEVICE", nic, 1);
    setenv("TILEXR_RDMA_MODE", "aiv", 1);
    setenv("TILEXR_RDMA_DMA_MODE", "indep_ub", 1);
    setenv("TILEXR_RDMA_DB_MODE", "hard", 1);
}
struct Round {
    void* args = nullptr;
    void* output = nullptr;
    void* metadata = nullptr;
    void* profiles = nullptr;
    void* events = nullptr;
    void* barrierTiming = nullptr;
    void* auditArgs = nullptr;
    void* auditErrors = nullptr;
    void* localRouteBases = nullptr;
    void* remoteRouteBases = nullptr;
    void* routeRemoteOffsets = nullptr;
    dispatch_fixture::Reference expected;
    uint32_t capacityRows = 0U;
    aclrtEvent start = nullptr, stop = nullptr;
};
void WriteRecord(std::ostream& out, const ubx::SenderProfileRecord& p)
{
    out << "{\"start\":" << p.start << ",\"end\":" << p.end << ",\"status\":" << p.status
        << ",\"count\":" << p.eventCount << ",\"dropped\":" << p.eventDropped << ",\"ticks\":[";
    for (uint32_t i = 0U; i < ubx::ProfileStageCount; ++i) {
        if (i) out << ',';
        out << p.ticks[i];
    }
    out << "],\"points\":[";
    for (uint32_t i = 0U; i < ubx::ProfilePointCount; ++i) {
        if (i) out << ',';
        out << p.points[i];
    }
    out << "]}";
}
}  // namespace
int main(int argc, char** argv)
{
    if (argc < 17 || argc > 21 || argc == 20) {
        std::cerr << "node device coordinator port kernel barrier_kernel output BS warmup measured seed random nic "
                     "tick_hz barrier_only case_routes [local_ranks [profile [clock_models sleep_kernel]]]\n";
        return 2;
    }
    try {
        const uint32_t node = std::stoul(argv[1]), device = std::stoul(argv[2]), port = std::stoul(argv[4]);
        const uint32_t bs = std::stoul(argv[8]), warmup = std::stoul(argv[9]), measured = std::stoul(argv[10]);
        const uint32_t rounds = warmup + measured, seed = std::stoul(argv[11]);
        const bool random = std::stoul(argv[12]) != 0U, barrierOnly = std::stoul(argv[15]) != 0U;
        const uint64_t tickHz = std::stoull(argv[14]);
        const std::string output = argv[7];
        const uint32_t localRanks = argc >= 18 ? std::stoul(argv[17]) : 16U;
        require(localRanks == 16U, "replicate4 requires 16 ranks per server");
        const uint32_t profileMode = argc >= 19 ? std::stoul(argv[18]) : 1U;
        // 0生产、1完整细节、2仅首尾；模式在Host选择，kernel内部不做运行时分支。
        require(profileMode <= 2U, "profile must be 0, 1 or 2");
        const bool profile = profileMode != 0U, fullProfile = profileMode == 1U, coreTotalOnly = profileMode == 2U;
        const char* profileName = coreTotalOnly ? "core-total" : fullProfile ? "full" : "none";
        const char* kernelSymbol = coreTotalOnly ? "ubx_dispatch_core_total"
                                   : fullProfile ? "ubx_dispatch_profile"
                                                 : "ubx_dispatch";
        const auto activeRanks = dispatch_fixture::ActiveRanks(localRanks);
        require(!random && node < activeRanks.size() && (bs == 32U || bs == 64U || bs == 128U) && rounds > 0U &&
                    rounds <= 64U && tickHz,
                "invalid bounds");
        const uint32_t rank = activeRanks[node], lane = node % localRanks, server = node / localRanks;
        const bool clockAligned = argc == 21;
        clock_test::Model localClock, bridgeClock;
        if (clockAligned) {
            require(localRanks == 16 && profile && !barrierOnly, "clock alignment requires full profiled EP32");
            const std::string directory = argv[19];
            localClock = clock_test::Load(directory + "/local" + std::to_string(lane) + ".model", int(lane), tickHz);
            bridgeClock = clock_test::Load(directory + "/bridge.model", int(server), tickHz);
        }
        ubx::DispatchLayout queried{};
        Check(ubxDispatchGetLayout(bs, &queried), "query layout");
        require(queried.epSize == ubx::kRanks && queried.planBytes == ubx::kDispatchPlanBytes &&
                    queried.recvBytes == ubx::LocalRecvBytes(bs) && queried.sendersPerGroup == ubx::kSendersPerGroup &&
                    queried.localRouteCopyBytes == ubx::LocalRouteCopyBytes(bs) &&
                    queried.outputSegmentsBytes == ubx::kDispatchOutputSegments * sizeof(ubx::DispatchOutputSegment) &&
                    queried.segmentCapacityRows == ubx::DispatchSegmentRows(bs),
                "Host/kernel layout mismatch");
        Control control(argv[3], argv[4]);
        uint32_t sequence = 0U;
        const std::string run = std::to_string(port);
        const auto hostGate = [&](const char* phase) {
            control.exchange("{\"run_id\":\"" + run + "\",\"node\":" + std::to_string(node) +
                             ",\"sequence\":" + std::to_string(sequence++) + ",\"phase\":\"" + phase + "\"}");
        };
        Check(aclInit(nullptr), "aclInit");
        Check(aclrtSetDevice(device), "set device");
        require(std::string(aclrtGetSocName()).find("Ascend950") != std::string::npos, "Ascend950 required");
        aclrtStream stream = nullptr;
        Check(aclrtCreateStream(&stream), "stream");
        // 机内私有域映射所有本机参与卡；各server的首rank另建独立2-rank RDMA域。
        Transport(true, "127.0.0.1:" + std::to_string(port + 20U), argv[13]);
        void* barrier = nullptr;
        std::cout << "barrier_create_begin node=" << node << std::endl;
        TileXRCommPtr barrierMemory = nullptr, barrierRdma = nullptr;
        Check(deepepEp32CommInitRankMemoryDomain(3, int(localRanks), int(lane), &barrierMemory),
              "barrier local memory domain");
        TileXR::CommArgs* barrierPeers = nullptr;
        Check(deepepEp32GetCommArgsHost(barrierMemory, barrierPeers), "barrier local args");
        require(barrierPeers && barrierPeers->rank == int(lane) && barrierPeers->rankSize == int(localRanks) &&
                    barrierPeers->peerMemBytes >= ubx::kBarrierSignalOffset + 2U * ubx::kBarrierSignalBytes,
                "barrier local peer capacity");
        for (uint32_t p = 0U; p < localRanks; ++p)
            require(barrierPeers->peerMems[p] != nullptr, "missing barrier peer");
        Check(aclrtMemset(barrierPeers->peerMems[lane] + ubx::kBarrierSignalOffset, 2U * ubx::kBarrierSignalBytes, 0,
                          2U * ubx::kBarrierSignalBytes),
              "initial barrier local clear");
        GM_ADDR barrierLocalArgs = nullptr;
        Check(deepepEp32GetCommArgsDev(barrierMemory, barrierLocalArgs), "barrier local device args");
        void* barrierStatus = Allocate(32U);
        Check(aclrtMemset(barrierStatus, 32U, 0, 32U), "initial barrier status clear");
        ubx::TwoServerBarrierArgs barrierConfig{Addr(barrierLocalArgs), 0U, 0U, Addr(barrierStatus), node, localRanks};
        if (lane == 0U) {
            std::cout << "barrier_rdma_begin node=" << node << std::endl;
            Transport(false, std::string(argv[3]) + ":" + std::to_string(port + 30U), argv[13]);
            Check(deepepEp32CommInitRankWithDomain(4, 2, int(server), &barrierRdma),
                  "barrier representative RDMA domain");
            Check(deepepEp32RDMAConfigureQps(barrierRdma, 1), "barrier private QP");
            void* signals = Allocate(96U);
            Check(aclrtMemset(signals, 96U, 0, 96U), "initial barrier RDMA clear");
            TileXRRDMAMemHandle signalRegistration = 0;
            Check(deepepEp32RDMARegister(barrierRdma, signals, 96U, &signalRegistration),
                  "barrier signal registration");
            TileXRRDMADeviceView view{};
            Check(deepepEp32RDMAGetDeviceViews(barrierRdma, signalRegistration, 1 - int(server), &view, 1),
                  "barrier private view");
            require(view.localBytes >= 64U && view.remoteBytes >= 64U && view.queue.pendingCapacity <= 8192U &&
                        view.queue.sqDepth > rounds * 4U + 1U && view.queue.cqDepth > rounds + 1U,
                    "barrier queue capacity");
            void* signalView = Allocate(sizeof(view));
            Upload(signalView, &view, sizeof(view));
            barrierConfig.rdmaView = Addr(signalView);
            barrierConfig.signals = Addr(signals);
            std::cout << "barrier_rdma_pass node=" << node << std::endl;
        }
        void* barrierArguments = Allocate(sizeof(barrierConfig));
        Upload(barrierArguments, &barrierConfig, sizeof(barrierConfig));
        Check(ubxTwoServerBarrierProfileCreate(argv[6], Addr(barrierArguments), stream, &barrier),
              "two-server barrier create");
        const auto checkBarrierStatus = [&] {
            std::array<uint64_t, 4> status{};
            Download(status.data(), Addr(barrierStatus), 32U);
            require(status[0] == 0U && status[1] == rounds && status[2] == node && status[3] == 1U,
                    "barrier final status");
            return status;
        };
        const auto destroyBarrier = [&] {
            Check(ubxRoundBarrierDestroy(barrier), "barrier destroy");
            if (barrierRdma) {
                Check(deepepEp32RDMAShutdown(barrierRdma), "barrier RDMA shutdown");
                Check(deepepEp32CommDestroy(barrierRdma), "barrier RDMA destroy");
            }
            Check(deepepEp32CommDestroy(barrierMemory), "barrier local memory destroy");
        };
        std::cout << "barrier_create_pass node=" << node << std::endl;
        if (barrierOnly) {
            void* timing = Allocate(rounds * 32U);
            hostGate("initialized");
            for (uint32_t r = 0U; r < rounds; ++r)
                Check(ubxRoundBarrierProfileLaunch(barrier, Addr(timing) + r * 32U), "barrier launch");
            Check(aclrtSynchronizeStreamWithTimeout(stream, 30000), "barrier completion");
            const auto finalStatus = checkBarrierStatus();
            std::vector<uint64_t> stamps(rounds * 4U);
            Download(stamps.data(), Addr(timing), rounds * 32U);
            for (uint32_t r = 0U; r < rounds; ++r)
                require(stamps[r * 4U + 1U] >= stamps[r * 4U] && stamps[r * 4U + 2U] == r + 1U &&
                            stamps[r * 4U + 3U] == node,
                        "barrier timestamp");
            std::ofstream saved(output + "/barrier.json");
            saved << "{\"verified\":true,\"transport\":\"local_mte_remote_rdma\",\"rounds\":" << rounds
                  << ",\"node\":" << node << ",\"tick_hz\":" << tickHz << ",\"status\":[";
            for (uint32_t i = 0U; i < 4U; ++i) {
                if (i) saved << ',';
                saved << finalStatus[i];
            }
            saved << "],\"stamps\":[";
            for (uint32_t r = 0U; r < rounds; ++r) {
                if (r) saved << ',';
                saved << '[' << stamps[r * 4U] << ',' << stamps[r * 4U + 1U] << ',' << stamps[r * 4U + 2U] << ','
                      << stamps[r * 4U + 3U] << ']';
            }
            saved << "]}";
            saved.close();
            require(bool(saved), "save barrier evidence");
            hostGate("closed");
            destroyBarrier();
            Check(aclrtDestroyStream(stream), "stream destroy");
            std::cout << "BARRIER_PASS node=" << node << " rounds=" << rounds << std::endl;
            return 0;
        }
        TileXRCommPtr memoryComm = nullptr;
        std::array<TileXRCommPtr, ubx::kPayloadRankGroups> payloadComms{};
        std::array<TileXRRDMAMemHandle, ubx::kPayloadRankGroups> payloadRegistrations{};
        std::array<void*, ubx::kPayloadRankGroups> payloadMrs{};
        std::array<TileXRCommPtr, ubx::kRouteGroups> routeMemoryComms{};
        std::array<TileXR::CommArgs*, ubx::kRouteGroups> routePeers{};
        std::array<uint64_t, ubx::kRouteGroups> routeRegions{};
        std::array<TileXRCommPtr, ubx::kRouteGroups> routeComms{};
        std::array<TileXRRDMAMemHandle, ubx::kRouteGroups> routeRegistrations{};
        std::array<TileXRRDMADeviceView, ubx::kRouteGroups> routeViews{};
        const uint64_t recvBytes = ubx::LocalRecvBytes(bs), recvOffset = 4U * 1024U * 1024U;
        // 机内复制槽紧跟payload接收区；保留512 B对齐，与跨机路由MR分离。
        const uint64_t copyOffset = (recvOffset + recvBytes + 511U) & ~uint64_t(511U);
        const uint64_t copyBytes = queried.localRouteCopyBytes;
        const uint64_t localRouteOffset = copyOffset + copyBytes, localRouteBytes = ubx::LocalRouteBytes(bs);
        const uint64_t localEnd = localRouteOffset + rounds * localRouteBytes;
        const uint64_t localBytes = localEnd - recvOffset;
        const uint64_t routeRoundBytes = ubx::RouteRoundBytes(bs), routeInputBytes = ubx::RdmaRouteBytes(bs);
        const uint64_t routeBytes = routeRoundBytes * rounds, routeOffset = recvOffset;
        Transport(true, "127.0.0.1:" + std::to_string(port + 40U), argv[13]);
        Check(deepepEp32CommInitRankMemoryDomainWithSize(2, int((localBytes + 1048575U) / 1048576U), int(localRanks),
                                                         int(lane), &memoryComm),
              "local memory domain");
        TileXR::CommArgs* peers = nullptr;
        Check(deepepEp32GetCommArgsHost(memoryComm, peers), "memory args");
        require(
            peers && peers->rank == int(lane) && peers->rankSize == int(localRanks) && peers->peerMemBytes >= localEnd,
            "local peer capacity");
        for (uint32_t p = 0U; p < localRanks; ++p) require(peers->peerMems[p] != nullptr, "missing local peer");
        const uint64_t recv = Addr(peers->peerMems[lane]) + recvOffset;
        Check(aclrtMemset(reinterpret_cast<void*>(recv), recvBytes, 0, recvBytes), "initial recv clear");
        const uint64_t localIncoming = Addr(peers->peerMems[lane]) + copyOffset;
        Check(aclrtMemset(reinterpret_cast<void*>(localIncoming), copyBytes, 0, copyBytes),
              "initial local route copies");
        std::array<uint64_t, ubx::kRoutePeers> bases{}, localRouteTargets{};
        for (uint32_t p = 0U; p < localRanks; ++p) {
            const uint64_t peer = Addr(peers->peerMems[p]);
            bases[p] = peer + recvOffset;
            localRouteTargets[p] = peer + copyOffset + uint64_t(lane) * ubx::LocalRouteCopySlotBytes(bs);
            require(localRouteTargets[p] % ubx::kLocalRouteFragmentBytes == 0U, "local route slot alignment");
        }
        void* localRouteTargetsGm = Allocate(sizeof(localRouteTargets));
        Upload(localRouteTargetsGm, localRouteTargets.data(), sizeof(localRouteTargets));
        void* basesGm = Allocate(sizeof(bases));
        Upload(basesGm, bases.data(), sizeof(bases));
        const auto memory = dispatch_fixture::Memory(bs, rounds);
        auto image = fixture::initial(memory);
        for (uint32_t r = 0U; r < rounds; ++r)
            fixture::fill(image, dispatch_fixture::RoundMemory(memory, bs, r), rank, bs, r);
        std::memset(image.data() + memory.layout.remoteRelay, 0, ubx::kServers * bs * ubx::kRelaySlotBytes);
        const uint32_t payloadGroup = ubx::PayloadGroup(lane);
        std::array<TileXRRDMADeviceView, ubx::kActiveSenderCores> views{};
        for (uint32_t connection = 0; connection < ubx::kPayloadRankGroups; ++connection) {
            // 同号与相差8的配对分两轮建立。各PD持有单独GM分配。
            const uint32_t targetGroup = payloadGroup ^ connection;
            const uint32_t peer = ubx::PayloadPeerLane(lane, targetGroup);
            const uint32_t leftLane = server == 0U ? lane : peer;
            const uint32_t portOffset = connection == 0U ? 60U : 144U;
            auto& comm = payloadComms[connection];
            auto& registration = payloadRegistrations[connection];
            auto& allocation = payloadMrs[connection];
            allocation = Allocate(memory.bytes);
            Upload(allocation, image.data(), image.size());
            Transport(false, std::string(argv[3]) + ":" + std::to_string(port + portOffset + leftLane * 4U), argv[13]);
            Check(deepepEp32CommInitRankWithDomain(1, 2, int(server), &comm), "payload peer RDMA domain");
            Check(deepepEp32RDMAConfigureQps(comm, ubx::kPayloadGroupSenders), "sender group QPs");
            Check(deepepEp32RDMARegister(comm, allocation, memory.bytes, &registration), "payload MR registration");
            Check(deepepEp32RDMAGetDeviceViews(comm, registration, 1 - int(server),
                                               views.data() + targetGroup * ubx::kPayloadGroupSenders,
                                               ubx::kPayloadGroupSenders),
                  "payload RDMA views");
        }
        const auto mr = payloadMrs[0];
        const uint64_t inboundOffset = memory.layout.remoteRelay + uint64_t(1U - server) * bs * ubx::kRelaySlotBytes;
        const uint64_t lowerSource = Addr(payloadMrs[payloadGroup]) + inboundOffset;
        const uint64_t upperSource = Addr(payloadMrs[payloadGroup ^ 1U]) + inboundOffset;
        // producer 跨轮累加，每个 payload WQE 占两个 SQ 块，并给 stop WQE 留一块。
        const uint64_t maxBatchBlocks = uint64_t(rounds) * ubx::kMaxOwnedTasks * ubx::kPayloadSqBlocks + 1U;
        for (const auto& v : views) {
            require(v.queue.maxSendSge >= ubx::kPayloadSges, "RDMA SGE capability");
            require(v.queue.sqDepth > maxBatchBlocks && v.queue.cqDepth > rounds,
                    "RDMA queue capacity for continuous batch");
        }
        void* viewsGm = Allocate(sizeof(views));
        Upload(viewsGm, views.data(), sizeof(views));
        void* module = nullptr;
        Check(coreTotalOnly ? ubxDispatchCoreTotalCreate(argv[5], &module)
              : fullProfile ? ubxDispatchProfileCreate(argv[5], &module)
                            : ubxDispatchCreate(argv[5], &module),
              "complete dispatch module");
        void* auditModule = nullptr;
        Check(ubxDispatchFlagAuditCreate(argv[5], &auditModule), "flag audit module");
        // 共享区只保存已完成epoch；不再分配接收核计数/ready槽。
        void* planWorkspace = Allocate(queried.planBytes);
        Check(aclrtMemset(planWorkspace, queried.planBytes, 0, queried.planBytes), "initial receiver plan");
        // 每个来源组使用独立的IPC allocation，兼作该目标组的RDMA发送区。
        const int routeMiB = int((routeBytes + 1048575U) / 1048576U);
        for (uint32_t target = 0U; target < ubx::kRouteGroups; ++target) {
            Transport(true, "127.0.0.1:" + std::to_string(port + 128U + target * 4U), argv[13]);
            Check(deepepEp32CommInitRankMemoryDomainWithSize(6, routeMiB, int(localRanks), int(lane),
                                                             &routeMemoryComms[target]),
                  "route local memory domain");
            Check(deepepEp32GetCommArgsHost(routeMemoryComms[target], routePeers[target]), "route local args");
            const auto* route = routePeers[target];
            require(route && route->rank == int(lane) && route->rankSize == int(localRanks) &&
                        route->peerMemBytes >= routeOffset + routeBytes,
                    "route local peer capacity");
            for (uint32_t p = 0U; p < localRanks; ++p) require(route->peerMems[p] != nullptr, "missing route peer");
            routeRegions[target] = Addr(route->peerMems[lane]) + routeOffset;
            Check(aclrtMemset(reinterpret_cast<void*>(routeRegions[target]), routeBytes, 0, routeBytes),
                  "initial route region clear");
        }
        constexpr uint64_t routeMrAlignment = 4096U;
        const uint32_t group = lane / ubx::kRouteGroupSize, position = lane % ubx::kRouteGroupSize;
        const auto routePeer = [&](uint32_t stage) {
            return server == 0U ? (group + stage) % ubx::kRouteGroups
                                : (group + ubx::kRouteGroups - stage) % ubx::kRouteGroups;
        };
        // 每阶段保持组内位置不变，轮换对端group；双端按相同stage递增建立互逆匹配。
        // 端口从256开始，与业务、屏障及clock校准的bootstrap区间分开。
        for (uint32_t stage = 0U; stage < ubx::kRouteGroups; ++stage) {
            const uint32_t target = routePeer(stage), peerLane = target * ubx::kRouteGroupSize + position;
            const uint32_t leftLane = server == 0U ? lane : peerLane;
            const uint32_t routePort = port + 256U + 4U * (stage * 16U + leftLane);
            auto& comm = routeComms[target];
            auto& view = routeViews[target];
            const uint64_t routeMrBase = routeRegions[target] & ~(routeMrAlignment - 1U);
            const uint64_t routeMrBytes = routeRegions[target] - routeMrBase + routeBytes;
            Transport(false, std::string(argv[3]) + ":" + std::to_string(routePort), argv[13]);
            Check(deepepEp32CommInitRankWithDomain(5, 2, int(server), &comm), "route pair RDMA domain");
            Check(deepepEp32RDMAConfigureQps(comm, 1U), "independent route target QP");
            Check(deepepEp32RDMARegister(comm, reinterpret_cast<void*>(routeMrBase), routeMrBytes,
                                         &routeRegistrations[target]),
                  "route MR registration");
            Check(deepepEp32RDMAGetDeviceViews(comm, routeRegistrations[target], 1 - int(server), &view, 1),
                  "route target RDMA view");
            require(view.localAddress == routeMrBase && view.localBytes == routeMrBytes &&
                        view.remoteBytes >= routeBytes && view.remoteBytes - routeBytes < routeMrAlignment &&
                        view.queue.maxSendSge >= 1U && view.queue.pendingCapacity <= 8192U &&
                        view.queue.sqDepth > uint64_t(rounds) + 1U && view.queue.cqDepth > rounds,
                    "route QP capacity");
            for (const auto& senderView : views)
                require(view.queue.state != senderView.queue.state, "route QP aliases sender QP");
            for (uint32_t prior = 0U; prior < stage; ++prior)
                require(view.queue.state != routeViews[routePeer(prior)].queue.state, "aliased route QP state");
        }
        // 四项view按目标group索引；中转核0..3分别独占一项。
        void* routeViewGm = Allocate(sizeof(routeViews));
        Upload(routeViewGm, routeViews.data(), sizeof(routeViews));
        const auto caseRoutes = dispatch_fixture::ReadRoutes(argv[16], bs, localRanks);
        // 独立标量参考给出本卡入站包尾，以及每个发送 QP 的预期包数和 token 数。
        const auto packetsFor = [&](uint32_t source, uint32_t targetFirstRank) {
            const uint32_t* sourceRoutes = caseRoutes.data() + uint64_t(source) * bs * ubx::kTopK;
            std::array<ubx::SendTask, ubx::kMaxTasks> packets{};
            uint32_t count = 0U;
            const auto expert = [&](uint32_t index) { return sourceRoutes[index]; };
            require(sender_reference::GenerateTasks(bs, targetFirstRank, ubx::kPayloadGroupRanks, expert,
                                                    packets.data(), count) == 0U,
                    "reference payload route plan");
            return std::vector<ubx::SendTask>(packets.begin(), packets.begin() + count);
        };
        const uint32_t remoteRankBase = (1U - server) * ubx::kRanksPerServer;
        const uint32_t localGroupFirst = server * ubx::kRanksPerServer + payloadGroup * ubx::kPayloadGroupRanks;
        std::array<std::vector<uint32_t>, 2U> inboundFlags;
        std::vector<uint32_t> auditOffsets;
        std::array<uint64_t, ubx::kActiveSenderCores> expectedWrs{}, expectedTokens{};
        for (uint32_t group = 0U; group < ubx::kPayloadRankGroups; ++group) {
            const uint32_t source = remoteRankBase + ubx::PayloadPeerLane(lane, group);
            for (const auto& packet : packetsFor(source, localGroupFirst))
                inboundFlags[group].push_back(
                    packet.first_source_token * ubx::kRelaySlotBytes +
                    (packet.token_count == 2U ? ubx::kDoubleRelayFlagOffset : ubx::kRelayFlagOffset));
            auditOffsets.insert(auditOffsets.end(), inboundFlags[group].begin(), inboundFlags[group].end());
            const auto outbound = packetsFor(rank, remoteRankBase + group * ubx::kPayloadGroupRanks);
            for (uint32_t owner = 0U; owner < ubx::kPayloadGroupSenders; ++owner) {
                const auto range = ubx::OwnedTasks(uint32_t(outbound.size()), owner);
                const uint32_t core = group * ubx::kPayloadGroupSenders + owner;
                expectedWrs[core] = uint64_t(rounds) * range.count;
                for (uint32_t i = 0U; i < range.count; ++i)
                    expectedTokens[core] += uint64_t(rounds) * outbound[range.first + i].token_count;
            }
        }
        void* auditOffsetsGm = nullptr;
        if (!auditOffsets.empty()) {
            const size_t bytes = auditOffsets.size() * sizeof(uint32_t);
            auditOffsetsGm = Allocate(bytes);
            Upload(auditOffsetsGm, auditOffsets.data(), bytes);
        }
        const auto* sourceRoutes = caseRoutes.data() + uint64_t(rank) * bs * ubx::kTopK;
        std::vector<uint16_t> sendRoutes(sourceRoutes, sourceRoutes + bs * ubx::kTopK);
        std::vector<Round> batch(rounds);
        std::ofstream routeFile(output + "/expert_ids.bin", std::ios::binary);
        for (uint32_t r = 0U; r < rounds; ++r) {
            auto& item = batch[r];
            const auto& routes = caseRoutes;
            routeFile.write(reinterpret_cast<const char*>(routes.data()), routes.size() * 4U);
            item.expected = dispatch_fixture::Expected(rank, bs, r, routes, localRanks);
            // 设备输入严格只有本rank的BS×8；全局routes仅留在CPU用于独立参考与证据导出。
            const uint64_t roundOffset = r * routeRoundBytes;
            const uint64_t localRoundOffset = localRouteOffset + uint64_t(r) * localRouteBytes;
            const uint64_t routeRound = Addr(peers->peerMems[lane]) + localRoundOffset;
            Upload(reinterpret_cast<void*>(routeRound), sourceRoutes, localRouteBytes);
            for (uint64_t region : routeRegions)
                Upload(reinterpret_cast<void*>(region + roundOffset), sendRoutes.data(), routeInputBytes);
            std::array<uint64_t, 16> localRouteBases{}, remoteRouteBases{};
            std::array<uint64_t, ubx::kRouteGroups> routeRemoteOffsets{};
            for (uint32_t p = 0U; p < localRanks; ++p) {
                localRouteBases[p] = Addr(peers->peerMems[p]) + localRoundOffset;
                // 来源p放在本组内位置p%4的卡上，入站区由p/4选择。
                const uint32_t owner = group * ubx::kRouteGroupSize + p % ubx::kRouteGroupSize;
                remoteRouteBases[p] = Addr(routePeers[p / ubx::kRouteGroupSize]->peerMems[owner]) + routeOffset +
                                      roundOffset + ubx::RouteIncomingOffset(bs);
            }
            // 配对MR在对端按本源group选择，偏移只含对端对齐前缀和本轮入站位置。
            for (uint32_t target = 0U; target < ubx::kRouteGroups; ++target)
                routeRemoteOffsets[target] =
                    routeViews[target].remoteBytes - routeBytes + roundOffset + ubx::RouteIncomingOffset(bs);
            item.localRouteBases = Allocate(sizeof(localRouteBases));
            Upload(item.localRouteBases, localRouteBases.data(), sizeof(localRouteBases));
            item.remoteRouteBases = Allocate(sizeof(remoteRouteBases));
            Upload(item.remoteRouteBases, remoteRouteBases.data(), sizeof(remoteRouteBases));
            item.routeRemoteOffsets = Allocate(sizeof(routeRemoteOffsets));
            Upload(item.routeRemoteOffsets, routeRemoteOffsets.data(), sizeof(routeRemoteOffsets));
            // 测试按已知用例的最大单段数量分配同容量32段，不向算子提供各核计数或偏移。
            item.capacityRows = uint32_t(item.expected.output.size() / ubx::kReceiverRowBytes);
            const uint64_t outputBytes = uint64_t(item.capacityRows) * ubx::kReceiverRowBytes;
            item.output = Allocate(outputBytes + 64U);
            item.metadata = Allocate(queried.outputSegmentsBytes);
            // 独立输出和打点区逐轮保留，不需轮间Host同步、参数更新或输出快照。
            std::vector<uint8_t> guard(outputBytes + 64U, 0xa5U);
            Upload(item.output, guard.data(), guard.size());
            if (profile) {
                // 首尾模式每核仅32 B记录，不分配细节事件GM。
                const size_t profileBytes = ubx::kDispatchCores * (coreTotalOnly ? sizeof(ubx::CoreTotalRecord)
                                                                                 : sizeof(ubx::SenderProfileRecord));
                item.profiles = Allocate(profileBytes);
                Check(aclrtMemset(item.profiles, profileBytes, 0, profileBytes), "initial diagnostic profiles");
                if (fullProfile) item.events = Allocate(ubx::kDispatchEventStorageBytes);
            }
            item.barrierTiming = Allocate(32U);
            ubx::DispatchProfileArgs args{};
            auto& a = args.dispatch;
            a.sender.remote.expertIds = routeRound;
            a.sender.remote.qpViews = Addr(viewsGm);
            a.sender.remote.config.rank = rank;
            a.sender.remote.config.bs = bs;
            a.sender.remote.config.layout = dispatch_fixture::RoundMemory(memory, bs, r).layout;
            const auto& layout = a.sender.remote.config.layout;
            a.sender.local = {routeRound,
                              Addr(mr) + layout.hidden,
                              Addr(mr) + layout.scales,
                              Addr(mr) + layout.weights,
                              Addr(basesGm),
                              rank,
                              bs};
            a.relay.relayBuffer = lowerSource;
            a.relay.upperSourceBuffer = upperSource;
            a.relay.recvBases = Addr(basesGm);
            a.relay.rank = rank;
            a.relay.bs = bs;
            a.receiver = {recv, Addr(item.output),  Addr(item.metadata), 0U, item.capacityRows, rank,
                          bs,   Addr(planWorkspace)};
            a.localRoutes = {Addr(localRouteTargetsGm), localIncoming};
            a.routes = {
                Addr(item.localRouteBases),   Addr(item.remoteRouteBases), routeBytes, Addr(routeViewGm), roundOffset,
                Addr(item.routeRemoteOffsets)};
            args.profiles = Addr(item.profiles);
            args.events = Addr(item.events);
            args.relayWatchDetail = fullProfile && r + 1U == rounds;
            const size_t argumentBytes = profile ? sizeof(args) : sizeof(args.dispatch);
            item.args = Allocate(argumentBytes);
            Upload(item.args, &args, argumentBytes);
            Check(aclrtCreateEvent(&item.start), "dispatch start event");
            Check(aclrtCreateEvent(&item.stop), "dispatch stop event");
            item.auditErrors = Allocate(ubx::kDispatchCores * 32U);
            item.auditArgs = Allocate(sizeof(ubx::DispatchFlagAuditArgs));
            const ubx::DispatchFlagAuditArgs audit{recv,
                                                   lowerSource,
                                                   Addr(item.auditErrors),
                                                   bs,
                                                   r + 1U,
                                                   upperSource,
                                                   Addr(auditOffsetsGm),
                                                   uint32_t(inboundFlags[0].size()),
                                                   uint32_t(inboundFlags[1].size())};
            Upload(item.auditArgs, &audit, sizeof(audit));
        }
        std::unique_ptr<clock_test::Wait> clockWait;
        if (clockAligned) clockWait.reset(new clock_test::Wait(argv[20]));
        routeFile.close();
        require(bool(routeFile), "save route fixture");
        hostGate("initialized");
        std::vector<uint64_t> clockTargets(rounds), clockDeadlines(rounds);
        // Host跟踪已提交轮次，超时后仅读取这些轮次的独占记录及共享Flag。
        uint32_t submittedRounds = 0U;
        int warmupStatus = 0;
        std::cout << "dispatch_batch_begin node=" << node << " rounds=" << rounds << std::endl;
        for (uint32_t r = 0U; r < rounds; ++r) {
            if (clockAligned) {
                // 每轮预热完成后32个Host先汇合，再由rank0指定新的共同目标；首轮慢启动不挤占正式轮。
                if (r <= warmup) {
                    if (r) {
                        // 预热失败也进入下方只读快照；不再等待下一轮或再次同步故障stream。
                        warmupStatus = aclrtSynchronizeStreamWithTimeout(stream, 120000);
                        if (warmupStatus) break;
                        hostGate("clock_warmup_completed");
                    }
                    const uint64_t cycle = node == 0 ? clockWait->Read(stream) : 0;
                    clockTargets[r] = control.clockTarget(run, node, sequence++, cycle, tickHz);
                    require(clockTargets[r] <= UINT64_MAX - rounds * (tickHz / 1000), "clock schedule overflow");
                } else {
                    // 正式轮仍一次提交，保持同一参考时钟下1ms间隔，不将Host汇合插入正式计时。
                    clockTargets[r] = clockTargets[warmup] + (r - warmup) * (tickHz / 1000);
                }
                clockDeadlines[r] = clock_test::Deadline(localClock, bridgeClock, clockTargets[r]);
                clockWait->Sleep(clockDeadlines[r], stream);
            }
            Check(aclrtRecordEvent(batch[r].start, stream), "record dispatch start");
            Check(ubxDispatchLaunch(module, Addr(batch[r].args), stream), "complete dispatch launch");
            Check(aclrtRecordEvent(batch[r].stop, stream), "record dispatch stop");
            // 审计只禁止未来epoch，允许旧副本尚未到齐；屏障放在审计之后，防止下一轮覆盖。
            Check(ubxDispatchLaunch(auditModule, Addr(batch[r].auditArgs), stream), "flag audit launch");
            Check(ubxRoundBarrierProfileLaunch(barrier, Addr(batch[r].barrierTiming)), "round barrier launch");
            submittedRounds = r + 1U;
        }
        if (clockAligned) {
            // 只保存已经提交的目标；失败时保留部分模型，成功时仍为完整40轮。
            std::ofstream models(output + "/clock-models.json");
            models << "{\"schema\":\"ubx-clock-alignment-v2\",\"tilexr_revision\":\"" << clock_test::kTileXRRevision
                   << "\",\"rank\":" << rank << ",\"first_target\":" << clockTargets.front()
                   << ",\"period_cycles\":" << tickHz / 1000 << ",\"targets\":[";
            for (uint32_t r = 0; r < submittedRounds; ++r) {
                if (r) models << ',';
                models << clockTargets[r];
            }
            models << "],\"local\":";
            clock_test::WriteJson(models, localClock);
            models << ",\"bridge\":";
            clock_test::WriteJson(models, bridgeClock);
            models << "}\n";
            models.close();
            require(bool(models), "save clock models");
        }
        const int batchStatus = warmupStatus ? warmupStatus : aclrtSynchronizeStreamWithTimeout(stream, 120000);
        if (batchStatus) {
            // 仅在原测试超时后读取共享Flag，区分实际未送达和消费者流水停滞；不改变kernel时序。
            std::ofstream flags(output + "/failure-flags.json");
            flags << "{\"submitted_rounds\":" << submittedRounds << ",\"warmup_error\":" << warmupStatus
                  << ",\"buffers\":[";
            bool firstBuffer = true;
            const auto snapshotFlags = [&](const char* name, uint64_t address, uint32_t slots, uint32_t stride,
                                           uint32_t flagOffset, const std::vector<uint32_t>* packetFlags = nullptr) {
                std::vector<uint8_t> image(size_t(slots) * stride);
                const int copied = aclrtMemcpy(image.data(), image.size(), reinterpret_cast<void*>(address),
                                               image.size(), ACL_MEMCPY_DEVICE_TO_HOST);
                if (!firstBuffer) flags << ',';
                firstBuffer = false;
                flags << "{\"name\":\"" << name << "\",\"copy_error\":" << copied;
                if (!copied) {
                    std::map<uint32_t, uint32_t> histogram;
                    uint32_t mixed = 0U;
                    const size_t flagCount = packetFlags ? packetFlags->size() : slots;
                    for (size_t slot = 0U; slot < flagCount; ++slot) {
                        const size_t offset = packetFlags ? (*packetFlags)[slot] : slot * stride + flagOffset;
                        uint32_t words[8];
                        std::memcpy(words, image.data() + offset, sizeof(words));
                        ++histogram[words[0]];
                        if (!std::all_of(words, words + 8, [&](uint32_t v) { return v == words[0]; })) ++mixed;
                    }
                    flags << ",\"mixed_flags\":" << mixed << ",\"epochs\":[";
                    bool first = true;
                    for (const auto& entry : histogram) {
                        if (!first) flags << ',';
                        first = false;
                        flags << "[" << entry.first << ',' << entry.second << ']';
                    }
                    flags << ']';
                }
                flags << '}';
            };
            snapshotFlags("relay_lower_source", lowerSource, bs, ubx::kRelaySlotBytes, 0U, &inboundFlags[0]);
            snapshotFlags("relay_upper_source", upperSource, bs, ubx::kRelaySlotBytes, 0U, &inboundFlags[1]);
            snapshotFlags("recv_fragments", recv, uint32_t(recvBytes / ubx::kFragmentBytes), ubx::kFragmentBytes, 480U);
            // 读取最后提交轮的入站路由，避免后续预热超时却只看到首轮历史Flag。
            const uint64_t failedRoundOffset = uint64_t(submittedRounds - 1U) * routeRoundBytes;
            for (uint32_t sourceGroup = 0U; sourceGroup < ubx::kRouteGroups; ++sourceGroup) {
                const std::string name = "route_arrival_group_" + std::to_string(sourceGroup);
                snapshotFlags(name.c_str(),
                              routeRegions[sourceGroup] + failedRoundOffset + ubx::RouteIncomingOffset(bs), 1U,
                              ubx::RouteSlotBytes(bs), ubx::RouteFlagOffset(bs));
            }
            std::array<uint32_t, 8> epoch{};
            const int copied =
                aclrtMemcpy(epoch.data(), sizeof(epoch),
                            reinterpret_cast<void*>(Addr(planWorkspace) + ubx::ReceiverPlanBytes(bs) - 32U),
                            sizeof(epoch), ACL_MEMCPY_DEVICE_TO_HOST);
            flags << "],\"epoch_copy_error\":" << copied << ",\"completed_epoch\":[";
            if (!copied)
                for (uint32_t i = 0U; i < epoch.size(); ++i) {
                    if (i) flags << ',';
                    flags << epoch[i];
                }
            flags << "],\"sender_qps\":[";
            // 路由QP独立于16条业务QP；同样保留producer/CQE状态，但不触发新的提交或等待。
            for (uint32_t q = 0U; q < views.size() + ubx::kRouteGroups; ++q) {
                const auto& view = q < views.size() ? views[q] : routeViews[q - views.size()];
                TileXRRDMADeviceState state{};
                const int stateCopy = CopyQueueState(state, view.queue.state);
                std::array<uint32_t, 8> source{};
                const uint64_t sourceAddress =
                    q < views.size() ? view.localAddress + memory.layout.epochFlags + q * 32U
                                     : routeRegions[q - views.size()] + failedRoundOffset + ubx::RouteFlagOffset(bs);
                const int sourceCopy =
                    aclrtMemcpy(source.data(), sizeof(source), reinterpret_cast<void*>(sourceAddress), sizeof(source),
                                ACL_MEMCPY_DEVICE_TO_HOST);
                if (q) flags << ',';
                flags << "{\"queue\":\"" << (q < views.size() ? "sender" : "route")
                      << "\",\"aiv\":" << (q < views.size() ? q : ubx::kDispatchRelayBegin + q - views.size())
                      << ",\"state_copy_error\":" << stateCopy << ",\"error\":" << state.error
                      << ",\"syndrome\":" << state.syndrome << ",\"producer\":" << state.producer
                      << ",\"completed\":" << state.completed << ",\"cq_consumer\":" << state.cqConsumer
                      << ",\"pending_wrs\":" << state.reserved[3] << ",\"template_copy_error\":" << sourceCopy
                      << ",\"template_epoch\":[";
                if (!sourceCopy)
                    for (uint32_t i = 0U; i < source.size(); ++i) {
                        if (i) flags << ',';
                        flags << source[i];
                    }
                flags << ']';
#ifdef UBX_DEEPEP_RDMA
                if (!stateCopy) WriteQueueWire(flags, view, state);
#endif
                flags << '}';
            }
            flags << "]}";
            // 失败后只读现有记录；首尾模式只能识别已完成核，不增加业务内部打点。
            std::ofstream failure(output + "/failure-progress.json");
            for (uint32_t r = 0U; profile && r < submittedRounds; ++r) {
                std::array<ubx::SenderProfileRecord, 56> profiles{};
                int copied = 0;
                if (coreTotalOnly) {
                    std::array<ubx::CoreTotalRecord, 56> totals{};
                    copied = aclrtMemcpy(totals.data(), sizeof(totals), batch[r].profiles, sizeof(totals),
                                         ACL_MEMCPY_DEVICE_TO_HOST);
                    for (uint32_t c = 0U; c < totals.size(); ++c) {
                        profiles[c].start = totals[c].start;
                        profiles[c].end = totals[c].end;
                        profiles[c].status = totals[c].status;
                    }
                } else
                    copied = aclrtMemcpy(profiles.data(), sizeof(profiles), batch[r].profiles, sizeof(profiles),
                                         ACL_MEMCPY_DEVICE_TO_HOST);
                if (copied) {
                    failure << "{\"copy_error\":" << copied << '}';
                    break;
                }
                if (std::all_of(profiles.begin(), profiles.end(),
                                [](const ubx::SenderProfileRecord& p) { return p.end != 0U; }))
                    continue;
                failure << "{\"round\":" << r << ",\"batch_error\":" << batchStatus << ",\"cores\":[";
                for (uint32_t c = 0U; c < ubx::kDispatchCores; ++c) {
                    if (c) failure << ',';
                    failure << "{\"core\":" << c << ",\"finished\":" << (profiles[c].end ? "true" : "false")
                            << ",\"last_issued\":" << profiles[c].start << ",\"end\":" << profiles[c].end
                            << ",\"status\":" << profiles[c].status << '}';
                }
                failure << "]}";
                break;
            }
        }
        Check(batchStatus, warmupStatus ? "complete clock warmup" : "complete batch completion");
        checkBarrierStatus();
        hostGate("completed");
        // 本机路由槽跨轮复用。收尾时核验最后一轮的每个来源和全部分片。
        std::vector<uint32_t> routeCopy(ubx::LocalRouteCopySlotBytes(bs) / 4U);
        for (uint32_t source = 0U; source < localRanks; ++source) {
            if (source == lane) continue;
            Download(routeCopy.data(), localIncoming + uint64_t(source) * ubx::LocalRouteCopySlotBytes(bs),
                     ubx::LocalRouteCopySlotBytes(bs));
            const uint32_t sourceRank = server * ubx::kRanksPerServer + source;
            require(dispatch_fixture::SameLocalRouteCopy(
                        routeCopy.data(), caseRoutes.data() + uint64_t(sourceRank) * bs * 8U, bs, rounds),
                    "local route copy mismatch");
        }
        std::ofstream json(output + "/rounds.jsonl"), raw;
        if (fullProfile) raw.open(output + "/events.bin", std::ios::binary);
        uint64_t eventOffset = 0U;
        for (uint32_t r = 0U; r < rounds; ++r) {
            const auto& item = batch[r];
            const uint64_t outputBytes = uint64_t(item.capacityRows) * ubx::kReceiverRowBytes;
            std::vector<uint8_t> actual(outputBytes + 64U);
            // 每卡只接收位置相同的四个来源，slot等于source group；四卡合计覆盖16源。
            for (uint32_t slot = 0U; slot < ubx::kRouteGroups; ++slot) {
                const uint32_t source = slot * ubx::kRouteGroupSize + position;
                const uint64_t incoming = routeRegions[slot] + r * routeRoundBytes + ubx::RouteIncomingOffset(bs);
                std::vector<uint16_t> received(bs * ubx::kTopK);
                Download(received.data(), incoming, routeInputBytes);
                const uint32_t oppositeRank = (1U - server) * 16U + source;
                require(
                    std::equal(
                        received.begin(), received.end(), caseRoutes.begin() + uint64_t(oppositeRank) * bs * ubx::kTopK,
                        [](uint16_t actual, uint32_t expected) { return actual == static_cast<uint16_t>(expected); }),
                    "received route mismatch");
                std::array<uint32_t, 8> routeFlag{};
                Download(routeFlag.data(), incoming + ubx::RouteFlagOffset(bs), 32U);
                require(std::all_of(routeFlag.begin(), routeFlag.end(), [&](uint32_t v) { return v == r + 1U; }),
                        "received route epoch");
            }
            std::array<uint64_t, ubx::kDispatchCores * 4U> audit{};
            Download(audit.data(), Addr(item.auditErrors), sizeof(audit));
            for (uint32_t c = 0U; c < ubx::kDispatchCores; ++c) require(audit[c * 4U] == 0U, "round Flag audit failed");
            Download(actual.data(), Addr(item.output), actual.size());
            std::array<ubx::DispatchOutputSegment, ubx::kDispatchOutputSegments> segments{};
            Download(segments.data(), Addr(item.metadata), sizeof(segments));
            require(dispatch_fixture::SameDenseOutput(actual.data(), segments, Addr(item.output), item.capacityRows,
                                                      rank, item.expected),
                    "dense output mismatch round " + std::to_string(r));
            require(std::all_of(actual.end() - 64, actual.end(), [](uint8_t v) { return v == 0xa5U; }), "output guard");
            // Host在全部输出完成后读取全局密排描述符。
            uint32_t outputRows = 0U;
            for (const auto& segment : segments)
                outputRows += uint32_t((segment.end - segment.begin) / ubx::kReceiverRowBytes);
            std::array<ubx::SenderProfileRecord, 56> profiles{};
            if (coreTotalOnly) {
                // Host展开为统一首尾视图，只传输kernel实际写入的32 B记录。
                std::array<ubx::CoreTotalRecord, 56> totals{};
                Download(totals.data(), Addr(item.profiles), sizeof(totals));
                for (uint32_t c = 0U; c < totals.size(); ++c) {
                    profiles[c].start = totals[c].start;
                    profiles[c].end = totals[c].end;
                    profiles[c].status = totals[c].status;
                    profiles[c].active = totals[c].active;
                }
            } else if (fullProfile)
                Download(profiles.data(), Addr(item.profiles), sizeof(profiles));
            std::array<uint64_t, 4> timing{};
            Download(timing.data(), Addr(item.barrierTiming), 32U);
            float kernelMs = 0.0F;
            Check(aclrtEventElapsedTime(&kernelMs, item.start, item.stop), "dispatch elapsed");
            require(timing[0] <= timing[1] && timing[2] == r + 1U && timing[3] == node, "round barrier stamps");
            json << "{\"clock_aligned\":" << (clockAligned ? "true" : "false");
            if (clockAligned) {
                const auto entryRange =
                    std::minmax_element(profiles.begin(), profiles.end(),
                                        [](const ubx::SenderProfileRecord& a, const ubx::SenderProfileRecord& b) {
                                            return a.start < b.start;
                                        });
                require(std::all_of(profiles.begin(), profiles.end(),
                                    [&](const ubx::SenderProfileRecord& p) {
                                        // Cold kernel loading may delay warmup entry. Only
                                        // measured rounds must meet the 250us launch window.
                                        return p.start >= clockDeadlines[r] &&
                                               (r < warmup || p.start - clockDeadlines[r] < tickHz / 4000);
                                    }),
                        "Dispatch missed shared target by 250us or started before deadline: round=" +
                            std::to_string(r) + " min_lag_cycles=" +
                            std::to_string(int64_t(entryRange.first->start) - int64_t(clockDeadlines[r])) +
                            " max_lag_cycles=" +
                            std::to_string(int64_t(entryRange.second->start) - int64_t(clockDeadlines[r])));
                json << ",\"clock_target\":" << clockTargets[r] << ",\"clock_local_deadline\":" << clockDeadlines[r];
            }
            json << ",\"node\":" << node << ",\"rank\":" << rank << ",\"bs\":" << bs << ",\"seed\":" << seed
                 << ",\"random\":" << (random ? "true" : "false")
                 << ",\"payload_wire_layout\":\"field_grouped_v1\",\"ep_size\":" << ubx::kRanks
                 << ",\"active_ranks\":" << activeRanks.size() << ",\"sender_qps\":" << views.size()
                 << ",\"role_partition\":[16,8,16,16],\"pipeline_timing\":\"consumer_wait_v6\",\"relay_slot_bytes\":"
                 << ubx::kRelaySlotBytes << ",\"round\":" << r << ",\"warmup\":" << (r < warmup ? "true" : "false")
                 << ",\"tick_hz\":" << tickHz << ",\"dispatch_kernel_us\":" << kernelMs * 1000.0F
                 << ",\"receiver_schedule\":\"dense_global_prefix_v1\",\"receiver_ub_reuse\":\"group4_completion_v1\","
                    "\"receiver_output_dma\":\"planned_group4_v1\",\"output_layout\":\"receiver_global_expert_order_"
                    "v1\",\"output_row_bytes\":"
                 << ubx::kReceiverRowBytes << ",\"route_qps\":" << ubx::kRouteGroups
                 << ",\"route_sync_verified\":true,\"route_input_bytes\":" << routeInputBytes
                 << ",\"verified\":true,\"flags_epoch_verified\":true,\"epoch\":" << r + 1U
                 << ",\"rows\":" << outputRows << ",\"profile_mode\":\"" << profileName
                 << "\",\"stage_details_enabled\":" << (fullProfile ? "true" : "false")
                 << ",\"kernel_profile_enabled\":" << (profile ? "true" : "false") << ",\"kernel_symbol\":\""
                 << kernelSymbol << '"'
                 << ",\"relay_watch_detail_enabled\":" << (fullProfile && r + 1U == rounds ? "true" : "false")
                 << ",\"route_distribution\":\"replicate4\",\"payload_distribution\":\"rank_group_8\",\"route_sync_"
                    "detail_enabled\":"
                 << (fullProfile && r + 1U == rounds ? "true" : "false") << ",\"barrier\":[" << timing[0] << ','
                 << timing[1] << "],\"cores\":[";
            for (uint32_t c = 0U; profile && c < ubx::kDispatchCores; ++c) {
                const auto& p = profiles[c];
                if (coreTotalOnly) {
                    require(p.status == 0U && p.active == 1U && p.start < p.end, "core total status/lifetime");
                    if (c) json << ',';
                    json << "{\"core\":" << c << ",\"profile\":{\"start\":" << p.start << ",\"end\":" << p.end
                         << ",\"status\":" << p.status << ",\"active\":" << p.active << "}}";
                    continue;
                }
                // 保留零丢事件验收，失败时给出实际容量和计数，避免只剩一条泛化断言。
                require(p.status == 0U && p.active == 1U && p.eventDropped == 0U && p.start <= p.end &&
                            p.eventCount <= ubx::DispatchEventCapacity(c),
                        "profile status/overflow round=" + std::to_string(r) + " core=" + std::to_string(c) +
                            " count=" + std::to_string(p.eventCount) + " dropped=" + std::to_string(p.eventDropped) +
                            " capacity=" + std::to_string(ubx::DispatchEventCapacity(c)) +
                            " status=" + std::to_string(p.status));
                std::vector<uint64_t> events(p.eventCount * 2U);
                Download(events.data(), Addr(item.events) + ubx::DispatchEventOffset(c), events.size() * 8U);
                uint64_t previous = p.start;
                // 批次ready复用同一观察时间，1140可晚写入；其他下发/完成边界仍按记录顺序递增。
                for (uint32_t e = 0U; e < p.eventCount; ++e) {
                    const uint64_t timestamp = events[e * 2U + 1U];
                    const uint32_t event = events[e * 2U] & 0xffffU;
                    require(timestamp >= p.start && timestamp <= p.end, "event outside core lifetime");
                    if (event != 1140U) {
                        require(timestamp >= previous, "nonmonotonic events");
                        previous = timestamp;
                    }
                }
                if (c) json << ',';
                json << "{\"core\":" << c << ",\"event_offset\":" << eventOffset << ",\"profile\":";
                WriteRecord(json, p);
                json << '}';
                raw.write(reinterpret_cast<const char*>(events.data()), events.size() * 8U);
                eventOffset += events.size() * 8U;
            }
            json << "]}\n";
            Check(aclrtDestroyEvent(item.start), "destroy start event");
            Check(aclrtDestroyEvent(item.stop), "destroy stop event");
        }
        // 最终Flags允许保留历史epoch；逐轮接收验证已证明目标数据完整，此处检查无未来代及计数推进。
        std::vector<uint8_t> recvImage(recvBytes);
        Download(recvImage.data(), recv, recvBytes);
        for (uint64_t f = 0U; f < recvBytes / 512U; ++f)
            for (uint32_t b = 0U; b < 8U; ++b) {
                uint32_t value;
                std::memcpy(&value, recvImage.data() + f * 512U + 480U + b * 4U, 4U);
                require(value <= rounds, "final recv Flag");
            }
        std::vector<uint8_t> relay(bs * ubx::kRelaySlotBytes);
        const uint64_t relayBases[] = {lowerSource, upperSource};
        for (uint32_t group = 0U; group < ubx::kPayloadRankGroups; ++group) {
            Download(relay.data(), relayBases[group], relay.size());
            for (uint32_t offset : inboundFlags[group])
                for (uint32_t word = 0U; word < 8U; ++word) {
                    uint32_t value;
                    std::memcpy(&value, relay.data() + offset + word * 4U, 4U);
                    require(value == rounds, "final relay packet Flag");
                }
        }
        if (auditOffsetsGm) Check(aclrtFree(auditOffsetsGm), "relay audit offsets free");
        std::array<uint32_t, 8> epoch{};
        Download(epoch.data(), Addr(planWorkspace) + ubx::ReceiverPlanBytes(bs) - 32U, 32U);
        require(std::all_of(epoch.begin(), epoch.end(), [&](uint32_t v) { return v == rounds; }), "completed epoch");
        // 每条QP都有唯一发送核；完整批次后直接核验GM软件队列，证明16条QP均已发送并排空。
        std::ofstream queues(output + "/rdma-queues.json");
        queues << '[';
        for (uint32_t q = 0U; q < views.size(); ++q) {
            for (uint32_t prior = 0U; prior < q; ++prior)
                require(views[q].queue.state != views[prior].queue.state, "aliased sender QP state");
            TileXRRDMADeviceState state{};
            Check(CopyQueueState(state, views[q].queue.state), "read sender queue state");
            require(state.error == 0U && state.syndrome == 0U && state.producer == state.completed &&
                        state.cqConsumer == state.reserved[2] && state.cqConsumer <= rounds &&
                        state.reserved[3] == 0U && bool(state.producer) == bool(state.cqConsumer),
                    "sender QP completion");
            const uint64_t wrCount = state.reserved[1];
            require(wrCount == expectedWrs[q] && state.producer == wrCount * ubx::kPayloadSqBlocks &&
                        state.cqConsumer == (wrCount ? rounds : 0U),
                    "sender QP packet and SQ counts");
            if (q) queues << ',';
            queues << "{\"sender_core\":" << q
                   << ",\"target_lane\":" << ubx::PayloadPeerLane(lane, q / ubx::kPayloadGroupSenders)
                   << ",\"producer\":" << state.producer << ",\"completed\":" << state.completed
                   << ",\"payload_tokens\":" << expectedTokens[q] << ",\"payload_wqes\":" << wrCount
                   << ",\"payload_bytes\":" << expectedTokens[q] * ubx::kPayloadBytes + wrCount * ubx::kFlagBytes
                   << ",\"cq_consumer\":" << state.cqConsumer << ",\"error\":" << state.error << '}';
        }
        queues << ']';
        queues.close();
        require(bool(queues), "save queue evidence");
        std::ofstream routeQueue(output + "/route-rdma-queue.json");
        routeQueue << '[';
        for (uint32_t target = 0U; target < ubx::kRouteGroups; ++target) {
            TileXRRDMADeviceState state{};
            Check(CopyQueueState(state, routeViews[target].queue.state), "read route queue state");
            // 每轮提交一个64 B SQ块，回收一条CQE并写回状态。
            require(state.error == 0U && state.syndrome == 0U && state.producer == rounds &&
                        state.producer == state.completed && state.cqConsumer == rounds &&
                        state.reserved[1] == rounds && state.reserved[2] == rounds && state.reserved[3] == 0U,
                    "route QP completion");
            if (target) routeQueue << ',';
            routeQueue << "{\"relay_core\":" << target << ",\"target_group\":" << target
                       << ",\"target_lane\":" << (target * ubx::kRouteGroupSize + position)
                       << ",\"producer\":" << state.producer << ",\"completed\":" << state.completed
                       << ",\"cq_consumer\":" << state.cqConsumer << ",\"error\":" << state.error << '}';
        }
        routeQueue << ']';
        routeQueue.close();
        require(bool(routeQueue), "save route queue evidence");
        json.close();
        require(bool(json), "save round records");
        if (fullProfile) {
            raw.close();
            require(bool(raw), "save trace data");
        }
        hostGate("closed");
        if (clockWait) clockWait->Close();
        destroyBarrier();
        Check(ubxDispatchDestroy(module), "dispatch destroy");
        Check(ubxDispatchDestroy(auditModule), "audit destroy");
        // stream已完成且路由CQE已核验，先注销路由MR/释放QP，再解除IPC peer映射。
        // 注销和销毁也按建连stage配对顺序执行，不能按各端不同的目标卡顺序进入collective。
        for (uint32_t stage = 0U; stage < ubx::kRouteGroups; ++stage) {
            const uint32_t target = routePeer(stage);
            auto comm = routeComms[target];
            Check(deepepEp32RDMAUnregister(comm, routeRegistrations[target]), "route MR unregister");
            Check(deepepEp32RDMAShutdown(comm), "route RDMA shutdown");
            Check(deepepEp32CommDestroy(comm), "route RDMA destroy");
        }
        for (auto comm : routeMemoryComms) Check(deepepEp32CommDestroy(comm), "route memory destroy");
        Check(aclrtFree(routeViewGm), "route view free");
        Check(aclrtFree(localRouteTargetsGm), "local route targets free");
        for (const auto& item : batch) {
            Check(aclrtFree(item.localRouteBases), "local route bases free");
            Check(aclrtFree(item.remoteRouteBases), "remote route bases free");
            Check(aclrtFree(item.routeRemoteOffsets), "route remote offsets free");
        }
        Check(aclrtDestroyStream(stream), "stream destroy");
        for (uint32_t connection = 0; connection < ubx::kPayloadRankGroups; ++connection) {
            const auto comm = payloadComms[connection];
            Check(deepepEp32RDMAUnregister(comm, payloadRegistrations[connection]), "payload MR unregister");
            Check(deepepEp32RDMAShutdown(comm), "payload RDMA shutdown");
            Check(deepepEp32CommDestroy(comm), "payload RDMA destroy");
            Check(aclrtFree(payloadMrs[connection]), "payload MR free");
        }
        Check(deepepEp32CommDestroy(memoryComm), "memory destroy");
        std::cout << "DISPATCH_PASS node=" << node << " rounds=" << rounds << std::endl;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
