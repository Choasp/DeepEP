/* 功能：移植TileXR UniTest 9904d4fc的单核dissemination barrier。
 * 每阶段只有一个前驱写本rank的32 B槽；>=允许快rank下一代通知先到，不清理阶段槽。
 * 业务Dispatch全部核和清Flag的MTE3已结束后，才由同stream启动本kernel。 */
#include "kernel_operator.h"
#include "comm_args.h"
#include "ubx/round_barrier.h"
namespace {
template<AscendC::HardEvent event> __aicore__ inline void BarrierSync() {
    const auto id=GetTPipePtr()->FetchEventID(event);
    AscendC::SetFlag<event>(id);AscendC::WaitFlag<event>(id);
}
}
// 两个入口共用同一屏障算法；测试入口仅在测量区间外写回开始/结束计数器。
__aicore__ inline void RunRoundBarrier(GM_ADDR commArgs,uint64_t generation,uint64_t timing) {
    using namespace AscendC;
    const uint64_t begin=timing?GetSystemCycle():0U;
    auto* args=reinterpret_cast<__gm__ TileXR::CommArgs*>(commArgs);
    TPipe pipe;TBuf<QuePosition::VECCALC> sendBuffer,receiveBuffer;
    pipe.InitBuffer(sendBuffer,ubx::kBarrierSlotBytes);pipe.InitBuffer(receiveBuffer,ubx::kBarrierSlotBytes);
    auto send=sendBuffer.Get<int64_t>(),receive=receiveBuffer.Get<int64_t>();
    for(uint32_t word=0U;word<4U;++word) send.SetValue(word,int64_t(generation));
    BarrierSync<HardEvent::S_MTE3>();
    const uint32_t rank=args->rank,world=args->rankSize;
    for(uint32_t stage=0U,distance=1U;distance<world;++stage,distance*=2U) {
        const uint32_t target=(rank+distance)%world;
        const uint64_t offset=ubx::kBarrierSignalOffset+stage*ubx::kBarrierSlotBytes;
        GlobalTensor<int64_t> remote,local;
        remote.SetGlobalBuffer(reinterpret_cast<__gm__ int64_t*>(args->peerMems[target]+offset),4U);
        local.SetGlobalBuffer(reinterpret_cast<__gm__ int64_t*>(args->peerMems[rank]+offset),4U);
        DataCopy(remote,send,4U);BarrierSync<HardEvent::MTE3_S>();
        bool arrived;
        do {
            DataCopy(receive,local,4U);BarrierSync<HardEvent::MTE2_S>();
            arrived=true;
            for(uint32_t word=0U;word<4U;++word) arrived=arrived && receive.GetValue(word)>=int64_t(generation);
            BarrierSync<HardEvent::S_MTE2>(); // 标量读完UB，下一次MTE2才能覆盖。
        } while(!arrived);
    }
    if(timing) {
        const uint64_t end=GetSystemCycle();
        send.SetValue(0U,int64_t(begin));send.SetValue(1U,int64_t(end));
        send.SetValue(2U,int64_t(generation));send.SetValue(3U,int64_t(rank));
        BarrierSync<HardEvent::S_MTE3>();
        GlobalTensor<int64_t> target;target.SetGlobalBuffer(reinterpret_cast<__gm__ int64_t*>(timing),4U);
        DataCopy(target,send,4U);BarrierSync<HardEvent::MTE3_S>();
    }
}
extern "C" __global__ __aicore__ void ubx_dispatch_round_barrier(GM_ADDR commArgs,uint64_t generation) {
    RunRoundBarrier(commArgs,generation,0U);
}
extern "C" __global__ __aicore__ void ubx_dispatch_round_barrier_profile(GM_ADDR commArgs,uint64_t generation,uint64_t timing) {
    RunRoundBarrier(commArgs,generation,timing);
}

