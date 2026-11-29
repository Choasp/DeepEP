/* 功能：2×2设备屏障的三段顺序；IO实现机内MTE、代表RDMA交换及错误后停止放行。 */
#ifndef UBX_TWO_SERVER_BARRIER_ENGINE_H
#define UBX_TWO_SERVER_BARRIER_ENGINE_H
#include "ubx/round_barrier.h"
namespace ubx {
template<class IO>
__aicore__ inline uint32_t RunTwoServerBarrier(IO& io,uint32_t rank,uint64_t generation,uint32_t localRanks=2U) {
    // 机内全部rank先证明本轮业务已完成，首rank代表才能向另一机发通知。
    io.Local(0U,generation);
    if(rank%localRanks==0U) {
        const uint32_t status=io.Exchange(generation);
        if(status) return status;
    }
    // 其他rank可先进入第二阶段，必须等代表完成跨机确认后才能通过独立release阶段。
    io.Local(1U,generation);
    return 0U;
}
}
#endif
