/* 功能：注册并启动Dispatch及独立角色ELF，查询完整入口的输出和工作区容量。 */
#include "ubx/dispatch_launch.h"
#include "ubx/dispatch_profile.h"
#include "runtime/rt.h"
#include <cstring>
#include <fstream>
#include <memory>
#include <vector>

namespace {
struct LocalModule {
    void* binary = nullptr;
    uint64_t signature = 0U;
    uint32_t cores = 0U;
    std::vector<uint8_t> image;
};
int Create(const char* path, const char* symbol, uint32_t cores, void** handle)
{
    if (path == nullptr || handle == nullptr) {
        return -1;
    }
    *handle = nullptr;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return -2;
    }
    const auto bytes = file.tellg();
    if (bytes < 64 || bytes > 64 * 1024 * 1024) {
        return -2;
    }
    std::unique_ptr<LocalModule> module(new LocalModule);
    module->cores = cores;
    module->image.resize(size_t(bytes));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(module->image.data()), bytes);
    if (!file || std::memcmp(module->image.data(), "\177ELF", 4U) != 0) {
        return -2;
    }
    // ELF镜像及注册签名在异步执行期间必须保持有效，与原阶段一直接启动契约一致。
    rtDevBinary_t binary{};
    binary.magic = 0x41415246U;
    binary.data = module->image.data();
    binary.length = module->image.size();
    int rc = rtDevBinaryRegister(&binary, &module->binary);
    if (rc != 0) {
        return rc;
    }
    rc = rtFunctionRegister(module->binary, &module->signature, symbol, symbol, 0U);
    if (rc != 0) {
        rtDevBinaryUnRegister(module->binary);
        return rc;
    }
    *handle = module.release();
    return 0;
}
}  // namespace
extern "C" int ubxDispatchLaunch(void* handle, uint64_t deviceArguments, void* stream)
{
    if (handle == nullptr || deviceArguments == 0U || (deviceArguments & 7U) != 0U || stream == nullptr) {
        return -1;
    }
    auto* module = static_cast<LocalModule*>(handle);
    rtArgsEx_t args{};
    args.args = &deviceArguments;
    args.argsSize = sizeof(deviceArguments);
    rtTaskCfgInfo_t task{};
    return rtKernelLaunchWithFlagV2(&module->signature, module->cores, &args, nullptr, static_cast<rtStream_t>(stream),
                                    0U, &task);
}
extern "C" int ubxDispatchDestroy(void* handle)
{
    if (handle == nullptr) {
        return 0;
    }
    auto* module = static_cast<LocalModule*>(handle);
    const int rc = rtDevBinaryUnRegister(module->binary);
    if (rc == 0) {
        delete module;
    }
    return rc;
}

extern "C" int ubxRelayCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_relay", ubx::kRelayCores, handle);
}
extern "C" int ubxRelayLaunch(void* handle, uint64_t arguments, void* stream)
{
    return ubxDispatchLaunch(handle, arguments, stream);
}
extern "C" int ubxRelayDestroy(void* handle)
{
    return ubxDispatchDestroy(handle);
}

extern "C" int ubxReceiverCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_receiver", ubx::kReceiverCores, handle);
}
extern "C" int ubxReceiverLaunch(void* handle, uint64_t arguments, void* stream)
{
    return ubxDispatchLaunch(handle, arguments, stream);
}
extern "C" int ubxReceiverDestroy(void* handle)
{
    return ubxDispatchDestroy(handle);
}
extern "C" int ubxDispatchCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch", ubx::kDispatchCores, handle);
}
// 测试入口同样启动56个AIV，生产入口和参数尺寸保持不变。
extern "C" int ubxDispatchProfileCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_profile", ubx::kDispatchCores, handle);
}
// 仅首尾计时仍启动完整56核，各核只拥有自己的32 B计时记录。
extern "C" int ubxDispatchCoreTotalCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_core_total", ubx::kDispatchCores, handle);
}
extern "C" int ubxDispatchFlagAuditCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_flag_audit", ubx::kDispatchCores, handle);
}