#if defined(__NPU_ARCH__) && (__NPU_ARCH__ == 3510)
/* 功能：机内两次MTE汇合夹住代表rank的RDMA通知；每个QP仅由本kernel的单AIV访问。 */
#include "tilexr_rdma_write.h"
#include "ubx/two_server_barrier_engine.h"
namespace {
constexpr uint32_t kBarrierRdmaWork=TileXR::RDMAWriteWorkScratchBytes();
constexpr uint32_t kBarrierRdmaContext=TileXR::RDMAWriteContextBytes(8192U);
struct TwoServerBarrierIo {
    ubx::TwoServerBarrierArgs args;
    AscendC::LocalTensor<uint8_t> w;
    __aicore__ inline void Generation(uint64_t generation) {
        for(uint32_t i=0U;i<4U;++i) w.ReinterpretCast<uint64_t>().SetValue(i,generation);
    }
    __aicore__ inline void Write(uint64_t address) {
        AscendC::GlobalTensor<uint64_t> gm;gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(address),4U);
        BarrierSync<AscendC::HardEvent::S_MTE3>();
        AscendC::DataCopy(gm,w.ReinterpretCast<uint64_t>(),4U);
        BarrierSync<AscendC::HardEvent::MTE3_S>();
    }
    __aicore__ inline void Read(uint64_t address) {
        AscendC::GlobalTensor<uint64_t> gm;gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint64_t*>(address),4U);
        BarrierSync<AscendC::HardEvent::S_MTE2>();
        AscendC::DataCopy(w[32U].ReinterpretCast<uint64_t>(),gm,4U);
        BarrierSync<AscendC::HardEvent::MTE2_S>();
    }
    __aicore__ inline void Wait(uint64_t address,uint64_t generation) {
        bool ready;
        do {
            Read(address);ready=true;
            for(uint32_t i=0U;i<4U;++i) ready=ready && w[32U].ReinterpretCast<uint64_t>().GetValue(i)>=generation;
        } while(!ready);
    }
    __aicore__ inline void Local(uint32_t stage,uint64_t generation) {
        const auto* comm=reinterpret_cast<const __gm__ TileXR::CommArgs*>(args.localComm);
        Generation(generation);
        // 每阶段使用独立dissemination槽；每槽仅一个前驱写，16卡需4跳，不清历史轮号。
        for(uint32_t hop=0U,distance=1U;distance<uint32_t(comm->rankSize);++hop,distance*=2U) {
            const uint32_t target=(uint32_t(comm->rank)+distance)%uint32_t(comm->rankSize);
            const uint64_t offset=ubx::kBarrierSignalOffset+(stage*ubx::kBarrierMaxStages+hop)*32U;
            Write(reinterpret_cast<uint64_t>(comm->peerMems[target])+offset);
            Wait(reinterpret_cast<uint64_t>(comm->peerMems[comm->rank])+offset,generation);
        }
    }
    __aicore__ inline uint32_t Exchange(uint64_t generation) {
        Generation(generation);Write(args.signals); // MTE3已完成，NIC才能读取32 B源通知。
        const auto* view=reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(args.rdmaView);
        TileXR::RDMAWriteContext context(w[96U+kBarrierRdmaWork]);
        uint32_t result=context.Restore(view);
        if(result) return result;
        TileXR::RDMAWriteOptions options;
        result=TileXR::RDMAWrite(view,0U,32U,32U,options,w[96U],context);
        if(!result) result=TileXR::RDMAWait(view,w[96U],context);
        const uint32_t saved=context.Save();
        if(!result) result=saved;
        if(!result) Wait(args.signals+32U,generation);
        return result;
    }
};
}
extern "C" __global__ __aicore__ void ubx_dispatch_two_server_barrier(GM_ADDR argumentAddress,uint64_t generation,uint64_t timing) {
    const uint64_t begin=AscendC::GetSystemCycle();
    const auto* input=reinterpret_cast<const __gm__ ubx::TwoServerBarrierArgs*>(argumentAddress);
    const ubx::TwoServerBarrierArgs args{input->localComm,input->rdmaView,input->signals,input->status,input->rank,input->localRanks};
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> buffer;
    pipe.InitBuffer(buffer,96U+kBarrierRdmaWork+kBarrierRdmaContext);
    const auto w=buffer.Get<uint8_t>();TwoServerBarrierIo io{args,w};
    const uint32_t localRanks=args.localRanks?args.localRanks:2U;
    const uint32_t status=ubx::RunTwoServerBarrier(io,args.rank,generation,localRanks);
    const uint64_t end=AscendC::GetSystemCycle();
    const auto words=w.ReinterpretCast<uint64_t>();
    words.SetValue(0U,status);words.SetValue(1U,generation);words.SetValue(2U,args.rank);words.SetValue(3U,1U);
    io.Write(args.status);
    // 失败时保持当前stream停在屏障内，不让已排队的下一轮Dispatch越过失败屏障。
    // 测试控制器只在有界超时后终止自己创建的worker；不尝试设备故障恢复。
    if(status) for(;;) io.Read(args.status);
    if(timing) {
        words.SetValue(0U,begin);words.SetValue(1U,end);words.SetValue(2U,generation);words.SetValue(3U,args.rank);
        io.Write(timing);
    }
}
#endif
