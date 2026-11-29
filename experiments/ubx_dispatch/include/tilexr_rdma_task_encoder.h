/* Copyright (c) 2026 UBX contributors. Licensed under the Apache License, Version 2.0. */
/* 功能：每 QP 的完整 WQE 列表在 UB 中按字段向量编码；状态与 pending 使用 TileXR UB context。
 * 调用关系：tilexr_rdma_write_tasks.h 使用 TaskQueueIO；ContextIO 提供元数据、MTE3 发布及门铃。
 * 所有权：一个 AIV 独占 QP、context 和编码 scratch，context 与工作区不能重叠。
 * Purpose: Vector-encode a QP's complete WQE list in UB using TileXR context metadata.
 * Calls: Task adapters use TaskQueueIO; ContextIO supplies metadata, MTE3 publication and doorbells.
 * Ownership: One AIV owns each QP, context and disjoint encoding scratch. */
#ifndef UBX_RDMA_TASK_ENCODER_H
#define UBX_RDMA_TASK_ENCODER_H
#include "tilexr_rdma_write.h"
namespace TileXR {
namespace RdmaWire {
constexpr uint32_t kTaskHeaderLanes = kPipelineBatchMax;
constexpr uint32_t kTaskSgeLanes = kPipelineBatchMax * TILEXR_RDMA_DEVICE_MAX_SGE;
constexpr uint32_t kTaskValueWords = 4U * (kTaskHeaderLanes + kTaskSgeLanes);
// 原wire scratch之后追加native字段、字节序临时区、两种索引及Scatter工作区。
constexpr uint32_t kWriteTaskScratchBytes = kPipelineSgeScratchBytes +
    4U * (2U * kTaskValueWords + kTaskHeaderLanes + 2U * kTaskSgeLanes + kTaskHeaderLanes);

#if defined(__NPU_ARCH__) && (__NPU_ARCH__ == 3510)
class TaskQueueIO : public RdmaDeviceDetail::ContextIO {
public:
    __aicore__ inline TaskQueueIO(RDMAWriteContext& context, const AscendC::LocalTensor<uint8_t>& scratch)
        : ContextIO(context, scratch), scratch_(scratch) {}

    // stop与wire使用独立UB区域，stop可在Vector编码期间搬出；正文/入口仍走同步Publish。
    // 后续Publish的MTE3_S同时排空stop，敲门前不再需要单独等待它。
    __aicore__ inline void PublishAsync(uint64_t address,uint32_t offset,uint32_t bytes) {
        AscendC::GlobalTensor<uint8_t> target;
        target.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),bytes);
        // stop在正文发布前仍可在途，不能和同步Publish的FetchEventID共用同一个S_MTE3。
        stopEvent_=GetTPipePtr()->AllocEventID<AscendC::HardEvent::S_MTE3>();
        AscendC::SetFlag<AscendC::HardEvent::S_MTE3>(stopEvent_);
        AscendC::WaitFlag<AscendC::HardEvent::S_MTE3>(stopEvent_);
        AscendC::DataCopyPad(target,scratch_[offset],AscendC::DataCopyExtParams{1U,bytes,0U,0U,0U});
    }
    __aicore__ inline void Publish(uint64_t address,uint32_t offset,uint32_t bytes) {
        ContextIO::Publish(address,offset,bytes);
        // 正文的MTE3_S已确认stop等待被消费，此后才归还编号供入口/DBR发布复用。
        if(stopEvent_>=0) {
            GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::S_MTE3>(stopEvent_);
            stopEvent_=-1;
        }
    }

    // 输入标量元数据只收集一次；WQE清零、全部字段的端序转换与离散写入均跨WQE向量执行。
    template <class Task>
    __aicore__ inline void EncodeTasks(const TileXRRDMADeviceView& view,
        const Task* tasks, uint32_t count, const TileXRRDMADeviceSge* sges,
        const uint32_t* bytes, uint64_t firstSq, uint64_t firstWr, uint32_t blocks)
    {
        uint32_t sgeCount = 0U;
        for (uint32_t t = 0U; t < count; ++t) { sgeCount += tasks[t].numSge; }
        // 各列32B对齐；仅处理本次实际长度，避免小列表付出最大容量的向量工作量。
        const uint32_t hn = (count + 7U) & ~7U, sn = (sgeCount + 7U) & ~7U;
        const uint32_t words = 4U * (hn + sn);
        const auto values = scratch_[kPipelineSgeScratchBytes].ReinterpretCast<uint32_t>();
        const auto temp = values[kTaskValueWords];
        const auto headerOffsets = temp[kTaskValueWords];
        const auto sgeOffsets = headerOffsets[kTaskHeaderLanes];
        const auto wire = scratch_[kPipelineWqeOffset].ReinterpretCast<uint32_t>();
        RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>();
        AscendC::Duplicate(values, uint32_t(0), words);
        AscendC::Duplicate(wire, uint32_t(0), blocks * kEntryBytes / 4U);
        RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
        uint32_t block = 0U, entry = 0U;
        for (uint32_t t = 0U; t < count; ++t) {
            const auto& task = tasks[t];
            const uint32_t base = block * kEntryBytes;
            const bool last = t + 1U == count;
            const uint32_t owner = 0x40U | (((firstSq + block) & view.queue.sqDepth) ? 0x80U : 0U);
            const uint32_t ssn = (task.numSge * 2U) | (uint32_t((firstWr + t) & 3U) << 12U);
            const uint64_t remote = view.remoteAddress + task.remoteOffset;
            headerOffsets.SetValue(t, base);
            values.SetValue(t, (owner << 24U) | ((last ? 0xA4U : 0x24U) << 16U) | ssn);
            values.SetValue(hn + t, uint32_t(remote >> 32U));
            values.SetValue(2U * hn + t, uint32_t(remote));
            values.SetValue(3U * hn + t, bytes[t]);
            for (uint32_t i = 0U; i < task.numSge; ++i, ++entry) {
                const auto& sge = sges[task.firstSge + i];
                const uint64_t local = view.localAddress + sge.localOffset;
                sgeOffsets.SetValue(entry, base + 48U + i * 16U);
                values.SetValue(4U * hn + entry, uint32_t(local >> 32U));
                values.SetValue(4U * hn + sn + entry, uint32_t(local));
                values.SetValue(4U * hn + 2U * sn + entry, sge.bytes);
                values.SetValue(4U * hn + 3U * sn + entry,
                    (view.localKey & 0x7FFFFFFFU) | (i + 1U == task.numSge ? 0x80000000U : 0U));
            }
            block += WqeBlocks(task.numSge);
        }
        FinishEncoding(view,count,sgeCount,blocks-WqeBlocks(tasks[count-1U].numSge));
    }

