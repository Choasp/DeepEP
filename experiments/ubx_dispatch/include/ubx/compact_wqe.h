/* 功能：从 UB 合包记录生成 固定 4 SGE 的 WQE，双包按字段读取两个相邻 token。
 * 所有权：每个QP/AIV独占scratch；复用通用发布状态机及尾CQE，不改变MR生命周期。 */
#ifndef UBX_COMPACT_WQE_H
#define UBX_COMPACT_WQE_H
#include "ubx/sender_plan.h"
#include "tilexr_rdma_write_tasks.h"
#include "ubx/register_wqe.h"
#include "ubx/sender_profile.h"
namespace ubx {
class CompactWqeBatch {
public:
    __aicore__ inline CompactWqeBatch(const SenderConfig& config,
        const AscendC::LocalTensor<uint32_t>& records, TaskRange owned,
        const AscendC::LocalTensor<uint8_t>& scratch)
        : config_(config),records_(records),owned_(owned),scratch_(scratch) {}

    template<class IO,class Trace>
    __aicore__ inline uint32_t Post(const TileXRRDMADeviceView& view,IO& io,Trace& trace) {
        // 单包和双包都占两个 SQ 块，直接按 WQE 数量提交。
        const uint32_t blocks = owned_.count * kPayloadSqBlocks;
        MarkBatch(trace, blocks);
#ifdef UBX_DEEPEP_RDMA
        return io.PostPrepared(view,owned_.count,blocks,*this,trace);
#else
        return TileXR::RdmaWire::PutPreparedTasks(view,owned_.count,blocks,*this,
            TileXR::RDMAWriteTaskOptions{},io,trace);
#endif
    }
    template<class IO,class Trace>
    __aicore__ inline void Encode(IO& io,const TileXRRDMADeviceView& view,uint64_t firstSq,uint64_t firstWr,Trace& trace) const {
        (void)io;
        (void)firstSq; // 发布器保证整批 SQ 不绕回，owner 为 0x40。
        using Event=TileXR::RdmaWire::TaskPipelineEvent;
        trace.Mark(Event::EncodeSetupBegin);
        const uint32_t count=owned_.count;
        auto* out=reinterpret_cast<__ubuf__ uint32_t*>(scratch_[TileXR::RdmaWire::kPipelineWqeOffset].GetPhyAddr());
        auto* records=reinterpret_cast<__ubuf__ uint32_t*>(records_.GetPhyAddr());
        const uint64_t remote=view.remoteAddress+config_.layout.remoteRelay+
            uint64_t(config_.rank/kRanksPerServer)*config_.bs*kRelaySlotBytes;
        const uint64_t hidden=view.localAddress+config_.layout.hidden;
        const uint64_t scales=view.localAddress+config_.layout.scales;
        const uint64_t weights=view.localAddress+config_.layout.weights;
        const uint64_t flag=view.localAddress+config_.layout.epochFlags;
        const uint32_t localKey=view.localKey&0x7fffffffU;
        const uint32_t remoteKey=view.remoteKey,headerKey=view.localKey&0xffffff00U;
        const uint32_t sequence=uint32_t(firstWr&3U);
        trace.Mark(Event::EncodeSetupEnd);
        trace.Mark(Event::WireZeroBegin);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>();
        AscendC::Duplicate(scratch_[TileXR::RdmaWire::kPipelineWqeOffset].ReinterpretCast<uint32_t>(),
            uint32_t(0),count*kPayloadSqBlocks*16U);
        AscendC::PipeBarrier<PIPE_V>(); // 清零先于所有离散 wire 字段存储。
        trace.Mark(Event::WireZeroEnd);
        trace.Mark(Event::RegisterIssueBegin);
        __VEC_SCOPE__ {
            namespace R=AscendC::MicroAPI;
            using WqeReg::Vec;using WqeReg::Mask;
            Mask all=R::CreateMask<uint32_t>(),active,last;
            Vec lane,bases,token,length,low,high,value,temp,constant;
            R::RegTensor<int32_t> signedLane;
            R::Arange(signedLane,0);
            lane=reinterpret_cast<Vec&>(signedLane);
            R::Compares<uint32_t,AscendC::CMPMODE::LT>(active,lane,count,all);
            R::Compares<uint32_t,AscendC::CMPMODE::EQ>(last,lane,count-1U,active);
            R::ShiftLefts(bases,lane,int16_t(5),active);
            R::Adds(temp,lane,owned_.first,active);
            R::ShiftLefts(temp,temp,int16_t(1),active);
            R::DataCopyGather(token,records,temp,active);
            R::Adds(temp,temp,1U,active);
            R::DataCopyGather(length,records,temp,active);
            // 固定头模板跨WQE广播；末WQE同时设置两个完成控制字段。
            R::Adds(value,lane,sequence,active);R::Duplicate(constant,3U);
            R::And(value,value,constant,active);R::ShiftLefts(value,value,int16_t(12),active);
            R::Duplicate(constant,0x40240000U | (2U * kPayloadSges));R::Or(value,value,constant,active);
            R::Duplicate(temp,0x00800000U);R::Duplicate(constant,0U);
            R::Select(temp,temp,constant,last);R::Or(value,value,temp,active);
            WqeReg::Field(out,bases,0U,value,active);
            WqeReg::Constant(out,bases,1U,0x10000000U,active);
            R::Duplicate(value,0x24000000U);R::Duplicate(temp,0x04000000U);
            R::Select(value,value,temp,last);WqeReg::Field(out,bases,4U,value,active);
            R::Muls(value,length,kPayloadBytes,active);
            R::Adds(value,value,kFlagBytes,active);
            WqeReg::Field(out,bases,5U,value,active);
            WqeReg::Address(low,high,token,kRelaySlotBytes,remote,active);
            WqeReg::Field(out,bases,8U,high,active);WqeReg::Field(out,bases,9U,low,active);
            WqeReg::Constant(out,bases,10U,remoteKey,active);
            WqeReg::Constant(out,bases,11U,headerKey,active);

            // 每个字段的两条源记录相邻，双包直接加倍该 SGE 的长度。
            R::Adds(bases,bases,12U,active);
            WqeReg::Address(low,high,token,kHiddenBytes,hidden,active);
            R::Muls(value,length,kHiddenBytes,active);
            WqeReg::Sge(out,bases,0U,low,high,value,localKey,active);
            WqeReg::Address(low,high,token,kPaddedScaleBytes,scales,active);
            R::Muls(value,length,kPaddedScaleBytes,active);
            WqeReg::Sge(out,bases,1U,low,high,value,localKey,active);
            WqeReg::Address(low,high,token,kWeightBytes,weights,active);
            R::Muls(value,length,kWeightBytes,active);
            WqeReg::Sge(out,bases,2U,low,high,value,localKey,active);
            WqeReg::Constant(out,bases,12U,uint32_t(flag>>32U),active);
            WqeReg::Constant(out,bases,13U,uint32_t(flag),active);
            WqeReg::Constant(out,bases,14U,kFlagBytes,active);
            WqeReg::Constant(out,bases,15U,localKey|0x80000000U,active);
        }
        trace.Mark(Event::RegisterIssueEnd);
        trace.Mark(Event::EncodeDrainBegin);
        // wire只由MTE3读取；下发依赖后Scalar继续发布，完成等待计入真正的SQ发布窗口。
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE3>();
        trace.Mark(Event::EncodeDrainEnd);
    }

private:
    // 仅完整打点需要逐核 token 数。SQ 编码只依赖包数。
    __aicore__ inline void MarkBatch(NoSenderProfile&,uint32_t) const {}
    __aicore__ inline void MarkBatch(TileXR::RdmaWire::NullTaskTrace&,uint32_t) const {}
    template<class Trace>
    __aicore__ inline void MarkBatch(Trace& trace,uint32_t blocks) const {
        if (!owned_.count) return;
        using Event=TileXR::RdmaWire::TaskPipelineEvent;
        trace.Mark(Event::MetadataBegin);
        uint32_t tokens=0U;
        for (uint32_t packet=0U;packet<owned_.count;++packet)
            tokens+=records_.GetValue((owned_.first+packet)*2U+1U);
        trace.Mark(Event::MetadataEnd);
        trace.Mark(uint32_t(Event::BatchSummary),owned_.count,tokens,blocks);
    }
    static_assert(kMaxOwnedTasks<=64U && kPayloadSqBlocks==2U,"register WQE layout");
#ifdef UBX_DEEPEP_RDMA
    // The caller keeps config alive and unchanged until synchronous Post returns.
    const SenderConfig& config_;
#else
    SenderConfig config_;
#endif
    AscendC::LocalTensor<uint32_t> records_;
    TaskRange owned_;
    AscendC::LocalTensor<uint8_t> scratch_;
};
} // namespace ubx
#endif
