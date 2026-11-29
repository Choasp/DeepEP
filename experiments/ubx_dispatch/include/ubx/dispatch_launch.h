/* 功能：定义56核入口的角色边界，8个机内发送核在发完后参与中转。 */
#ifndef UBX_DISPATCH_LAUNCH_H
#define UBX_DISPATCH_LAUNCH_H
#include "ubx/receiver_plan.h"
#include "ubx/relay_plan.h"
#include "ubx/route_sync.h"
namespace ubx {
// 角色边界由各类核数推导；完整入口与Host/诊断共用，禁止独立写死编号。
constexpr uint32_t kDispatchLocalBegin=kActiveSenderCores;
constexpr uint32_t kDispatchRelayBegin=kDispatchLocalBegin+kLocalCores;
constexpr uint32_t kDispatchReceiverBegin=kDispatchRelayBegin+kRelayCores;
constexpr uint32_t kDispatchCores=kDispatchReceiverBegin+kReceiverCores;
constexpr uint32_t kDispatchRelayWorkers=kRelayCores+kLocalCores;
struct DispatchLaunchArgs {
    SenderWithLocalLaunchArgs sender;
    RelayLaunchArgs relay;
    ReceiverLaunchArgs receiver;
    LocalRouteCopyArgs localRoutes; // 完整入口的机内路由复制地址，复用原有两个地址字。
    RouteSyncArgs routes; // EP32本地输入；4目标组QP、独占尾片及组内分摊来源的地址表由Host提供。
};
static_assert(sizeof(DispatchLaunchArgs)==312U,"EP32 local-route dispatch ABI");
static_assert(kActiveSenderCores+kLocalCores==kDispatchRelayBegin &&
    kDispatchRelayBegin+kRelayCores==kDispatchReceiverBegin &&
    kDispatchReceiverBegin+kReceiverCores==kDispatchCores,"56-core role partition");
}
// Host仅启动固定EP32；Launch转发完整本地路由参数封套的设备地址。
namespace ubx {
struct DispatchLayout {
    uint32_t epSize,servers,ranksPerServer,expertsPerRank,remoteGroups,sendersPerGroup;
    uint32_t receiverRecordBytes,outputSegmentBytes; // UB目录记录与GM单段描述符字节数。
    uint64_t routeBytes,relayBytes,recvBytes,planBytes,outputSegmentsBytes,segmentCapacityRows,maxOutputRows,outputBytes;
    uint64_t localRouteCopyBytes; // 本卡机内路由接收区的字节数。
};
}
extern "C" int ubxDispatchGetLayout(uint32_t bs,ubx::DispatchLayout* layout);
extern "C" int ubxDispatchCreate(const char* elfPath,void** handle);
extern "C" int ubxDispatchLaunch(void* handle,uint64_t deviceArguments,void* stream);
extern "C" int ubxDispatchDestroy(void* handle);
#endif