    // 两种字段生成器共享wire转换/Scatter与尾部completion控制，输入列均为native endian。
    __aicore__ inline void FinishEncoding(const TileXRRDMADeviceView& view,uint32_t count,uint32_t sgeCount,uint32_t lastBlock) {
        const uint32_t hn=(count+7U)&~7U,sn=(sgeCount+7U)&~7U,words=4U*(hn+sn);
        const auto values=scratch_[kPipelineSgeScratchBytes].ReinterpretCast<uint32_t>();
        const auto temp=values[kTaskValueWords];
        const auto headerOffsets=temp[kTaskValueWords];
        const auto sgeOffsets=headerOffsets[kTaskHeaderLanes];
        const auto offsets=sgeOffsets[kTaskSgeLanes];
        const auto constants=offsets[kTaskSgeLanes];
        const auto wire=scratch_[kPipelineWqeOffset].ReinterpretCast<uint32_t>();
        RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>();
        // 先交换每半字的两字节，再交换32位字的两个半字；原地源在对应读取完成后才覆盖。
        const auto halves = values.ReinterpretCast<uint16_t>(), tmpHalves = temp.ReinterpretCast<uint16_t>();
        AscendC::ShiftLeft(tmpHalves, halves, uint16_t(8), words * 2U);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::ShiftRight(halves, halves, uint16_t(8), words * 2U);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::Or(halves, halves, tmpHalves, words * 2U);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::ShiftLeft(temp, values, uint32_t(16), words);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::ShiftRight(values, values, uint32_t(16), words);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::Or(halves, halves, tmpHalves, words * 2U);
        AscendC::PipeBarrier<PIPE_V>();
        ScatterField(wire, values, headerOffsets, offsets, 0U, count);
        ScatterField(wire, values[hn], headerOffsets, offsets, 32U, count);
        ScatterField(wire, values[2U * hn], headerOffsets, offsets, 36U, count);
        ScatterField(wire, values[3U * hn], headerOffsets, offsets, 20U, count);
        for (uint32_t field = 0U; field < 4U; ++field) {
            ScatterField(wire, values[4U * hn + field * sn], sgeOffsets, offsets, field * 4U, sgeCount);
        }
        // 固定头字段广播至全部WQE；仅末条的completion位不同。
        ConstantField(wire, constants, headerOffsets, offsets, 4U, 0x10000000U, count);
        ConstantField(wire, constants, headerOffsets, offsets, 16U, 0x04000000U, count);
        ConstantField(wire, constants, headerOffsets, offsets, 40U, view.remoteKey, count);
        ConstantField(wire, constants, headerOffsets, offsets, 44U, view.localKey & 0xFFFFFF00U, count);
        // 末条CQE控制字是唯一例外，等向量写入完成后由Scalar覆盖，随后Publish的S_MTE3生效。
        RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
        wire.SetValue(lastBlock * kEntryBytes / 4U + 4U,
            BigEndianWord(0x24000000U));
    }
private:
    __aicore__ inline void ScatterField(const AscendC::LocalTensor<uint32_t>& wire,
        const AscendC::LocalTensor<uint32_t>& values, const AscendC::LocalTensor<uint32_t>& bases,
        const AscendC::LocalTensor<uint32_t>& offsets, uint32_t field, uint32_t count)
    {
        AscendC::Adds(offsets.ReinterpretCast<int32_t>(), bases.ReinterpretCast<int32_t>(), int32_t(field), count);
        AscendC::PipeBarrier<PIPE_V>();
        AscendC::Scatter(wire, values, offsets, 0U, count);
        AscendC::PipeBarrier<PIPE_V>();
    }
    __aicore__ inline void ConstantField(const AscendC::LocalTensor<uint32_t>& wire,
        const AscendC::LocalTensor<uint32_t>& constants, const AscendC::LocalTensor<uint32_t>& bases,
        const AscendC::LocalTensor<uint32_t>& offsets, uint32_t field, uint32_t value, uint32_t count)
    {
        AscendC::Duplicate(constants, BigEndianWord(value), count);
        AscendC::PipeBarrier<PIPE_V>();
        ScatterField(wire, constants, bases, offsets, field, count);
    }
    AscendC::LocalTensor<uint8_t> scratch_;
    int32_t stopEvent_=-1;
};
#endif
} // namespace RdmaWire
} // namespace TileXR
#endif