// 跨rank屏障单独注册为1 AIV；按值传comm和generation，不能复用8 B参数指针封套。
#include "barrier_kernel_launcher.h"
#include "ubx/round_barrier.h"
extern "C" int ubxBarrierKernelCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_round_barrier", 1U, handle);
}
extern "C" int ubxBarrierProfileKernelCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_round_barrier_profile", 1U, handle);
}
// 分层屏障只有一个AIV拥有私有QP；24 B封套包含参数地址、轮号及可选时间戳地址。
extern "C" int ubxTwoServerBarrierKernelCreate(const char* path, void** handle)
{
    return Create(path, "ubx_dispatch_two_server_barrier", 1U, handle);
}
extern "C" int ubxTwoServerBarrierKernelLaunch(void* handle, uint64_t argsAddress, uint64_t generation, uint64_t timing,
                                               void* stream)
{
    if (!handle || !argsAddress || (argsAddress & 7U) || (timing & 31U) || !stream || !generation ||
        generation > ubx::kBarrierMaxGeneration)
        return -1;
    auto* module = static_cast<LocalModule*>(handle);
    struct Arguments {
        uint64_t address, generation, timing;
    } arguments{argsAddress, generation, timing};
    rtArgsEx_t args{};
    args.args = &arguments;
    args.argsSize = sizeof(arguments);
    rtTaskCfgInfo_t task{};
    return rtKernelLaunchWithFlagV2(&module->signature, 1U, &args, nullptr, static_cast<rtStream_t>(stream), 0U, &task);
}
extern "C" int ubxBarrierProfileKernelLaunch(void* handle, uint64_t comm, uint64_t generation, uint64_t timing,
                                             void* stream)
{
    if (!handle || !comm || !timing || (timing & 31U) || !stream || !generation ||
        generation > ubx::kBarrierMaxGeneration)
        return -1;
    auto* module = static_cast<LocalModule*>(handle);
    struct Arguments {
        uint64_t comm, generation, timing;
    } arguments{comm, generation, timing};
    rtArgsEx_t args{};
    args.args = &arguments;
    args.argsSize = sizeof(arguments);
    rtTaskCfgInfo_t task{};
    return rtKernelLaunchWithFlagV2(&module->signature, 1U, &args, nullptr, static_cast<rtStream_t>(stream), 0U, &task);
}
extern "C" int ubxBarrierKernelLaunch(void* handle, uint64_t comm, uint64_t generation, void* stream)
{
    if (!handle || !comm || (comm & 7U) || !stream || !generation || generation > ubx::kBarrierMaxGeneration) return -1;
    auto* module = static_cast<LocalModule*>(handle);
    struct Arguments {
        uint64_t comm, generation;
    } arguments{comm, generation};
    static_assert(sizeof(Arguments) == 16U, "barrier launch ABI");
    rtArgsEx_t args{};
    args.args = &arguments;
    args.argsSize = sizeof(arguments);
    rtTaskCfgInfo_t task{};
    return rtKernelLaunchWithFlagV2(&module->signature, 1U, &args, nullptr, static_cast<rtStream_t>(stream), 0U, &task);
}

// EP32固定拓扑布局；调用方只提供本rank的BS×8路由输入，其余内存供设备同步及执行。
extern "C" int ubxDispatchGetLayout(uint32_t bs, ubx::DispatchLayout* layout)
{
    if (!layout || (bs != 32U && bs != 64U && bs != 128U)) return -1;
    *layout = {ubx::kRanks,
               ubx::kServers,
               ubx::kRanksPerServer,
               ubx::kExpertsPerRank,
               ubx::kRemoteGroups,
               ubx::kSendersPerGroup,
               ubx::kReceiverRecordBytes,
               sizeof(ubx::DispatchOutputSegment),
               ubx::LocalRouteBytes(bs),
               uint64_t(ubx::kServers) * bs * ubx::kRelaySlotBytes,
               ubx::LocalRecvBytes(bs),
               ubx::kDispatchPlanBytes,
               uint64_t(ubx::kDispatchOutputSegments) * sizeof(ubx::DispatchOutputSegment),
               ubx::DispatchSegmentRows(bs),
               uint64_t(ubx::DispatchSegmentRows(bs)),
               uint64_t(ubx::DispatchSegmentRows(bs)) * ubx::kReceiverRowBytes,
               ubx::LocalRouteCopyBytes(bs)};
    return 0;
}
