/* 功能：私有Memory域和单调轮号的Host所有权；轮间只下发kernel，不做Host同步或memset。 */
#include "ubx/round_barrier.h"
#include "ubx/dispatch_launch.h"
#include "barrier_kernel_launcher.h"
#include "ep32_transport.h"
#include "acl/acl.h"
#include <memory>
extern "C" int ubxBarrierProfileKernelCreate(const char*, void**);
extern "C" int ubxBarrierProfileKernelLaunch(void*, uint64_t, uint64_t, uint64_t, void*);
namespace {
struct Barrier {
    void* kernel = nullptr;
    TileXRCommPtr comm = nullptr;
    GM_ADDR args = nullptr;
    void* stream = nullptr;
    uint64_t submitted = 0U;
    bool ready = false, failed = false;
    bool profile = false, hierarchical = false;
};
bool Available(const Barrier* b)
{
    return b && b->ready && !b->failed && b->submitted < ubx::kBarrierMaxGeneration;
}
}  // namespace
static int CreateBarrier(const char* path, int rank, int world, int domain, void* stream, void** handle, bool profile)
{
    if (!handle) return -1;
    *handle = nullptr;
    if (!path || !stream || world < 1 || world > int(ubx::kBarrierMaxRanks) || rank < 0 || rank >= world || domain <= 0)
        return -1;
    std::unique_ptr<Barrier> b(new Barrier);
    b->stream = stream;
    b->profile = profile;
    int rc = profile ? ubxBarrierProfileKernelCreate(path, &b->kernel) : ubxBarrierKernelCreate(path, &b->kernel);
    if (rc) return rc;
    // 集合初始化失败也可能已有peer映射本rank内存，保留handle到全rank停止后统一释放。
    *handle = b.release();
    auto* state = static_cast<Barrier*>(*handle);
    rc = deepepEp32CommInitRankMemoryDomain(domain, world, rank, &state->comm);
    if (rc) return rc;
    TileXR::CommArgs* host = nullptr;
    rc = deepepEp32GetCommArgsHost(state->comm, host);
    if (rc) return rc;
    if (!host || host->rank != rank || host->rankSize != world ||
        host->peerMemBytes < ubx::kBarrierSignalOffset + ubx::kBarrierSignalBytes)
        return -2;
    for (int p = 0; p < world; ++p)
        if (!host->peerMems[p]) return -2;
    rc = aclrtMemset(host->peerMems[rank] + ubx::kBarrierSignalOffset, ubx::kBarrierSignalBytes, 0,
                     ubx::kBarrierSignalBytes);
    if (rc) return rc;
    rc = deepepEp32GetCommArgsDev(state->comm, state->args);
    if (rc) return rc;
    if (!state->args) return -2;
    state->ready = true;
    return 0;  // 调用方全rank准备汇合后才可发送第一条通知，避免初始化覆盖已到达信号。
}
extern "C" int ubxRoundBarrierCreate(const char* path, int rank, int world, int domain, void* stream, void** handle)
{
    return CreateBarrier(path, rank, world, domain, stream, handle, false);
}
extern "C" int ubxRoundBarrierProfileCreate(const char* path, int rank, int world, int domain, void* stream,
                                            void** handle)
{
    return CreateBarrier(path, rank, world, domain, stream, handle, true);
}
// 本入口借用调用方准备的机内Memory域及代表QP，不再创建跨机Memory域或改写传输环境。
static int CreateTwoServerBarrier(const char* path, uint64_t address, void* stream, void** handle, bool profile)
{
    if (!handle) return -1;
    *handle = nullptr;
    if (!path || !address || (address & 7U) || !stream) return -1;
    std::unique_ptr<Barrier> b(new Barrier);
    const int rc = ubxTwoServerBarrierKernelCreate(path, &b->kernel);
    if (rc) return rc;
    b->args = reinterpret_cast<GM_ADDR>(address);
    b->stream = stream;
    b->profile = profile;
    b->hierarchical = b->ready = true;
    *handle = b.release();
    return 0;
}
extern "C" int ubxTwoServerBarrierCreate(const char* path, uint64_t address, void* stream, void** handle)
{
    return CreateTwoServerBarrier(path, address, stream, handle, false);
}
extern "C" int ubxTwoServerBarrierProfileCreate(const char* path, uint64_t address, void* stream, void** handle)
{
    return CreateTwoServerBarrier(path, address, stream, handle, true);
}
static int LaunchBarrier(void* handle, uint64_t timing)
{
    auto* b = static_cast<Barrier*>(handle);
    if (!Available(b) || b->profile != (timing != 0U) || (timing & 31U)) return -1;
    int64_t generation = int64_t(b->submitted + 1U);
    int rc = b->hierarchical ? 0 : deepepEp32CommNextMagic(b->comm, &generation);
    if (!rc && generation != int64_t(b->submitted + 1U)) rc = -2;
    if (!rc && b->hierarchical)
        rc = ubxTwoServerBarrierKernelLaunch(b->kernel, reinterpret_cast<uint64_t>(b->args), uint64_t(generation),
                                             timing, b->stream);
    else if (!rc)
        rc = b->profile ? ubxBarrierProfileKernelLaunch(b->kernel, reinterpret_cast<uint64_t>(b->args),
                                                        uint64_t(generation), timing, b->stream)
                        : ubxBarrierKernelLaunch(b->kernel, reinterpret_cast<uint64_t>(b->args), uint64_t(generation),
                                                 b->stream);
    if (rc) {
        b->failed = true;
        return rc;
    }
    ++b->submitted;
    return 0;
}
extern "C" int ubxRoundBarrierLaunch(void* handle)
{
    return LaunchBarrier(handle, 0U);
}
extern "C" int ubxRoundBarrierProfileLaunch(void* handle, uint64_t timing)
{
    return LaunchBarrier(handle, timing);
}
extern "C" int ubxDispatchRoundLaunch(void* dispatch, void* barrier, uint64_t arguments)
{
    auto* b = static_cast<Barrier*>(barrier);
    if (!Available(b) || b->profile) return -1;
    const int rc = ubxDispatchLaunch(dispatch, arguments, b->stream);
    if (rc) {
        b->failed = true;
        return rc;
    }
    return ubxRoundBarrierLaunch(barrier);
}
extern "C" int ubxRoundBarrierDestroy(void* handle)
{
    if (!handle) return 0;
    auto* b = static_cast<Barrier*>(handle);
    // 调用方已保证所有rank最后一次执行结束；释放顺序不影响在途peer映射。
    if (b->comm) {
        const int rc = deepepEp32CommDestroy(b->comm);
        if (rc) return rc;
        b->comm = nullptr;
    }
    const int rc = ubxDispatchDestroy(b->kernel);
    if (!rc) delete b;
    return rc;
}
