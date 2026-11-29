/* Copyright (c) 2026 UBX contributors. Licensed under the Apache License, Version 2.0. */
/*
 * 功能：扩展 TileXR RDMAWrite，按离散任务列表发布不同 SGE 布局的 WQE。
 * 调用关系：发送 AIV 调用 RDMAWriteTasks；使用本阶段整表向量编码，复用 TileXR 的 MTE3 发布、doorbell 和 RDMAWait。
 * 生命周期：每个 QP 由一个 AIV 独占；显式 context 跨提交/等待存活，退出前 Save；源数据/MR 保留至 RDMAWait 成功。
 * Purpose: Extend TileXR RDMAWrite with heterogeneous per-WQE SGE lists.
 * Calls: Sender AIVs use RDMAWriteTasks; This stage encodes vectors; TileXR supplies publication, doorbells and waits.
 * Lifetime: One AIV owns a QP; explicit contexts survive submit/wait and require Save; payload/MRs survive completion.
 */
#ifndef UBX_TILEXR_RDMA_WRITE_TASKS_H
#define UBX_TILEXR_RDMA_WRITE_TASKS_H

#include "tilexr_rdma_task_encoder.h"

namespace TileXR {

// 一条任务生成一条 WQE；firstSge 是共享 SGE 数组的下标，地址/长度由各 SGE 独立指定。
struct RDMAWriteTask {
    uint64_t remoteOffset;
    uint32_t firstSge;
    uint32_t numSge;
};
static_assert(sizeof(RDMAWriteTask) == 16U, "task descriptor size");

// 通用入口用 maxInFlight 限制单批任务数；累计在途容量由调用方及显式 Wait 保证。
struct RDMAWriteTaskOptions {
    uint32_t maxInFlight = 128U;
    uint32_t maxPolls = 1000000U;
};

namespace RdmaWire {

// 与现有 pipeline 的单 CQ batch 容量一致；BS<=128、每 server 四个 QP 时每 QP 只处理完整表均分后的任务。
constexpr uint32_t kWriteTaskMax = kPipelineBatchMax;

// 保留本阶段诊断事件编号；生产空 trace 会在编译时消除，不依赖上游已移除的 observer API。
enum class TaskPipelineEvent : uint32_t {
    Validated = 100, BackpressureBegin, BackpressureEnd, ReserveBegin, StopPublished,
    EncodeBegin, EncodeEnd, PublishEnd, DoorbellBegin, DoorbellEnd,
    PollBegin, PollEnd, RetireEnd, PollSummary, BatchSummary, MetadataBegin, MetadataEnd,
    // 细分窗口不改变已有事件编号；issue只度量下发，完成等待单独计入readback/drain。
    MetadataCheckBegin = 1200, MetadataCheckEnd,
    MetadataGatherBegin, MetadataGatherEnd, MetadataScanBegin, MetadataScanEnd,
    MetadataReadbackBegin, MetadataReadbackEnd,
    EncodeSetupBegin, EncodeSetupEnd, WireZeroBegin, WireZeroEnd,
    RegisterIssueBegin, RegisterIssueEnd, EncodeDrainBegin, EncodeDrainEnd,
    QueueStateBegin, QueueStateEnd, PendingBegin, PendingEnd,
    StopPrepareBegin, StopPrepareEnd, StopPublishBegin, StopPublishEnd,
    BodyPublishBegin, BodyPublishEnd, HeadPublishBegin, HeadPublishEnd,
    DbrPublishBegin, DbrPublishEnd
};
struct NullTaskTrace {
    __aicore__ inline void Mark(TaskPipelineEvent) {}
    __aicore__ inline void Mark(uint32_t,uint32_t,uint32_t,uint32_t) {}
};

// 调用方保证 QP 可提交且 SQ/CQ/pending 容量充足；此处只提交，CQ 回收由显式 Wait 完成。
template <typename Batch, typename IO, typename Trace>
__aicore__ inline uint32_t PutPreparedTasks(const TileXRRDMADeviceView& view,
    uint32_t taskCount, uint64_t totalBlocks, const Batch& batch,
    const RDMAWriteTaskOptions&, IO& io, Trace& trace)
{
    if (taskCount == 0U) return TILEXR_RDMA_DEVICE_SUCCESS;
    // 每 QP 的独占 AIV 从 UB 状态续接序号，保留 pending 供轮末 Wait 消费。
    trace.Mark(TaskPipelineEvent::QueueStateBegin);
    auto state = io.LoadState();
    trace.Mark(TaskPipelineEvent::QueueStateEnd);
    const auto& queue = view.queue;
    const uint64_t firstWr = state.reserved[1];
    trace.Mark(TaskPipelineEvent::Validated);
    // V3 状态头只记录 FIFO 序号和在途 WR 数，pending 项写入 context 的独立 UB 区。
    state.reserved[0] = kPipelineStateTag;
    trace.Mark(TaskPipelineEvent::PendingBegin);
    io.StorePending(queue.pendingBatches + (state.reserved[2] % queue.pendingCapacity) * sizeof(uint64_t),
        PendingBatch(state.producer + totalBlocks, firstWr + taskCount - 1U, taskCount));
    ++state.reserved[2];
    state.reserved[3] += taskCount;
    trace.Mark(TaskPipelineEvent::PendingEnd);

    // 整表只预留一个pending、发布一次终止项、仅尾WQE请求CQE。
    const uint64_t firstSq = state.producer;
    trace.Mark(TaskPipelineEvent::ReserveBegin);
    trace.Mark(TaskPipelineEvent::StopPrepareBegin);
    state.producer += totalBlocks;
    state.reserved[1] = firstWr + taskCount;
    io.StoreState(state);
    EncodeStop(io, state.producer, queue.sqDepth);
    trace.Mark(TaskPipelineEvent::StopPrepareEnd);
    trace.Mark(TaskPipelineEvent::StopPublishBegin);
    // 多BB的正文发布会排空stop，可与Vector编码重叠；单BB没有正文，先完成stop再发布入口。
    if (totalBlocks > 1U) {
        io.PublishAsync(queue.sq + state.producer * kEntryBytes, kStopOffset, kEntryBytes);
    } else {
        io.Publish(queue.sq + state.producer * kEntryBytes, kStopOffset, kEntryBytes);
    }
    trace.Mark(TaskPipelineEvent::StopPublishEnd);
    trace.Mark(TaskPipelineEvent::StopPublished);
    trace.Mark(TaskPipelineEvent::EncodeBegin);
    batch.Encode(io, view, firstSq, firstWr, trace);
    trace.Mark(TaskPipelineEvent::EncodeEnd);
    // NIC可能预取旧stop；整表主体一次MTE3，入口64B最后提交，不能依赖大DMA原子可见。
    if (totalBlocks > 1U) {
        trace.Mark(TaskPipelineEvent::BodyPublishBegin);
        io.Publish(queue.sq + (firstSq + 1U) * kEntryBytes,
            kPipelineWqeOffset + kEntryBytes, uint32_t(totalBlocks - 1U) * kEntryBytes);
        trace.Mark(TaskPipelineEvent::BodyPublishEnd);
    }
    trace.Mark(TaskPipelineEvent::HeadPublishBegin);
    io.Publish(queue.sq + firstSq * kEntryBytes, kPipelineWqeOffset, kEntryBytes);
    trace.Mark(TaskPipelineEvent::HeadPublishEnd);
    if (queue.dbMode == TILEXR_RDMA_DB_SOFT) {
        trace.Mark(TaskPipelineEvent::DbrPublishBegin);
        StoreBe(io, kRecordOffset, uint32_t(state.producer), 4U);
        io.Publish(queue.sqDbr, kRecordOffset, 4U);
        trace.Mark(TaskPipelineEvent::DbrPublishEnd);
    }
    trace.Mark(TaskPipelineEvent::PublishEnd);
    trace.Mark(TaskPipelineEvent::DoorbellBegin);
    io.Ring(SqDbAddress(queue, state.producer), SqDbValue(queue.sqDbValue, state.producer));
    trace.Mark(TaskPipelineEvent::DoorbellEnd);
    return TILEXR_RDMA_DEVICE_SUCCESS;
}
// 通用task API保留任意SGE布局；dispatch固定布局绕过这层描述符和长度遍历。
struct DescriptorBatch {
    const RDMAWriteTask* tasks;
    uint32_t count;
    const TileXRRDMADeviceSge* sges;
    const uint32_t* bytes;
    uint32_t blocks;
    template<class IO,class Trace>
    __aicore__ inline void Encode(IO& io, const TileXRRDMADeviceView& view,
        uint64_t firstSq, uint64_t firstWr, Trace&) const {
        io.EncodeTasks(view,tasks,count,sges,bytes,firstSq,firstWr,blocks);
    }
};

template <typename IO, typename Trace>
__aicore__ inline uint32_t PutWriteTasks(const TileXRRDMADeviceView& view,
    const RDMAWriteTask* tasks, uint32_t taskCount,
    const TileXRRDMADeviceSge* sges, uint32_t sgeCount,
    const RDMAWriteTaskOptions& options, IO& io, Trace& trace)
{
    // Debug 在任何发布前校验完整列表；Release 只保留容量保护和构造 WQE 所需的长度计算。
#if TILEXR_RDMA_DEBUG
    const uint32_t result = ValidatePipelineView(view);
    if (result != 0U) { return result; }
    if (options.maxPolls == 0U) { return TILEXR_RDMA_DEVICE_INVALID; }
#endif
    // 整表不拆批；保留真实队列/编码工作区容量保护，非法参数范围检查仅 Debug 执行。
    if (options.maxInFlight == 0U || taskCount > kWriteTaskMax) {
        return TILEXR_RDMA_DEVICE_INVALID;
    }
    if (taskCount == 0U) { return TILEXR_RDMA_DEVICE_SUCCESS; }
    if (taskCount > options.maxInFlight || taskCount > view.queue.maxSendWr ||
        view.queue.pendingCapacity == 0U) { return TILEXR_RDMA_DEVICE_INVALID; }
#if TILEXR_RDMA_DEBUG
    if (tasks == nullptr || sges == nullptr) { return TILEXR_RDMA_DEVICE_INVALID; }
#else
    (void)sgeCount;
#endif
    uint32_t totalBytes[kWriteTaskMax];
    uint64_t totalBlocks = 0U;
    for (uint32_t t = 0U; t < taskCount; ++t) {
        const auto& task = tasks[t];
#if TILEXR_RDMA_DEBUG
        if (task.numSge == 0U || task.numSge > TILEXR_RDMA_DEVICE_MAX_SGE ||
            task.firstSge > sgeCount || task.numSge > sgeCount - task.firstSge) {
            return TILEXR_RDMA_DEVICE_INVALID;
        }
        if (task.numSge > view.queue.maxSendSge) { return TILEXR_RDMA_DEVICE_UNSUPPORTED; }
#endif
        uint64_t bytes = 0U;
        for (uint32_t i = 0U; i < task.numSge; ++i) {
            const auto& sge = sges[task.firstSge + i];
#if TILEXR_RDMA_DEBUG
            if (sge.reserved != 0U || sge.bytes == 0U || sge.bytes >= 0x80000000U ||
                !BatchFits(view.localBytes, sge.localOffset, sge.bytes, 0U, 1U)) {
                return TILEXR_RDMA_DEVICE_INVALID;
            }
#endif
            bytes += sge.bytes;
        }
#if TILEXR_RDMA_DEBUG
        if (bytes >= 0x80000000ULL ||
            !BatchFits(view.remoteBytes, task.remoteOffset, uint32_t(bytes), 0U, 1U)) {
            return TILEXR_RDMA_DEVICE_INVALID;
        }
#endif
        totalBytes[t] = uint32_t(bytes);
        totalBlocks += WqeBlocks(task.numSge);
    }

    const DescriptorBatch batch{tasks, taskCount, sges, totalBytes, uint32_t(totalBlocks)};
    return PutPreparedTasks(view,taskCount,totalBlocks,batch,options,io,trace);
}
} // namespace RdmaWire

// 显式 context 入口：仅使用工作 scratch，不读写 GM 软件状态；调用前 Restore，调用者退出前 Save。
// Release 的调用方保证描述符、SGE/MR 范围、context 身份、scratch 大小及对齐合法。
__aicore__ inline uint32_t RDMAWriteTasks(const __gm__ TileXRRDMADeviceView* deviceView,
    const RDMAWriteTask* tasks, uint32_t taskCount,
    const TileXRRDMADeviceSge* sges, uint32_t sgeCount,
    const RDMAWriteTaskOptions& options, const AscendC::LocalTensor<uint8_t>& scratch,
    RDMAWriteContext& context)
{
#if defined(__NPU_ARCH__) && (__NPU_ARCH__ == 3510)
#if TILEXR_RDMA_DEBUG
    if (deviceView == nullptr || !context.Loaded() || !context.Matches(deviceView) ||
        scratch.GetSize() < RdmaWire::kWriteTaskScratchBytes ||
        (static_cast<uint64_t>(scratch.GetPhyAddr()) & (TILEXR_RDMA_DEVICE_SCRATCH_ALIGNMENT - 1U)) != 0U) {
        return TILEXR_RDMA_DEVICE_INVALID;
    }
#else
    (void)deviceView;
#endif
    RdmaWire::TaskQueueIO io(context, scratch);
    RdmaWire::NullTaskTrace trace;
    return RdmaWire::PutWriteTasks(context.View(), tasks, taskCount, sges, sgeCount, options, io, trace);
#else
    (void)deviceView; (void)tasks; (void)taskCount; (void)sges; (void)sgeCount; (void)options; (void)scratch; (void)context;
    return TILEXR_RDMA_DEVICE_UNSUPPORTED;
#endif
}

// 兼容入口额外借用 scratch 后缀作为临时 context；原调用签名保持不变，UB 大小按实际 FIFO 容量计算。
__aicore__ constexpr uint32_t RDMAWriteTasksScratchBytes(
    uint32_t pendingCapacity = TILEXR_RDMA_DEVICE_DEFAULT_MAX_IN_FLIGHT)
{
    const uint32_t contextBytes = RDMAWriteContextBytes(pendingCapacity);
    return contextBytes != 0U && contextBytes <= UINT32_MAX - RdmaWire::kWriteTaskScratchBytes ?
        RdmaWire::kWriteTaskScratchBytes + contextBytes : 0U;
}

__aicore__ inline uint32_t RDMAWriteTasks(const __gm__ TileXRRDMADeviceView* deviceView,
    const RDMAWriteTask* tasks, uint32_t taskCount,
    const TileXRRDMADeviceSge* sges, uint32_t sgeCount,
    const RDMAWriteTaskOptions& options, const AscendC::LocalTensor<uint8_t>& scratch)
{
#if defined(__NPU_ARCH__) && (__NPU_ARCH__ == 3510)
#if TILEXR_RDMA_DEBUG
    if (deviceView == nullptr || (reinterpret_cast<uint64_t>(deviceView) & 7U) != 0U ||
        !RdmaWire::Span(reinterpret_cast<uint64_t>(deviceView), sizeof(TileXRRDMADeviceView)) ||
        scratch.GetSize() < RdmaWire::kWriteTaskScratchBytes ||
        (static_cast<uint64_t>(scratch.GetPhyAddr()) & 31U) != 0U) { return TILEXR_RDMA_DEVICE_INVALID; }
#endif
    RDMAWriteContext context(scratch[RdmaWire::kWriteTaskScratchBytes]);
    const uint32_t restored = context.Restore(deviceView);
    if (restored != 0U) { return restored; }
    const uint32_t result = RDMAWriteTasks(deviceView, tasks, taskCount, sges, sgeCount, options, scratch, context);
    // 保存不等待完成；发生提交错误仍保留 poisoned/pending，不能据此释放 payload/MR。
    const uint32_t saved = context.Save();
    return result != 0U ? result : saved;
#else
    (void)deviceView; (void)tasks; (void)taskCount; (void)sges; (void)sgeCount; (void)options; (void)scratch;
    return TILEXR_RDMA_DEVICE_UNSUPPORTED;
#endif
}
} // namespace TileXR
#endif
