/* 功能：完整56核测试入口的独立封套；内嵌当前拓扑生产参数，事件区由每核独占。 */
#ifndef UBX_DISPATCH_PROFILE_H
#define UBX_DISPATCH_PROFILE_H
#include "ubx/dispatch_launch.h"
#include "ubx/sender_profile.h"
#if defined(__CCE_AICORE__) || defined(__CCE__) || defined(__NPU_ARCH__)
#define UBX_DISPATCH_PROFILE_INLINE __aicore__ inline
#else
#define UBX_DISPATCH_PROFILE_INLINE inline
#endif
namespace ubx {
constexpr uint32_t kDispatchEventCapacity=3584U;
constexpr uint32_t kDispatchEventBytes=kDispatchEventCapacity*16U;
// 机内发送核和专职中转核都记录中转细分事件，GM按核号连续分配。
constexpr uint32_t kDispatchRelayEventCapacity=10240U;
constexpr uint32_t kDispatchRelayEventBytes=kDispatchRelayEventCapacity*16U;
constexpr uint32_t kDispatchEventStorageBytes=kDispatchCores*kDispatchEventBytes+
    kDispatchRelayWorkers*(kDispatchRelayEventBytes-kDispatchEventBytes);
UBX_DISPATCH_PROFILE_INLINE uint32_t DispatchEventCapacity(uint32_t core) {
    return core>=kDispatchLocalBegin && core<kDispatchReceiverBegin?kDispatchRelayEventCapacity:kDispatchEventCapacity;
}
UBX_DISPATCH_PROFILE_INLINE uint32_t DispatchEventOffset(uint32_t core) {
    const uint32_t precedingRelay=core<=kDispatchLocalBegin?0U:
        core<kDispatchReceiverBegin?core-kDispatchLocalBegin:kDispatchRelayWorkers;
    return core*kDispatchEventBytes+precedingRelay*(kDispatchRelayEventBytes-kDispatchEventBytes);
}
// BS32事件预算沿用较大的历史容量，覆盖发送与中转细分，另留64事件。
// watch细分还随扫描次数增加；写入受本核容量保护，超出只计丢失，实机仍须核验零丢事件。
static_assert(kDispatchEventCapacity>=48U*44U+64U,"BS32 send issue detail event budget");
struct alignas(32) DispatchProfileArgs {
    DispatchLaunchArgs dispatch;
    uint64_t profiles,events;
    // Host逐轮指定；关闭时只跳过watch细分事件，保留业务及粗粒度profile。
    uint64_t relayWatchDetail=1U;
};
// 仅首尾入口复用测试封套，只访问 profiles。每个 AIV 独占 32 B。
struct alignas(32) CoreTotalRecord {
    uint64_t start,end,status,active;
};
static_assert(sizeof(CoreTotalRecord)==32U,"core total record ABI");
struct DispatchFlagAuditArgs {
    uint64_t recv,relay,errors;
    uint32_t bs,epoch;
    uint64_t upperSourceBuffer, relayFlagOffsets;
    uint32_t lowerFlagCount, upperFlagCount;
};
static_assert(sizeof(DispatchProfileArgs)==352U,"EP32 profile envelope ABI");
static_assert(kReceiverWorkspaceBytes+kDispatchEventBytes<=248U*1024U,"receiver profile UB budget");
static_assert(kRelayWorkspaceBytes+kDispatchRelayEventBytes<=248U*1024U,"relay profile UB budget");
}
#undef UBX_DISPATCH_PROFILE_INLINE
extern "C" int ubxDispatchProfileCreate(const char* path,void** handle);
// 与完整打点同时编译；Host在launch前选择符号，业务循环中不判断计时模式。
extern "C" int ubxDispatchCoreTotalCreate(const char* path,void** handle);
extern "C" int ubxDispatchFlagAuditCreate(const char*,void**);
// 测试barrier只增加32 B时间戳输出，通信域与轮号生命周期沿用生产实现。
extern "C" int ubxRoundBarrierProfileCreate(const char*,int,int,int,void*,void**);
extern "C" int ubxRoundBarrierProfileLaunch(void*,uint64_t);
extern "C" int ubxTwoServerBarrierProfileCreate(const char*,uint64_t,void*,void**);
#endif
