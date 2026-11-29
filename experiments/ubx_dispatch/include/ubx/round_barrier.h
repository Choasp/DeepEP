/* 功能：同stream轮末屏障；调用方负责首次全rank启动汇合和最终全rank资源释放边界。 */
#ifndef UBX_ROUND_BARRIER_H
#define UBX_ROUND_BARRIER_H
#include <cstdint>
namespace ubx {
// 移植自TileXR UniTest 9904d4fc；私有Memory域，不使用业务QP和数据Flag。
constexpr uint32_t kBarrierMaxRanks=128U,kBarrierMaxStages=7U,kBarrierSlotBytes=32U;
constexpr uint64_t kBarrierSignalOffset=2ULL*1024U*1024U;
constexpr uint32_t kBarrierSignalBytes=kBarrierMaxStages*kBarrierSlotBytes;
constexpr uint64_t kBarrierMaxGeneration=0x7fffffffULL;
// 两server分层屏障：localComm含同机2或16rank；首rank独占一个RDMA QP和96 B注册区。
// signals[0:32]为发送源，[32:64]为入站通知；status独立32 B。资源由调用方持有至全rank结束。
struct TwoServerBarrierArgs {
    uint64_t localComm,rdmaView,signals,status;
    uint32_t rank,localRanks; // localRanks=0兼容原2×2参数；新调用方显式传2或16。
};
static_assert(sizeof(TwoServerBarrierArgs)==40U,"two-server barrier ABI");
}
// 所有rank使用同一独占domain（建议1，业务域通常0），同序调用。成功后仍须一次全rank准备汇合。
// 若初始化中途失败但*handle非空，资源仍由调用方持有，只能在全rank停止后Destroy。
extern "C" int ubxRoundBarrierCreate(const char* elfPath,int rank,int world,int domain,void* stream,void** handle);
// deviceArguments指向固定TwoServerBarrierArgs；rank为紧凑测试编号，rank%localRanks==0为代表。
extern "C" int ubxTwoServerBarrierCreate(const char* elfPath,uint64_t deviceArguments,void* stream,void** handle);
// 仅提交1个AIV，不同步Host。handle固定在创建时的stream，单Host线程按序使用。
extern "C" int ubxRoundBarrierLaunch(void* handle);
// 顺序提交Dispatch→Barrier；任一提交失败后handle失效，调用方必须停止整个测试批次。
extern "C" int ubxDispatchRoundLaunch(void* dispatch,void* barrier,uint64_t deviceArguments);
// 所有rank已完成最后一次stream执行并在Host汇合之后调用；不隐式做集合同步。
extern "C" int ubxRoundBarrierDestroy(void* handle);
#endif
