/* 完整 Dispatch 设备实现：包含跨服务器发送、本地发送、中转、接收及统一入口。
 * 8 个机内发送核发完后复用本核 UB 参与中转；全核排空汇合后由 AIV0 推进 epoch。
 * 固定EP32两服务器拓扑；前4个中转核各经独占QP发送紧凑路由，轮末回收CQE并保存状态。
 * 文件内按依赖顺序定义适配器和辅助入口，完整业务入口为 ubx_dispatch。 */
#include "ubx/dispatch_launch.h"

// 跨服务器发送：每个 AIV 独占 QP，发布 WQE 后等待 CQ 完成。
/* 功能：16 核 server 间发送，规划、向量 WQE 编码和 RDMA context 留在各自 UB。
 * 调用关系：dispatch/profile 入口调用 Send；TileXR V3 context 在规划期预取、提交前恢复，等待后保存，错误状态也保存。
 * 所有权：每核独占 QP；第一跳交付3776 B紧凑槽位，MR/payload 在完成前不复用。
 * Purpose: Plan and vector-encode first-hop sends on 16 AIVs with UB RDMA contexts.
 * Calls: Dispatch/profile entries call Send, which restores, submits, waits and saves TileXR V3 state.
 * Ownership: One AIV per QP; keep payload/MRs live through completion. */
#include "kernel_operator.h"
#include "ubx/sender_plan.h"
#include "ubx/vector_sender_plan.h"
#include "ubx/sender_profile.h"
#include "tilexr_rdma_write_tasks.h"
#include "ubx/compact_wqe.h"
#ifdef UBX_DEEPEP_RDMA
#include "ubx/deepep_rdma.h"
using DispatchRdmaContext = ubx::DispatchRdmaContext;
#else
using DispatchRdmaContext = TileXR::RDMAWriteContext;
#endif
#include "ubx/vector_epoch.h"
namespace {
constexpr uint32_t kRouteBytes = ubx::kFullRouteBytes;
constexpr uint32_t kMaskOffset = kRouteBytes;
constexpr uint32_t kTaskOffset = kMaskOffset + ubx::kVectorPlanBytes;
constexpr uint32_t kControlOffset = kTaskOffset + ubx::kMaxTasks * sizeof(ubx::SendTask);
constexpr uint32_t kRdmaOffset = kControlOffset + 32U;
constexpr uint32_t kRdmaContextOffset = kRdmaOffset + TileXR::RdmaWire::kWriteTaskScratchBytes;
// 固定 provider 的 SQ/CQ 目标深度为8192，pending 不超过8191项；不能用默认4096在途窗口代替容量。
// 预留对齐后的完整 context，Restore 按实际容量检查；工作区与 context 不重叠。
constexpr uint32_t kRdmaPendingCapacity = 8192U;
constexpr uint32_t kRdmaContextBytes = TileXR::RDMAWriteContextBytes(kRdmaPendingCapacity);
constexpr uint32_t kWorkspaceBytes = kRdmaContextOffset + kRdmaContextBytes;
static_assert(kWorkspaceBytes + ubx::profile::kEventCapacity * ubx::profile::kEventBytes + ubx::kVectorEpochBytes <= 248U * 1024U,
    "remote sender profile UB budget");

// 仅搬运；调用方按真实UB读写者建立依赖，不能为每条MTE重复发送尚未消费的Scalar事件。
__aicore__ inline void CopyInGm(uint64_t address, const AscendC::LocalTensor<uint8_t>& ub, uint32_t bytes, bool zeroPad=false) {
    AscendC::GlobalTensor<uint8_t> gm;
    gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
    AscendC::DataCopyPad(ub, gm, AscendC::DataCopyExtParams{1U, bytes, 0U, 0U, 0U},
        AscendC::DataCopyPadExtParams<uint8_t>{zeroPad, 0U,
            static_cast<uint8_t>(zeroPad ? (32U-bytes%32U)%32U : 0U), 0U});
}
__aicore__ inline void ReadGm(uint64_t address, const AscendC::LocalTensor<uint8_t>& ub, uint32_t bytes, bool zeroPad=false) {
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_MTE2>();
    CopyInGm(address,ub,bytes,zeroPad);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_S>();
}
__aicore__ inline void ReadGmVector(uint64_t address, const AscendC::LocalTensor<uint8_t>& ub, uint32_t bytes) {
    // 目标UB的旧Vector使用由调用方V_MTE2保护；不存在Scalar写入待发布的数据。
    CopyInGm(address,ub,bytes);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
}
__aicore__ inline void CopyOutGm(uint64_t address, const AscendC::LocalTensor<uint8_t>& ub, uint32_t bytes) {
    AscendC::GlobalTensor<uint8_t> gm;
    gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
    AscendC::DataCopyPad(gm, ub, AscendC::DataCopyExtParams{1U, bytes, 0U, 0U, 0U});
}
__aicore__ inline void WriteGm(uint64_t address, const AscendC::LocalTensor<uint8_t>& ub, uint32_t bytes) {
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_MTE3>();
    CopyOutGm(address,ub,bytes);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
}
// 诊断沿用原事件编号。拦截 CQ 读取/回收边界，生产空 trace 消除所有打点。
// PollEnd 在最后一次 CQ 快照解码后、CQ consumer 发布前记录；RetireEnd 在 UB state 更新后记录。
#ifdef UBX_DEEPEP_RDMA
template <class Trace> using SenderTaskIO = ubx::DispatchRdmaIo<Trace>;
#else
template <class Trace>
class SenderTaskIO : public TileXR::RdmaWire::TaskQueueIO {
public:
    __aicore__ inline SenderTaskIO(DispatchRdmaContext& context,
        const AscendC::LocalTensor<uint8_t>& scratch, Trace& trace)
        : TaskQueueIO(context, scratch), trace_(trace) {}
    __aicore__ inline void ReadCqe(uint64_t address) {
        if (!retiring_) {
            retiring_ = polling_ = true;
            trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::PollBegin);
        }
        ++polls_;
        TaskQueueIO::ReadCqe(address);
    }
    __aicore__ inline void Publish(uint64_t address, uint32_t offset, uint32_t bytes) {
        EndPoll();
        TaskQueueIO::Publish(address, offset, bytes);
    }
    __aicore__ inline void StoreState(const TileXRRDMADeviceState& state) {
        EndPoll();
        TaskQueueIO::StoreState(state);
        if (retiring_) {
            trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::RetireEnd);
            retiring_ = false;
        }
    }
private:
    __aicore__ inline void EndPoll() {
        if (polling_) {
            trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::PollEnd);
            // 每次汇合只写一条计数事件，不在每个poll中写UB时间戳；空trace可消除此计数。
            trace_.Mark(uint32_t(TileXR::RdmaWire::TaskPipelineEvent::PollSummary),
                polls_&0xffffU,(polls_>>16U)&0xffU,polls_>>24U);
            polls_=0U;
            polling_ = false;
        }
    }
    Trace& trace_;
    bool retiring_ = false, polling_ = false;
    uint32_t polls_=0U;
};

// 固定格式队列只等待CQ就绪并推进FIFO，不处理错误CQE、旧格式或轮询预算。
template<class IO>
__aicore__ inline void WaitSubmittedTasks(const TileXRRDMADeviceView& view,IO& io) {
    using namespace TileXR::RdmaWire;
    auto state=io.LoadState();
    const auto& q=view.queue;
    while(state.cqConsumer!=state.reserved[2]) {
        const uint64_t pending=io.LoadPending(q.pendingBatches+
            (state.cqConsumer%q.pendingCapacity)*sizeof(uint64_t));
        uint32_t owner,opcode;
        do {
            io.ReadCqe(q.cq+state.cqConsumer*kEntryBytes);
            owner=io.GetWord(kCqeOffset)>>31;
            opcode=io.GetWord(kCqeOffset+4U)>>27;
        } while(owner!=uint32_t((state.cqConsumer&q.cqDepth)!=0U) || opcode==31U);
        state.completed=uint32_t(pending);
        ++state.cqConsumer;
        state.reserved[3]-=pending>>48;
        io.SetWord(kRecordOffset,BigEndianWord(uint32_t(state.cqConsumer&0xFFFFFFU)));
        io.Publish(q.cqDbr,kRecordOffset,4U);
        io.StoreState(state);
    }
}
#endif
struct NoLocalReceive {
    __aicore__ inline uint32_t operator()() const { return 0U; }
};
// 发送完成等待使用独占CQ scratch，直到回收和Save完成。
template<class Trace>
__aicore__ inline void FinishSubmission(DispatchRdmaContext& context,
    const AscendC::LocalTensor<uint8_t>& cqScratch,Trace& trace) {
    SenderTaskIO<Trace> io(context,cqScratch,trace);
    trace.Mark(ubx::profile::WaitBegin);
#ifdef UBX_DEEPEP_RDMA
    io.quiet();
#else
    WaitSubmittedTasks(context.View(),io);
#endif
    trace.Mark(ubx::profile::WaitEnd);
    context.Save();
}
template<class Submitter,class Trace>
__aicore__ inline uint32_t SubmitRestoredAndWait(DispatchRdmaContext& context,
    Submitter& submitter,const AscendC::LocalTensor<uint8_t>& workspace,Trace& trace) {
    SenderTaskIO<Trace> io(context,workspace[kRdmaOffset],trace);
    submitter.Post(context.View(),io,trace);
    trace.Mark(ubx::profile::SubmitEnd);
    FinishSubmission(context,workspace[kRdmaOffset],trace);
    return TILEXR_RDMA_DEVICE_SUCCESS;
}
// 通用描述符入口保留同步Restore；完整dispatch复用同一提交/保存逻辑，不重复恢复。
template<class Submitter,class Trace>
__aicore__ inline uint32_t SubmitAndWaitBatch(const __gm__ TileXRRDMADeviceView* deviceView,
    Submitter& submitter,const AscendC::LocalTensor<uint8_t>& workspace,Trace& trace) {
    DispatchRdmaContext context(workspace[kRdmaContextOffset]);
    trace.Mark(ubx::profile::SubmitBegin);
    context.Restore(deviceView);
    return SubmitRestoredAndWait(context,submitter,workspace,trace);
}
struct DescriptorSubmission {
    const TileXR::RDMAWriteTask* tasks;uint32_t taskCount;
    const TileXRRDMADeviceSge* sges;uint32_t sgeCount;
    template<class IO,class Trace>
    __aicore__ inline uint32_t Post(const TileXRRDMADeviceView& view,IO& io,Trace& trace) {
        return TileXR::RdmaWire::PutWriteTasks(view,tasks,taskCount,sges,sgeCount,
            TileXR::RDMAWriteTaskOptions{},io,trace);
    }
};
template<class Trace>
__aicore__ inline uint32_t SubmitAndWait(const __gm__ TileXRRDMADeviceView* deviceView,
    const TileXR::RDMAWriteTask* tasks,uint32_t taskCount,const TileXRRDMADeviceSge* sges,uint32_t sgeCount,
    const AscendC::LocalTensor<uint8_t>& workspace,Trace& trace) {
    DescriptorSubmission batch{tasks,taskCount,sges,sgeCount};
    return SubmitAndWaitBatch(deviceView,batch,workspace,trace);
}
// 16个发送核向另一台server独立规划，再按逻辑包数均分，各核独占QP。
template<class Trace,class Receive=NoLocalReceive>
__aicore__ inline uint32_t Send(const ubx::SenderLaunchArgs& args, uint32_t core,
    const AscendC::LocalTensor<uint8_t>& workspace,Trace& trace,ubx::VectorEpoch* epoch=nullptr,
    Receive receive={},uint32_t contextOffset=kRdmaContextOffset,uint32_t cqOffset=kRdmaOffset)
{
    auto config = args.config;
    trace.Mark(ubx::profile::RouteBegin);
    // 与中转重建共用完整BS命中/配对语义，不按本核过滤后的token重新合包。
    // EP32输入只有本rank路由；QP规划不读取其他rank或server的路由。
    ReadGmVector(args.expertIds, workspace, config.bs * ubx::kTopK * 4U);
    trace.Mark(ubx::profile::RouteEnd);
    trace.Mark(ubx::profile::PlanBegin);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>();
    const uint32_t destination = ubx::RemoteServer(config.rank, 0U) * ubx::kRanksPerServer;
    const uint32_t group = core / ubx::kPayloadGroupSenders;
    ubx::CompareRouteMasks(config.bs, destination + group * ubx::kPayloadGroupRanks, ubx::kPayloadGroupRanks,
        workspace.ReinterpretCast<uint32_t>(), workspace[kMaskOffset]);
    const auto records = workspace[kTaskOffset].ReinterpretCast<uint32_t>();
    uint32_t taskCount = 0U;
    // Scalar恢复context时，Vector继续生成掩码；规划工作区与context不重叠。
    const auto* view=reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(args.qpViews)+core;
    DispatchRdmaContext context(workspace[contextOffset]);
    trace.Mark(ubx::profile::QpPrefetchBegin);
    context.BeginRestore(view);
    trace.Mark(ubx::profile::QpPrefetchEnd);
    ubx::PackFullMasks(config.bs, workspace[kMaskOffset], records, taskCount);
    // 空任务也先收完state读取，避免退出后MTE2仍写context UB。
    trace.Mark(ubx::profile::QpRestoreFinishBegin);
    context.FinishRestore();
    trace.Mark(ubx::profile::QpRestoreFinishEnd);
    trace.Mark(ubx::profile::PlanEnd);
    const auto owned = ubx::OwnedTasks(taskCount, core % ubx::kPayloadGroupSenders);
    if (owned.count == 0U) return receive();
    trace.Mark(ubx::profile::PrepareBegin);
    int32_t epochReady=-1;
    if(epoch) {
        // 每个发送核拥有MR内独立32 B模板；只准备一次，CQ完成前不再修改，避免多QP共享写源。
        config.layout.epochFlags+=uint64_t(core)*ubx::kFlagBytes;
        epoch->Copy(workspace[kControlOffset].ReinterpretCast<uint32_t>(),8U);
        // 模板搬出和后续wire编码可同时在途，模板独占事件编号直到提交/保存排空MTE3。
        epochReady=GetTPipePtr()->AllocEventID<AscendC::HardEvent::V_MTE3>();
        AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(epochReady);
        AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(epochReady);
        // 模板区与wire/stop互不重叠；后续SQ发布排空同时保证模板在doorbell前完成。
        CopyOutGm(context.View().localAddress+config.layout.epochFlags,workspace[kControlOffset],32U);
    }
    trace.Mark(ubx::profile::PrepareEnd);
    ubx::CompactWqeBatch batch(config,records,owned,workspace[kRdmaOffset]);
    // 整份UB合包记录直接进入固定格式编码，一次doorbell、只等尾CQE。
    trace.Mark(ubx::profile::SubmitBegin);
    SenderTaskIO<Trace> io(context,workspace[kRdmaOffset],trace);
    const uint32_t posted=batch.Post(context.View(),io,trace);
    trace.Mark(ubx::profile::SubmitEnd);
    if(epochReady>=0) GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::V_MTE3>(epochReady);
    const uint32_t received=receive();
    FinishSubmission(context,workspace[cqOffset],trace);
    return posted?posted:received;
}

} // namespace

// 本地发送：每核独占 UB 槽，MTE3 完成后才允许槽复用。
/* 功能：按本核任务表读取机内 token，并向目标 rank 提交搬运。 */
#include "ubx/local_sender_engine.h"
#include "ubx/vector_local_plan.h"
#include "ubx/vector_send_addresses.h"

namespace {
struct LocalSenderIo {
    AscendC::LocalTensor<uint8_t> workspace;
    AscendC::LocalTensor<uint8_t> tokens;
    ubx::VectorEpoch* epoch; // 每核用本轮 epoch 初始化发送槽。
    int32_t addressEvent=-1;
    int32_t reuse[ubx::kLocalBatchTokens]={},initReady[ubx::kLocalBatchTokens]={},loadReady[ubx::kLocalBatchTokens]={};
    uint32_t pending=0U;
    __aicore__ inline void BeginTokens() {
        for(uint32_t slot=0U;slot<ubx::kLocalBatchTokens;++slot) {
            reuse[slot]=GetTPipePtr()->AllocEventID<AscendC::HardEvent::MTE3_MTE2>();
            initReady[slot]=GetTPipePtr()->AllocEventID<AscendC::HardEvent::V_MTE2>();
            loadReady[slot]=GetTPipePtr()->AllocEventID<AscendC::HardEvent::MTE2_MTE3>();
        }
    }
    __aicore__ inline uint32_t PlanLocal(uint32_t bs, uint32_t rank, uint32_t core) {
        return ubx::BuildLocalTaskPlan(bs, rank, core, workspace);
    }
    __aicore__ inline void PlanAddresses(uint32_t count,uint32_t rank,uint32_t bs) {
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>();
        ubx::BuildLocalSendAddresses(workspace,count,rank,bs);
        // 地址计算后立即通知，不把后续token初始化纳入Scalar等待；空任务不发送事件。
        if(count!=0U) {
            addressEvent=GetTPipePtr()->AllocEventID<AscendC::HardEvent::V_S>();
            AscendC::SetFlag<AscendC::HardEvent::V_S>(addressEvent);
        }
    }
    __aicore__ inline void AddressesReady() {
        // 首次读取描述前消费通知，Scalar已确认完成后才归还独占编号。
        AscendC::WaitFlag<AscendC::HardEvent::V_S>(addressEvent);
        GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::V_S>(addressEvent);
    }
    __aicore__ inline void Acquire(uint32_t slot) {
        // 首次初始化后只由MTE2覆盖payload；本槽最后一份输出完成后才允许搬入。
        if(pending&(1U<<slot)) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(reuse[slot]);
            pending&=~(1U<<slot);
        }
    }
    __aicore__ inline void Record(uint32_t slot) {
        AscendC::SetFlag<AscendC::HardEvent::MTE3_MTE2>(reuse[slot]);pending|=1U<<slot;
    }
    __aicore__ inline void ReleaseTokenInitEvents() {
        for(uint32_t slot=0U;slot<ubx::kLocalBatchTokens;++slot)
            GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::V_MTE2>(initReady[slot]);
    }
    __aicore__ inline void FinishTokenLoads() {
        // 确认MTE2已消费全部初始化通知，腾出V_MTE2编号供路由轮询。
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_S>();
        ReleaseTokenInitEvents();
    }
    __aicore__ inline void FinishTokenWrites() {
        for(uint32_t slot=0U;slot<ubx::kLocalBatchTokens;++slot)
            if(pending&(1U<<slot)) AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(reuse[slot]);
        // MTE2消费完回执后，复用已被MTE3消费的通知0接回MTE3，不申请第9个同方向编号。
        AscendC::SetFlag<AscendC::HardEvent::MTE2_MTE3>(loadReady[0]);
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_MTE3>(loadReady[0]);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
        for(uint32_t slot=0U;slot<ubx::kLocalBatchTokens;++slot) {
            GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::MTE3_MTE2>(reuse[slot]);
            GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::MTE2_MTE3>(loadReady[slot]);
        }
    }
    __aicore__ inline uint32_t Load32(uint32_t offset) const {
        return workspace[offset].ReinterpretCast<uint32_t>().GetValue(0U);
    }
    __aicore__ inline uint64_t Load64(uint32_t offset) const {
        return workspace[offset].ReinterpretCast<uint64_t>().GetValue(0U);
    }
    __aicore__ inline void Store32(uint32_t offset, uint32_t value) {
        workspace[offset].ReinterpretCast<uint32_t>().SetValue(0U, value);
    }
    __aicore__ inline void Read(uint64_t address, uint32_t offset, uint32_t bytes) {
        ReadGm(address, workspace[offset], bytes);
    }
    __aicore__ inline void ReadVector(uint64_t address, uint32_t offset, uint32_t bytes) {
        ReadGmVector(address, workspace[offset], bytes);
    }
    __aicore__ inline void InitializeToken(uint32_t offset) {
        const auto token=tokens[offset-ubx::kLocalTokenOffset];
        // 每轮每槽只初始化一次：尾部96 B保持零、Flag保持本轮epoch；有效数据全部由MTE2覆盖。
        AscendC::Duplicate(token[ubx::kFlagOffset - ubx::kZeroPaddingBytes].ReinterpretCast<uint32_t>(),
            0U, ubx::kZeroPaddingBytes / 4U);
        for (uint32_t fragment = 0U; fragment < ubx::kLocalFragments; ++fragment) {
            ubx::CopyEpoch(token[ubx::LocalFragmentFlagOffset(fragment)].ReinterpretCast<uint32_t>(),
                ubx::kFlagBytes / 4U,UINT32_MAX,epoch);
        }
    }
    __aicore__ inline void TokenInitReady(uint32_t slot) {
        AscendC::SetFlag<AscendC::HardEvent::V_MTE2>(initReady[slot]);
        AscendC::WaitFlag<AscendC::HardEvent::V_MTE2>(initReady[slot]);
    }
    __aicore__ inline void ReadTokenBlocks(uint64_t address, uint32_t offset,
        uint16_t blocks, uint32_t bytes, uint32_t dstStride, uint8_t rightPadding) {
        AscendC::GlobalTensor<uint8_t> source;
        source.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), uint32_t(blocks) * bytes);
        // GM连续、UB步长单位32 B；padding仅写UB，不扩大GM读取范围，不在每条搬运后等待。
        AscendC::DataCopyPad(tokens[offset-ubx::kLocalTokenOffset], source,
            AscendC::DataCopyExtParams{blocks, bytes, 0U, dstStride, 0U},
            AscendC::DataCopyPadExtParams<uint8_t>{rightPadding != 0U, 0U, rightPadding, 0U});
    }
    __aicore__ inline void TokenLoaded(uint32_t slot) {
        AscendC::SetFlag<AscendC::HardEvent::MTE2_MTE3>(loadReady[slot]);
    }
    __aicore__ inline void WaitLoad(uint32_t slot) {
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_MTE3>(loadReady[slot]);
    }
    __aicore__ inline void Write(uint64_t address, uint32_t offset, uint32_t bytes) {
        WriteGm(address, workspace[offset], bytes);
    }
    template <class Trace>
    __aicore__ inline void Issue(uint64_t address, uint32_t offset, uint32_t bytes,
        Trace&, uint32_t, uint32_t, uint32_t) {
        AscendC::GlobalTensor<uint8_t> target;
        target.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
        // payload只由Vector/MTE2写入，逐槽MTE2_MTE3已保护源，不逐片重发S_MTE3。
        // 引擎统一记录地址计算及本次提交；不再为不存在的逐片同步产生空窗口。
        AscendC::DataCopyPad(target, tokens[offset-ubx::kLocalTokenOffset], AscendC::DataCopyExtParams{1U, bytes, 0U, 0U, 0U});
    }
};

} // namespace

// 完整入口在各核独占的 UB 中记录事件，业务结束后写回。
namespace {
struct DeviceSenderProfile {
    ubx::SenderProfileRecord* record;
    AscendC::LocalTensor<uint64_t> events;
    bool detail;
    uint32_t capacity = ubx::profile::kEventCapacity;
    bool relayWatchDetail = true;
    __aicore__ inline uint64_t Now() const { return AscendC::GetSystemCycle(); }
    __aicore__ inline void Add(ubx::ProfileStage stage, uint64_t start) {
        record->ticks[stage] += Now() - start;
    }
    __aicore__ inline void Point(ubx::ProfilePoint point, uint64_t timestamp) {
        record->points[point] = timestamp;
    }
    __aicore__ inline void MarkAt(uint64_t timestamp, uint32_t event, uint32_t token = 0U, uint32_t route = 0U, uint32_t fragment = 0U) {
        if (event >= 200U && event < 1000U && !detail) { return; }
        if (((event >= 1400U && event <= 1425U) || (event >= 1500U && event <= 1531U)) && !relayWatchDetail) { return; }
        // watch轮询次数不受任务数约束；写满后只计丢失，不能覆盖相邻epoch和启动参数。
        // 导出器拒绝eventDropped非零，截断不能作为完整trace通过验收。
        if (record->eventCount >= capacity) { ++record->eventDropped; return; }
        const uint64_t packed = event | (uint64_t(token) << 16U) | (uint64_t(route) << 32U) | (uint64_t(fragment) << 40U);
        const uint32_t index = uint32_t(record->eventCount++) * 2U;
        events.SetValue(index, packed); events.SetValue(index + 1U, timestamp);
    }
    __aicore__ inline void Mark(uint32_t event, uint32_t token = 0U, uint32_t route = 0U, uint32_t fragment = 0U) {
        if (event >= 200U && event < 1000U && !detail) { return; }
        if (((event >= 1400U && event <= 1425U) || (event >= 1500U && event <= 1531U)) && !relayWatchDetail) { return; }
        MarkAt(Now(),event,token,route,fragment);
    }
    __aicore__ inline void Mark(TileXR::RdmaWire::TaskPipelineEvent event) { Mark(uint32_t(event)); }
};
__aicore__ inline void SaveProfile(uint64_t address, const ubx::SenderProfileRecord& record,
    const AscendC::LocalTensor<uint8_t>& workspace) {
    const auto words = workspace.ReinterpretCast<uint64_t>();
    // Read each live Scalar field through its declared type. Walking the whole
    // object through uint64_t* crosses separate members and arrays.
    words.SetValue(0U,record.start);words.SetValue(1U,record.end);
    words.SetValue(2U,record.status);words.SetValue(3U,record.active);
    for(uint32_t i=0U;i<ubx::ProfileStageCount;++i)
        words.SetValue(uint32_t(offsetof(ubx::SenderProfileRecord,ticks)/8U)+i,record.ticks[i]);
    for(uint32_t i=0U;i<ubx::ProfilePointCount;++i)
        words.SetValue(uint32_t(offsetof(ubx::SenderProfileRecord,points)/8U)+i,record.points[i]);
    words.SetValue(offsetof(ubx::SenderProfileRecord,eventCount)/8U,record.eventCount);
    words.SetValue(offsetof(ubx::SenderProfileRecord,eventDropped)/8U,record.eventDropped);
    WriteGm(address, workspace, sizeof(record));
}
}
// 轮末同步：所有启动核先排空搬运，再汇合并推进 epoch。
/* 功能：启动核排空并汇合，完整入口推进 epoch。 */
#include "ubx/receiver_plan.h"
namespace {
struct LocalRoundSync {
    uint64_t statuses=0U;
    uint32_t core=0U;
    __aicore__ inline void Wait(uint32_t status,const AscendC::LocalTensor<uint8_t>& scratch) const {
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
        if(statuses) {
            scratch.ReinterpretCast<uint32_t>().SetValue(0U,status);
            WriteGm(statuses+uint64_t(core)*4U,scratch,4U);
        }
        // 必须由本次launch全部核参加；56核混合入口不能仅由中转/接收子组调用。
        AscendC::SyncAll<true>();
    }
};
// 仅完整入口AIV0调用：全部核排空并汇合后推进epoch，不发布或汇总诊断状态。
__aicore__ inline void CompleteRoundEpoch(const LocalRoundSync& round,uint32_t status,uint64_t address,
    ubx::VectorEpoch& epoch,const AscendC::LocalTensor<uint8_t>& scratch) {
    round.Wait(status,scratch);
    // Join已将模板交给MTE3，轮末排空后直接写回；无需Scalar读数或再次填充模板。
    CopyOutGm(address,epoch.Values().ReinterpretCast<uint8_t>(),32U);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
}
}

#include "ubx/dispatch_launch.h"
namespace {
// 采样及WQE临时区在规划前占用payload/scratch；不与路由快照、epoch和打点区重叠。
// 0–256 B采样/补齐，512 B处放比较mask，768–1024 B放压紧结果。
constexpr uint32_t kRoutePollBytes=2048U;
static_assert(ubx::RdmaRouteBytes(ubx::kMaxBs)<=kRoutePollBytes,"compact route fits relay scratch");
// 路由正文和到达Flag的UB地址及长度均32 B对齐，直接连续搬运，不配置padding。
// 使用uint8_t张量，DataCopy的元素数等于字节数；调用方仍负责MTE与Vector的依赖。
__aicore__ inline void CopyRouteIn(uint64_t address,const AscendC::LocalTensor<uint8_t>& ub,uint32_t bytes) {
    AscendC::GlobalTensor<uint8_t> gm;
    gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),bytes);
    AscendC::DataCopy(ub,gm,bytes);
}
// 每个寄存器读入 64 对 uint16 专家 ID，拆成规划使用的 uint32 路由。
__aicore__ inline void ReadRdmaRoute(uint64_t address, uint32_t bs,
    const AscendC::LocalTensor<uint8_t>& compact,const AscendC::LocalTensor<uint8_t>& expanded) {
    CopyRouteIn(address,compact,ubx::RdmaRouteBytes(bs));
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
    constexpr uint32_t packedWords=64U;
    const uint16_t blocks=uint16_t(ubx::RdmaRouteBytes(bs)/(packedWords*sizeof(uint32_t)));
    auto* input=reinterpret_cast<__ubuf__ uint32_t*>(compact.GetPhyAddr());
    auto* output=reinterpret_cast<__ubuf__ uint32_t*>(expanded.GetPhyAddr());
    __VEC_SCOPE__ {
        namespace R=AscendC::MicroAPI;
        R::RegTensor<int32_t> lanes;
        R::RegTensor<uint32_t> even,odd,packed,lower,upper,mask,invalid;
        auto all=R::CreateMask<uint32_t>();
        R::Arange(lanes,0);
        R::ShiftLefts(even,reinterpret_cast<R::RegTensor<uint32_t>&>(lanes),int16_t(1),all);
        R::Adds(odd,even,1U,all);
        R::Duplicate(mask,uint32_t(ubx::kInvalidRdmaExpert));
        R::Duplicate(invalid,uint32_t(UINT32_MAX));
        for(uint16_t block=0U;block<blocks;++block) {
            R::MaskReg lowerInvalid,upperInvalid;
            R::DataCopy(packed,input+block*packedWords);
            R::And(lower,packed,mask,all);
            R::ShiftRights(upper,packed,int16_t(16),all);
            R::Compare<uint32_t,AscendC::CMPMODE::EQ>(lowerInvalid,lower,mask,all);
            R::Compare<uint32_t,AscendC::CMPMODE::EQ>(upperInvalid,upper,mask,all);
            R::Select(lower,invalid,lower,lowerInvalid);
            R::Select(upper,invalid,upper,upperInvalid);
            R::DataCopyScatter(output+block*packedWords*2U,lower,even,all);
            R::DataCopyScatter(output+block*packedWords*2U,upper,odd,all);
        }
    }
    AscendC::PipeBarrier<PIPE_V>();
}
// 仅写路由协议的32 B轮次槽；准备完成、排空及doorbell顺序由原调用方管理。
__aicore__ inline void CopyRouteOut(uint64_t address,const AscendC::LocalTensor<uint8_t>& ub,uint32_t bytes) {
    AscendC::GlobalTensor<uint8_t> gm;
    gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),bytes);
    AscendC::DataCopy(gm,ub,bytes);
}
// 仅检测一个32 B入站尾Flag，不再保留512 B核间到达通知轮询。
// 每次失败都重走采样、Vector比较和V_S读回；首轮回读可确认前序本地路由预取已完成。
template<class Trace=ubx::NoSenderProfile>
__aicore__ inline void WaitRouteFlag(uint64_t address,
    const AscendC::LocalTensor<uint8_t>& scratch,ubx::VectorEpoch& epoch,
    Trace trace={},uint32_t firstSampleEvent=0U) {
    // 32 B含8个epoch字；补齐至一个256 B比较块，额外lane只初始化一次。
    constexpr uint32_t words=64U;
    const auto values=scratch.ReinterpretCast<uint32_t>();
    const auto expected=epoch.Values();
    epoch.Copy(values,words);
    for(;;) {
        // V_MTE2保护采样区复用，MTE2_V保护本次Vector读取；这些依赖在消费流水执行。
        // Flag搬入仍排在本核的一份本地路由预取之后。
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE2>();
        CopyRouteIn(address,scratch,32U);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
        // 直接比较两个uint32张量，省去Sub及其后的PIPE_V；采样值保持不变。
        AscendC::Compare(scratch[512U],values,expected,AscendC::CMPMODE::EQ,words);
        AscendC::PipeBarrier<PIPE_V>();
        uint64_t ready=0U;
        AscendC::GatherMask(scratch[768U].ReinterpretCast<uint32_t>(),values,
            scratch[512U].ReinterpretCast<uint32_t>(),true,words,
            AscendC::GatherMaskParams{1U,1U,8U,0U},ready);
        // 这里Scalar等待Vector结果：前置MTE2和Vector链都完成后才能判断是否重试。
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
        // 不增加同步：首轮现有V_S还包含一次Flag采样/比较，只能作为本地预取完成上界。
        if(firstSampleEvent) {trace.Mark(firstSampleEvent);firstSampleEvent=0U;}
        if(ready==words) return;
    }
}
// 核i读取本server源卡i，以及本组内保存对端源i的卡；UB按server号存放。
__aicore__ inline void PrefetchReceiverSource(uint64_t table,uint32_t core,
    uint32_t server,uint32_t bytes,const AscendC::LocalTensor<uint8_t>& w) {
    const auto target=w[server*bytes];
    const auto* bases=reinterpret_cast<const __gm__ uint64_t*>(table);
    CopyRouteIn(bases[core],target,bytes);
}
template<class Trace=ubx::NoSenderProfile>
__aicore__ inline void PrepareReceiverRoutes(const ubx::RouteSyncArgs& sync,
    const ubx::ReceiverLaunchArgs& args,uint32_t core,const AscendC::LocalTensor<uint8_t>& w,
    ubx::VectorEpoch& epoch,Trace trace={}) {
    // 接收角色编号0–15，对应AIV40–55；各核只持rank core、core+16，共2 KiB（BS32）。
    const uint32_t bytes=ubx::LocalRouteBytes(args.bs),server=args.rank/16U;
    const auto scratch=w[ubx::ReceiverUbLayout(args.bs).flags]; // 规划前复用flag采样区，不依赖固定UB偏移。
    trace.Mark(ubx::profile::RouteSyncBegin);
    trace.Mark(ubx::profile::RouteLocalPrefetchBegin);
    PrefetchReceiverSource(sync.localBases,core,server,bytes,w);
    trace.Mark(ubx::profile::RouteLocalPrefetchIssued);
    const auto localReady=GetTPipePtr()->AllocEventID<AscendC::HardEvent::MTE2_V>();
    AscendC::SetFlag<AscendC::HardEvent::MTE2_V>(localReady);
    trace.Mark(ubx::profile::RoutePeerFlagWaitBegin);
    const auto* incoming=reinterpret_cast<const __gm__ uint64_t*>(sync.remoteBases);
    // 地址表已选定本组持有源core的卡及槽；只监听该来源，不等待其他源。
    WaitRouteFlag(incoming[core]+ubx::RouteFlagOffset(args.bs),scratch,epoch,trace,ubx::profile::RouteLocalPrefetchConfirmed);
    const auto observed=trace.Now();
    trace.MarkAt(observed,ubx::profile::RoutePeerFlagWaitEnd);
    trace.MarkAt(observed,ubx::profile::RoutePeerFlagObserved,core);
    trace.Mark(ubx::profile::RouteRemoteLoadBegin);
    AscendC::WaitFlag<AscendC::HardEvent::MTE2_V>(localReady);
    ReadRdmaRoute(incoming[core],args.bs,scratch,w[(1U-server)*bytes]);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
    const auto loaded=trace.Now();
    trace.MarkAt(loaded,ubx::profile::RouteRemoteLoadEnd);
    trace.MarkAt(loaded,ubx::profile::RouteSyncEnd);
    GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::MTE2_V>(localReady);
}
// 机内复制使用与token相同的512 B片内可见性协议。
__aicore__ inline void CopyLocalRouteBlocks(uint64_t address,const AscendC::LocalTensor<uint8_t>& ub,
    uint32_t count,uint32_t bytes,uint32_t gmGap,uint32_t ubGap) {
    AscendC::GlobalTensor<uint8_t> gm;
    gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),(count-1U)*(bytes+gmGap)+bytes);
    AscendC::DataCopyPad(ub,gm,AscendC::DataCopyExtParams{uint16_t(count),bytes,gmGap,ubGap,0U},
        AscendC::DataCopyPadExtParams<uint8_t>{false,0U,0U,0U});
}
template<class Trace>
__aicore__ inline void PublishLocalRoute(uint64_t input,uint64_t target,uint32_t bs,
    const AscendC::LocalTensor<uint8_t>& w,ubx::VectorEpoch& epoch,Trace trace) {
    trace.Mark(ubx::profile::LocalRoutePublishBegin);
    const uint32_t count=ubx::LocalRouteFragmentCount(bs),tail=ubx::LocalRouteTailBytes(bs);
    const uint32_t last=(count-1U)*ubx::kLocalRouteFragmentBytes;
    CopyLocalRouteBlocks(input,w,count-1U,ubx::kLocalRouteFragmentDataBytes,0U,1U);
    CopyRouteIn(input+(count-1U)*ubx::kLocalRouteFragmentDataBytes,w[last],tail);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
    AscendC::Duplicate(w[last+tail].ReinterpretCast<uint32_t>(),uint32_t(0),
        (ubx::kLocalRouteFragmentDataBytes-tail)/4U);
    AscendC::PipeBarrier<PIPE_V>();
    for(uint32_t fragment=0U;fragment<count;++fragment)
        epoch.Copy(w[fragment*ubx::kLocalRouteFragmentBytes+ubx::kLocalRouteFragmentDataBytes]
            .ReinterpretCast<uint32_t>(),8U);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE3>();
    CopyRouteOut(target,w,ubx::LocalRouteCopySlotBytes(bs));
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>();
    trace.Mark(ubx::profile::LocalRoutePublishEnd);
}
__aicore__ inline void WaitLocalRoute(uint64_t slot,uint32_t count,
    const AscendC::LocalTensor<uint8_t>& scratch,ubx::VectorEpoch& epoch) {
    const uint32_t words=count*8U,lanes=(words+63U)&~63U;
    const auto flags=scratch.ReinterpretCast<uint32_t>();
    const auto mask=scratch[512U];
    AscendC::Duplicate(flags,uint32_t(0),lanes);
    for(;;) {
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE2>();
        CopyLocalRouteBlocks(slot+ubx::kLocalRouteFragmentDataBytes,scratch,count,32U,
            ubx::kLocalRouteFragmentDataBytes,0U);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
        ubx::MatchEpoch(mask,flags,lanes,UINT32_MAX,&epoch);
        AscendC::PipeBarrier<PIPE_V>();
        uint64_t ready=0U;
        AscendC::GatherMask(scratch[768U].ReinterpretCast<uint32_t>(),flags,
            mask.ReinterpretCast<uint32_t>(),true,words,AscendC::GatherMaskParams{1U,1U,8U,0U},ready);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
        if(ready==words) return;
    }
}
template<class Trace>
__aicore__ inline void ReadLocalRoute(uint64_t original,uint64_t incoming,uint32_t bs,uint32_t lane,
    uint32_t sourceLane,const AscendC::LocalTensor<uint8_t>& w,ubx::VectorEpoch& epoch,Trace trace) {
    trace.Mark(ubx::profile::LocalRouteReceiveBegin);
    epoch.Prepare();
    if(sourceLane==lane) {
        CopyRouteIn(original,w,ubx::LocalRouteBytes(bs));
    } else {
        const uint64_t slot=incoming+uint64_t(sourceLane)*ubx::LocalRouteCopySlotBytes(bs);
        const uint32_t count=ubx::LocalRouteFragmentCount(bs);
        WaitLocalRoute(slot,count,w,epoch);
        CopyLocalRouteBlocks(slot,w,count-1U,ubx::kLocalRouteFragmentDataBytes,32U,0U);
        CopyRouteIn(slot+uint64_t(count-1U)*ubx::kLocalRouteFragmentBytes,
            w[(count-1U)*ubx::kLocalRouteFragmentDataBytes],ubx::LocalRouteTailBytes(bs));
    }
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
    trace.Mark(ubx::profile::LocalRouteReceiveEnd,sourceLane);
}
template<class Trace>
__aicore__ inline void ReadDispatchPeerRoute(const ubx::RouteSyncArgs& routes,uint32_t bs,uint32_t lane,
    const AscendC::LocalTensor<uint8_t>& w,ubx::VectorEpoch& epoch,Trace trace) {
    const auto* incoming=reinterpret_cast<const __gm__ uint64_t*>(routes.remoteBases);
    const uint64_t slot=incoming[lane];
    trace.Mark(ubx::profile::RouteSyncBegin);
    trace.Mark(ubx::profile::RoutePeerFlagWaitBegin);
    WaitRouteFlag(slot+ubx::RouteFlagOffset(bs),w,epoch);
    const auto observed=trace.Now();
    trace.MarkAt(observed,ubx::profile::RoutePeerFlagWaitEnd);
    trace.MarkAt(observed,ubx::profile::RoutePeerFlagObserved,lane);
    trace.Mark(ubx::profile::RouteRemoteLoadBegin);
    // 复用 payload flag 采样区，让 AIV40 同时继续写出本机前缀。
    const auto scratch=w[ubx::ReceiverUbLayout(bs,1U).flags];
    ReadRdmaRoute(slot,bs,scratch,w);
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();
    const auto loaded=trace.Now();
    trace.MarkAt(loaded,ubx::profile::RouteRemoteLoadEnd);
    trace.MarkAt(loaded,ubx::profile::RouteSyncEnd);
}
// 每个路由QP每轮只有一条WR。队列状态和唯一的pending项由发送核保留到轮末。
#ifdef UBX_DEEPEP_RDMA
struct RouteSendState {
    uint64_t qpView = 0;
    ubx::DispatchRdmaContext context;
};
#else
struct RouteSendState {
    __aicore__ inline RouteSendState() : qpView(0U) {}
    uint64_t qpView;
    TileXRRDMADeviceState queueState;
    uint64_t pending;
};

class RouteQueueIo:public TileXR::RdmaDeviceDetail::QueueIO {
public:
    __aicore__ inline RouteQueueIo(uint64_t address,const AscendC::LocalTensor<uint8_t>& scratch,
        RouteSendState& send)
        :QueueIO(address,scratch),send_(send) {}
    __aicore__ inline void Restore() { send_.queueState=QueueIO::LoadState(); }
    __aicore__ inline void Save() { QueueIO::StoreState(send_.queueState); }
    __aicore__ inline TileXRRDMADeviceState LoadState() { return send_.queueState; }
    __aicore__ inline void StoreState(const TileXRRDMADeviceState& state) { send_.queueState=state; }
    __aicore__ inline uint64_t LoadPending(uint64_t) { return send_.pending; }
    __aicore__ inline void StorePending(uint64_t,uint64_t value) { send_.pending=value; }
    __aicore__ inline void PublishAsync(uint64_t address,uint32_t offset,uint32_t bytes) {
        // 通用提交器要求该接口。路由WQE占一个BB，走同步stop发布。
        Publish(address,offset,bytes);
    }
private:
    RouteSendState& send_;
};
#endif
// 前4个中转核按目标组选择view及偏移；其余核不发送路由，也不持有路由QP。
__aicore__ inline uint64_t RouteQpAddress(const ubx::RouteSyncArgs& sync,uint32_t core) {
    return core<ubx::kRouteGroups?sync.qpView+uint64_t(core)*sizeof(TileXRRDMADeviceView):0U;
}
struct RouteWqe {
    uint64_t localOffset,remoteOffset;
    uint32_t bytes;
    template<class IO,class Trace>
    __aicore__ inline void Encode(IO& io,const TileXRRDMADeviceView& view,
        uint64_t firstSq,uint64_t firstWr,Trace&) const {
        // 正文和尾片在本核MR内连续，一个SGE覆盖两者。
        TileXR::RdmaWire::EncodePipelineWrite(io,0U,view,firstSq,firstWr,
            localOffset,remoteOffset,bytes,true);
    }
};
__aicore__ inline void PostRouteSend(const ubx::RouteSyncArgs& sync,uint32_t bs,uint32_t core,
    const AscendC::LocalTensor<uint8_t>& w,ubx::VectorEpoch& epoch,RouteSendState& send) {
    // Begin 已下发本轮 epoch 的 MTE2 读取。先提交 Vector 准备，让 Scalar 同时读取发送参数和队列进度。
    epoch.Prepare();
    send.qpView=RouteQpAddress(sync,core);
#ifdef UBX_DEEPEP_RDMA
    send.context.Restore(reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(send.qpView));
    const auto& view=send.context.View();
#else
    const auto view=TileXR::RdmaDeviceDetail::LoadView(
        reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(send.qpView));
#endif
    const uint64_t localOffset=view.localBytes-sync.routeBytes+sync.roundOffset;
    const auto* offsets=reinterpret_cast<const __gm__ uint64_t*>(sync.remoteOffsets);
#ifdef UBX_DEEPEP_RDMA
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE3>();
    CopyRouteOut(send.context.View().localAddress+localOffset+ubx::RouteFlagOffset(bs),
        epoch.Values().ReinterpretCast<uint8_t>(),ubx::kRouteFlagBytes);
    ubx::NoSenderProfile trace;
    ubx::DispatchRdmaIo<ubx::NoSenderProfile> io(send.context,w[512U],trace);
    io.post_send(offsets[core],localOffset,ubx::RouteSlotBytes(bs));
#else
    const RouteWqe batch{localOffset,offsets[core],ubx::RouteSlotBytes(bs)};
    RouteQueueIo io(view.queue.state,w,send);
    io.Restore();
    // MTE3 写紧邻正文的 epoch，stop 发布的完成等待同时排空这次写入。
    TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE3>();
    CopyRouteOut(view.localAddress+localOffset+ubx::RouteFlagOffset(bs),
        epoch.Values().ReinterpretCast<uint8_t>(),ubx::kRouteFlagBytes);
    ubx::NoSenderProfile trace;
    TileXR::RdmaWire::PutPreparedTasks(view,1U,1U,batch,TileXR::RDMAWriteTaskOptions{},io,trace);
#endif
}
__aicore__ inline void FinishRouteSend(RouteSendState& send,const AscendC::LocalTensor<uint8_t>& w) {
#ifdef UBX_DEEPEP_RDMA
    ubx::NoSenderProfile trace;
    ubx::DispatchRdmaIo<ubx::NoSenderProfile> io(send.context,w[512U],trace);
    io.quiet();
    send.context.Save();
#else
    // 业务搬运排空后回收CQE，将下一轮所需的完成状态写回GM。
    const auto view=TileXR::RdmaDeviceDetail::LoadView(
        reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(send.qpView));
    RouteQueueIo io(view.queue.state,w,send);
    WaitSubmittedTasks(view,io);
    io.Save();
#endif
}
template<class Trace=ubx::NoSenderProfile>
__aicore__ inline void PrepareRelayRoutes(const ubx::RouteSyncArgs& sync,uint32_t rank,uint32_t bs,uint32_t core,
    const AscendC::LocalTensor<uint8_t>& w,ubx::VectorEpoch& epoch,RouteSendState& send,Trace trace={}) {
    trace.Mark(ubx::profile::RouteSyncBegin);
    // 前4核各向一个目标组发送；目标卡由source lane余数确定，其他核仍执行原业务。
    if(core<ubx::kRouteGroups) {
        trace.Mark(ubx::profile::RouteSendBegin);
        PostRouteSend(sync,bs,core,w,epoch,send);
        trace.Mark(ubx::profile::RouteSendEnd);
    }
    const auto* routes=reinterpret_cast<const __gm__ uint64_t*>(sync.remoteBases);
    for(uint32_t sourceGroup=0;sourceGroup<ubx::kPayloadRankGroups;++sourceGroup) {
        // 两个源 lane 的 mod 4 一致，replicate4 将它们的路由放在本卡的不同区。
        const uint32_t sourceLane=ubx::PayloadPeerLane(rank,sourceGroup);
        const uint64_t address=routes[sourceLane];
        trace.Mark(ubx::profile::RoutePeerFlagWaitBegin);
        WaitRouteFlag(address+ubx::RouteFlagOffset(bs),w[ubx::kRelayPlanIndices],epoch);
        const auto observed=trace.Now();
        trace.MarkAt(observed,ubx::profile::RoutePeerFlagWaitEnd);
        trace.MarkAt(observed,ubx::profile::RoutePeerFlagObserved,sourceLane);
        trace.Mark(ubx::profile::RouteRemoteLoadBegin);
        ReadRdmaRoute(address,bs,w[ubx::kRelayPlanIndices],
            w[ubx::kRelayRoutesOffset+sourceGroup*ubx::kFullRouteBytes]);
        trace.Mark(ubx::profile::RouteRemoteLoadEnd);
    }
    // Scalar 在此处已下发路由搬入和展开，后续规划与其按 Vector 流水顺序衔接。
    trace.Mark(ubx::profile::RouteSyncEnd);
}
}

// 中转：读取紧凑槽后分发到接收缓冲区，独立管理搬运事件。
/* 功能：中转者 MTE/Vector 适配及独立 16 核入口；不调用发送者的入站预清理职责。 */
#include "ubx/relay_engine.h"
namespace {
struct RelayDeviceIo {
    AscendC::LocalTensor<uint8_t> workspace;
    AscendC::TPipe* pipe;
    int32_t ids[ubx::kRelaySlots] = {},loadReady[ubx::kRelaySlots] = {};
    bool pending[ubx::kRelaySlots] = {};
    int32_t tailReady=-1,tailConsumed=-1;
    bool tokensBegun=false,tailPending=false;
    LocalRoundSync round{};
    RouteSendState routeSend{};
    __aicore__ inline void Init() {
        for (uint32_t g = 0U; g < ubx::kRelaySlots; ++g) {
            ids[g] = pipe->AllocEventID<AscendC::HardEvent::MTE3_MTE2>();
        }
        tailReady=pipe->AllocEventID<AscendC::HardEvent::V_MTE3>();
        tailConsumed=pipe->AllocEventID<AscendC::HardEvent::MTE3_V>();
    }
    __aicore__ inline void BeginTokens() {
        for(uint32_t slot=0U;slot<ubx::kRelaySlots;++slot)
            loadReady[slot]=pipe->AllocEventID<AscendC::HardEvent::MTE2_V>();
        tokensBegun=true;
    }
    __aicore__ inline void SampleToVector() {
        AscendC::SetFlag<AscendC::HardEvent::MTE2_V>(loadReady[0]);
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_V>(loadReady[0]);
    }
    __aicore__ inline uint64_t Now() const { return AscendC::GetSystemCycle(); }
    __aicore__ inline void Read(uint64_t address, uint32_t offset, uint32_t bytes) {
        ReadGm(address, workspace[offset], bytes);
    }
    __aicore__ inline void ReadVector(uint64_t address, uint32_t offset, uint32_t bytes) {
        ReadGmVector(address, workspace[offset], bytes);
    }
    __aicore__ inline void ScalarToVector() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>(); }
    __aicore__ inline void VectorToScalar() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>(); }
    __aicore__ inline void VectorToMte2() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE2>(); }
    __aicore__ inline void Mte2ToVector() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>(); }
    __aicore__ inline void BeforeTail() {
        if(tailPending) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_V>(tailConsumed);tailPending=false;
        }
    }
    __aicore__ inline void VectorToMte3() {
        AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        // 回执只确认ready已消费，放在搬运前；下一槽Vector无需等待当前MTE3完成。
        AscendC::SetFlag<AscendC::HardEvent::MTE3_V>(tailConsumed);tailPending=true;
    }
    __aicore__ inline void CopyIn(uint64_t address, uint32_t offset, uint32_t bytes) {
        AscendC::GlobalTensor<uint8_t> gm;
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
        AscendC::DataCopyPad(workspace[offset], gm, AscendC::DataCopyExtParams{1U, bytes, 0U, 0U, 0U},
            AscendC::DataCopyPadExtParams<uint8_t>{false, 0U, 0U, 0U});
    }
    __aicore__ inline void Acquire(uint32_t slot) {
        if(pending[slot]) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(ids[slot]);pending[slot]=false;
        }
    }
    template<uint32_t Token>
    __aicore__ inline void LoadDouble(uint64_t packet, uint32_t offset) {
        constexpr uint32_t hidden = Token * ubx::kHiddenBytes;
        constexpr uint32_t scales = 2U * ubx::kHiddenBytes + Token * ubx::kPaddedScaleBytes;
        constexpr uint32_t weights = 2U * (ubx::kHiddenBytes + ubx::kPaddedScaleBytes) + Token * ubx::kWeightBytes;
        constexpr uint32_t hiddenTail = ubx::kHiddenBytes - 7U * ubx::kFragmentPayloadBytes;
        constexpr uint32_t ubTail = 7U * ubx::kFragmentBytes;
        LoadFirstFragments(packet + hidden, offset);
        CopyInGm(packet + hidden + 7U * ubx::kFragmentPayloadBytes, workspace[offset + ubTail], hiddenTail);
        CopyInGm(packet + scales, workspace[offset + ubTail + hiddenTail], ubx::kPaddedScaleBytes);
        CopyInGm(packet + weights, workspace[offset + ubTail + hiddenTail + ubx::kPaddedScaleBytes], ubx::kWeightBytes);
    }
    __aicore__ inline void LoadFirstFragments(uint64_t address, uint32_t offset) {
        constexpr uint32_t bytes = 7U * ubx::kFragmentPayloadBytes;
        AscendC::GlobalTensor<uint8_t> gm;
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
        AscendC::DataCopyPad(workspace[offset], gm,
            AscendC::DataCopyExtParams{7U, ubx::kFragmentPayloadBytes, 0U, 1U, 0U},
            AscendC::DataCopyPadExtParams<uint8_t>{false, 0U, 0U, 0U});
    }
    __aicore__ inline void Load(uint64_t packet, uint32_t offset, uint32_t slot, uint32_t kind) {
        switch (kind) {
            case ubx::kRelayDoubleFirst: LoadDouble<0U>(packet, offset); break;
            case ubx::kRelayDoubleSecond: LoadDouble<1U>(packet, offset); break;
            default:
                constexpr uint32_t firstBytes = 7U * ubx::kFragmentPayloadBytes;
                LoadFirstFragments(packet, offset);
                CopyInGm(packet + firstBytes, workspace[offset + 7U * ubx::kFragmentBytes],
                    ubx::kPayloadBytes - firstBytes);
        }
        AscendC::SetFlag<AscendC::HardEvent::MTE2_V>(loadReady[slot]);
    }
    __aicore__ inline void WaitLoad(uint32_t slot) {
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_V>(loadReady[slot]);
    }
    __aicore__ inline void Issue(uint64_t address, uint32_t offset) {
        AscendC::GlobalTensor<uint8_t> gm;
        // Vector已补齐全部片Flag；一次提交连续4096 B，源槽仍由原MTE3复用事件保护。
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), ubx::kSlotBytes);
        AscendC::DataCopyPad(gm, workspace[offset], AscendC::DataCopyExtParams{1U, ubx::kSlotBytes, 0U, 0U, 0U});
    }
    __aicore__ inline void Record(uint32_t slot) {
        AscendC::SetFlag<AscendC::HardEvent::MTE3_MTE2>(ids[slot]); pending[slot] = true;
    }
    __aicore__ inline void Armed(uint64_t address, uint32_t core, uint32_t value) {
        if (address == 0U) { return; }
        workspace[ubx::kRelaySummaryOffset].ReinterpretCast<uint32_t>().SetValue(0U, value);
        WriteGm(address + uint64_t(core) * 32U, workspace[ubx::kRelaySummaryOffset], 32U);
    }
    __aicore__ inline void SyncRound(uint32_t status) {
        round.Wait(status,workspace[ubx::kRelayFlagsOffset]);
    }
    __aicore__ inline void Flush() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>(); }
    __aicore__ inline void Finish() {
        BeforeTail();
        AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        for(uint32_t slot=0U;slot<ubx::kRelaySlots;++slot)
            if(pending[slot]) AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(ids[slot]);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_MTE3>();
        Flush(); // Scalar仅在轮末确认最终搬运完成，也覆盖不足8项的尾部。
        for(uint32_t slot=0U;slot<ubx::kRelaySlots;++slot) {
            pipe->ReleaseEventID<AscendC::HardEvent::MTE3_MTE2>(ids[slot]);
            if(tokensBegun) pipe->ReleaseEventID<AscendC::HardEvent::MTE2_V>(loadReady[slot]);
        }
        pipe->ReleaseEventID<AscendC::HardEvent::V_MTE3>(tailReady);
        pipe->ReleaseEventID<AscendC::HardEvent::MTE3_V>(tailConsumed);
        if(routeSend.qpView) FinishRouteSend(routeSend,workspace);
    }
};
// 独立中转诊断写回在搬运排空后执行。
__aicore__ inline void SaveRelayProfile(RelayDeviceIo& io,const ubx::RelayLaunchArgs& args,uint32_t core,
    const AscendC::LocalTensor<uint8_t>& workspace,ubx::RelayProfile& profile,uint32_t status) {
    profile.status=status;
    if(args.profiles) profile.end=io.Now();
    if (args.tokenTraces && args.detail && profile.detailCount) {
        WriteGm(args.tokenTraces+uint64_t(core)*ubx::kRelayMaxDeliveries*sizeof(ubx::RelayTokenTrace),
            workspace[ubx::kRelayScratchOffset], uint32_t(profile.detailCount)*sizeof(ubx::RelayTokenTrace));
    }
    if (args.profiles) {
        const auto words=workspace[ubx::kRelaySummaryOffset].ReinterpretCast<uint64_t>();
        const auto* source=reinterpret_cast<const uint64_t*>(&profile);
        for (uint32_t i=0U;i<sizeof(profile)/8U;++i) { words.SetValue(i,source[i]); }
        WriteGm(args.profiles+uint64_t(core)*sizeof(profile),workspace[ubx::kRelaySummaryOffset],sizeof(profile));
    }
}

}

// 接收：等待分片可用，整理输出并参加本设备轮末汇合。
/* 功能：接收者MTE适配；任务输出后停止监听；所有入口均保留Flag，轮间复用由调用方协调。 */
#include "ubx/receiver_engine.h"
namespace {
struct ReceiverDeviceIo {
    AscendC::LocalTensor<uint8_t> workspace;
    AscendC::TPipe* pipe;
    LocalRoundSync round;
    // 四组各自持有搬出完成事件；八个输入通知按实际token轮转，以旧token搬出完成保护复用。
    int32_t ids[ubx::kReceiverGroups]={};uint32_t pending=0U;
    int32_t tailReady=-1,tailConsumed=-1;bool tailPending=false;
    int32_t loadReady[ubx::kReceiverLoadChannels]={};
    uint32_t loadOwner[ubx::kReceiverLoadChannels]={};
    __aicore__ inline void Init() {
        for(uint32_t group=0U;group<ubx::kReceiverGroups;++group)
            ids[group]=pipe->AllocEventID<AscendC::HardEvent::MTE3_MTE2>();
        tailReady=pipe->AllocEventID<AscendC::HardEvent::V_MTE3>();
        tailConsumed=pipe->AllocEventID<AscendC::HardEvent::MTE3_V>();
    }
    __aicore__ inline void BeginTokens() {
        for(uint32_t channel=0U;channel<ubx::kReceiverLoadChannels;++channel) {
            loadReady[channel]=pipe->AllocEventID<AscendC::HardEvent::MTE2_V>();
            loadOwner[channel]=ubx::kReceiverGroups;
        }
    }
    __aicore__ inline void SampleToVector() {
        AscendC::SetFlag<AscendC::HardEvent::MTE2_V>(loadReady[0]);
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_V>(loadReady[0]);
    }
    __aicore__ inline void ScalarToVector() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::S_V>(); }
    __aicore__ inline void VectorToScalar() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>(); }
    __aicore__ inline void VectorToMte2() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE2>(); }
    __aicore__ inline void VectorToMte3() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE3>(); }
    __aicore__ inline void Mte2ToVector() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>(); }
    __aicore__ inline void Read(uint64_t address,uint32_t offset,uint32_t bytes) { ReadGm(address,workspace[offset],bytes); }
    __aicore__ inline void ReadVector(uint64_t address,uint32_t offset,uint32_t bytes) { ReadGmVector(address,workspace[offset],bytes); }
    __aicore__ inline void Write(uint64_t address,uint32_t offset,uint32_t bytes) { WriteGm(address,workspace[offset],bytes); }
    __aicore__ inline void Sample(uint64_t address,uint32_t offset) {
        AscendC::GlobalTensor<uint8_t> gm;
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address+480U),4096U-480U);
        AscendC::DataCopyPad(workspace[offset],gm,AscendC::DataCopyExtParams{8U,32U,480U,0U,0U},
            AscendC::DataCopyPadExtParams<uint8_t>{false,0U,0U,0U});
    }
    __aicore__ inline void Acquire(uint32_t group) {
        const uint32_t bit=1U<<group;
        // 覆盖UB组或复用其输入事件前等待本组搬出；其他组不排空，短批也按整组回收。
        if(pending&bit) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(ids[group]);pending&=~bit;
            // 同批最多四个通知一次释放；清除归属，避免后续token重复等待或误等新一代组。
            for(uint32_t channel=0U;channel<ubx::kReceiverLoadChannels;++channel)
                if(loadOwner[channel]==group) loadOwner[channel]=ubx::kReceiverGroups;
        }
    }
    __aicore__ inline void Load(uint64_t address,uint32_t offset,uint32_t channel) {
        // 第九条复用第一条通知前，MTE2等待其所属批搬出；短批同样按事件实际归属等待。
        if(loadOwner[channel]<ubx::kReceiverGroups) Acquire(loadOwner[channel]);
        loadOwner[channel]=offset/(ubx::kReceiverBatchRows*ubx::kSlotBytes);
        AscendC::GlobalTensor<uint8_t> gm;
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),4096U);
        // 固定TileXR的输入模式：每512 B读480 B，UB紧排3840 B并保留weights[8]。
        AscendC::DataCopyPad(workspace[offset],gm,AscendC::DataCopyExtParams{8U,480U,32U,0U,0U},
            AscendC::DataCopyPadExtParams<uint8_t>{false,0U,0U,0U});
        AscendC::SetFlag<AscendC::HardEvent::MTE2_V>(loadReady[channel]);
    }
    __aicore__ inline void WaitLoad(uint32_t channel) {
        // 等待指令发往Vector流水；同一token的尾字段随后计算，不等凑齐四条搬入。
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_V>(loadReady[channel]);
    }
    __aicore__ inline void BeforeTail() {
        if(tailPending) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_V>(tailConsumed);tailPending=false;
        }
    }
    __aicore__ inline void BeginOutput() {
        AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        AscendC::SetFlag<AscendC::HardEvent::MTE3_V>(tailConsumed);tailPending=true;
    }
    __aicore__ inline void CopyOutput(uint64_t address,uint32_t offset,uint32_t rows) {
        AscendC::GlobalTensor<uint8_t> gm;
        const uint32_t bytes=rows*ubx::kReceiverRowBytes;
        gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address),bytes);
        AscendC::DataCopy(gm,workspace[offset],bytes);
    }
    __aicore__ inline void Output(uint64_t address,uint32_t offset,uint32_t rows) {
        BeginOutput();
        CopyOutput(address,offset,rows);
    }
    __aicore__ inline void OutputDense(uint64_t begin,uint32_t offset,uint32_t count,const uint32_t* rows) {
        BeginOutput();
        for(uint32_t first=0U;first<count;) {
            uint32_t next=first+1U;
            while(next<count && rows[next]==rows[first]+next-first) ++next;
            CopyOutput(begin+uint64_t(rows[first])*ubx::kReceiverRowBytes,
                offset+first*ubx::kSlotBytes,next-first);
            first=next;
        }
    }
    __aicore__ inline void Record(uint32_t group) {
        // 完成通知位于整组DMA之后，下一次覆盖组中任意槽前消费。
        AscendC::SetFlag<AscendC::HardEvent::MTE3_MTE2>(ids[group]);pending|=1U<<group;
    }
    __aicore__ inline void Flush() { TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE3_S>(); }
    __aicore__ inline void Finish() {
        if(tailPending) {
            AscendC::WaitFlag<AscendC::HardEvent::MTE3_V>(tailConsumed);tailPending=false;
            // 最后一条回执先由Vector消费，再连接到MTE3排空，随后才能归还编号。
            AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(tailReady);
            AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(tailReady);
        }
        for(uint32_t group=0U;group<ubx::kReceiverGroups;++group)
            if(pending&(1U<<group)) AscendC::WaitFlag<AscendC::HardEvent::MTE3_MTE2>(ids[group]);
        // 全部组完成经MTE2连接到MTE3_S；组DMA完成也保证其输入通知已被Vector消费。
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_MTE3>();
        Flush();pending=0U;
        for(uint32_t group=0U;group<ubx::kReceiverGroups;++group)
            pipe->ReleaseEventID<AscendC::HardEvent::MTE3_MTE2>(ids[group]);
        for(uint32_t channel=0U;channel<ubx::kReceiverLoadChannels;++channel) {
            pipe->ReleaseEventID<AscendC::HardEvent::MTE2_V>(loadReady[channel]);
        }
        pipe->ReleaseEventID<AscendC::HardEvent::MTE3_V>(tailConsumed);
        pipe->ReleaseEventID<AscendC::HardEvent::V_MTE3>(tailReady);
    }
    __aicore__ inline void WaitRound(uint32_t status) {
        // 只汇合本设备启动核；不读回清理资格、不清数据Flag。
        round.Wait(status,workspace);
    }
};
}

// 参数快照：每核独占 UB 参数区，等待 MTE2 完成后读取。
/* 功能：完整dispatch入口提前搬入参数；每核独占当前拓扑profile封套大小的快照，Scalar初始化后才消费。
 * 同步顺序：Begin下发MTE2并记录完成；Finish在首次UB读取前等待并归还编号。 */
#include "ubx/dispatch_profile.h"
#include <cstddef>
namespace {
constexpr uint32_t kDispatchArgumentBytes=sizeof(ubx::DispatchProfileArgs);
__aicore__ constexpr uint32_t SenderReceiveContextOffset(uint32_t bs) {
    const uint32_t receiveBytes=ubx::ReceiverUbLayout(bs,1U).bytes+TILEXR_RDMA_DEVICE_SCRATCH_BYTES;
    return receiveBytes>kRdmaContextOffset?receiveBytes:kRdmaContextOffset;
}
template<class Trace>
struct ReceiveLocalAfterSubmit {
    const ubx::ReceiverLaunchArgs& args;
    ubx::LocalRouteCopyArgs routes;
    uint64_t originalRoute;
    uint32_t lane;
    AscendC::LocalTensor<uint8_t> workspace;
    AscendC::TPipe& pipe;
    ubx::VectorEpoch& epoch;
    Trace& trace;

    __aicore__ inline uint32_t operator()() {
        const uint32_t source=args.rank/ubx::kRanksPerServer*ubx::kRanksPerServer+lane;
        ReadLocalRoute(originalRoute,routes.incoming,args.bs,args.rank%ubx::kRanksPerServer,lane,workspace,epoch,trace);
        ReceiverDeviceIo io{workspace,&pipe,{}};
        io.Init();
        return ubx::ReceiveDenseSource<false>(io,args,source,workspace,trace,epoch);
    }
};
__aicore__ inline uint32_t DispatchWorkspaceBytes(uint32_t core,uint32_t bs) {
    return core>=ubx::kDispatchReceiverBegin?ubx::ReceiverUbLayout(bs,1U).bytes:
        core>=ubx::kDispatchLocalBegin?ubx::kRelayWorkspaceBytes:SenderReceiveContextOffset(bs)+kRdmaContextBytes;
}
class DispatchArguments {
public:
    __aicore__ inline DispatchArguments(const AscendC::LocalTensor<uint8_t>& storage,AscendC::TPipe& pipe)
        : storage_(storage),pipe_(pipe) {}
    template<class Envelope>
    __aicore__ inline void Begin(GM_ADDR address) {
        ready_=pipe_.AllocEventID<AscendC::HardEvent::MTE2_S>();
        CopyInGm(reinterpret_cast<uint64_t>(address),storage_,sizeof(Envelope));
        AscendC::SetFlag<AscendC::HardEvent::MTE2_S>(ready_);
    }
    __aicore__ inline void Finish() {
        AscendC::WaitFlag<AscendC::HardEvent::MTE2_S>(ready_);
        pipe_.ReleaseEventID<AscendC::HardEvent::MTE2_S>(ready_);
    }
    template<class T>
    __aicore__ inline T Load(uint32_t offset) const {
        static_assert(sizeof(T)%8U==0U,"dispatch parameters contain complete 64-bit words");
        T value;
        const auto words=storage_[offset].ReinterpretCast<uint64_t>();
        // 固定8 B复制保留32/64位字段及结构体布局，避免对Scalar对象作异类型写入。
        for(uint32_t i=0U;i<sizeof(T)/8U;++i) {
            const uint64_t word=words.GetValue(i);
            __builtin_memcpy(reinterpret_cast<uint8_t*>(&value)+i*8U,&word,8U);
        }
        return value;
    }
    // 两类接收核先读取BS，机内发送与中转仍可重叠参数搬入。
    __aicore__ inline uint32_t WorkspaceBytes(uint32_t core) {
        uint32_t bs=0U;
        if(core>=ubx::kDispatchReceiverBegin || core<ubx::kDispatchLocalBegin) {
            Finish();
            bs=storage_[offsetof(ubx::DispatchLaunchArgs,receiver)+offsetof(ubx::ReceiverLaunchArgs,bs)]
                .ReinterpretCast<uint32_t>().GetValue(0U);
        }
        return DispatchWorkspaceBytes(core,bs);
    }
    __aicore__ inline uint64_t EpochAddress() const {
        constexpr uint32_t receiver=offsetof(ubx::DispatchLaunchArgs,receiver);
        const uint64_t plan=Load<uint64_t>(receiver+offsetof(ubx::ReceiverLaunchArgs,planWorkspace));
        const uint32_t bs=storage_[receiver+offsetof(ubx::ReceiverLaunchArgs,bs)].ReinterpretCast<uint32_t>().GetValue(0U);
        return plan+ubx::ReceiverPlanBytes(bs)-32U;
    }
private:
    AscendC::LocalTensor<uint8_t> storage_;
    AscendC::TPipe& pipe_;
    int32_t ready_;
};
static_assert(sizeof(ubx::DispatchProfileArgs)==kDispatchArgumentBytes,"parameter snapshot covers profile envelope");
}

// EP32独立角色入口同样只接收本地路由契约，调用方提供完整Dispatch封套和轮次工作区。
extern "C" __global__ __aicore__ void ubx_dispatch_receiver(GM_ADDR argumentAddress) {
    const uint32_t core=AscendC::GetBlockIdx();
    if(core>=ubx::kReceiverCores) return;
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> arguments,buffer;
    // 参数快照单独分配；读到BS后才分配本核业务区，不先占用最大BS的UB。
    pipe.InitBuffer(arguments,kDispatchArgumentBytes);
    DispatchArguments parameters(arguments.Get<uint8_t>(),pipe);
    parameters.Begin<ubx::DispatchLaunchArgs>(argumentAddress);parameters.Finish();
    const auto args=parameters.Load<ubx::ReceiverLaunchArgs>(offsetof(ubx::DispatchLaunchArgs,receiver));
    const uint32_t bytes=ubx::ReceiverUbLayout(args.bs).bytes;
    pipe.InitBuffer(buffer,bytes+ubx::kVectorEpochBytes);const auto w=buffer.Get<uint8_t>();
    ubx::VectorEpoch epoch(w[bytes]);epoch.Begin(ubx::ReceiverEpochAddress(args));
    PrepareReceiverRoutes(parameters.Load<ubx::RouteSyncArgs>(offsetof(ubx::DispatchLaunchArgs,routes)),args,core,w,epoch);
    ReceiverDeviceIo io{w,&pipe,{args.coreStatus,core}};io.Init();
    ubx::RunReceiver(io,args,core,w,ubx::NoSenderProfile{},UINT32_MAX,&epoch);
}
extern "C" __global__ __aicore__ void ubx_dispatch_relay(GM_ADDR argumentAddress) {
    const uint32_t core=AscendC::GetBlockIdx();
    if(core>=ubx::kRelayCores) return;
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> buffer;
    pipe.InitBuffer(buffer,ubx::kRelayWorkspaceBytes+ubx::kVectorEpochBytes+kDispatchArgumentBytes);
    const auto w=buffer.Get<uint8_t>();
    DispatchArguments parameters(w[ubx::kRelayWorkspaceBytes+ubx::kVectorEpochBytes],pipe);
    parameters.Begin<ubx::DispatchLaunchArgs>(argumentAddress);parameters.Finish();
    const auto args=parameters.Load<ubx::RelayLaunchArgs>(offsetof(ubx::DispatchLaunchArgs,relay));
    const auto routes=parameters.Load<ubx::RouteSyncArgs>(offsetof(ubx::DispatchLaunchArgs,routes));
    ubx::VectorEpoch epoch(w[ubx::kRelayWorkspaceBytes]);epoch.Begin(parameters.EpochAddress());
    RelayDeviceIo io{w,&pipe};
    PrepareRelayRoutes(routes,args.rank,args.bs,core,w,epoch,io.routeSend);
    io.round={args.coreStatus,core};io.Init();
    ubx::RelayProfile profile{};
    const uint32_t status=ubx::RunRelay(io,args,core,w,profile,ubx::NoSenderProfile{},UINT32_MAX,&epoch);
    epoch.ReleaseJoin();SaveRelayProfile(io,args,core,w,profile,status);
}

// 完整 Dispatch 诊断：复用业务路径，轮末导出每核事件。
/* 功能：完整56核打点入口；共享真实规划/搬运/同步路径，测量结束后导出独占UB事件。 */
#include "ubx/dispatch_profile.h"
// 完整打点入口另含288 B独占轮次模板；Host封套不依赖设备Vector API。
static_assert(ubx::kReceiverWorkspaceBytes+ubx::kDispatchEventBytes+ubx::kVectorEpochBytes+kDispatchArgumentBytes<=248U*1024U,"receiver epoch/parameter UB budget");
static_assert(ubx::kLocalBatchTokens*ubx::kLocalSlotBytes==ubx::kRelayRoutesOffset,
    "local send slots fit before the relay planner");
static_assert(ubx::kRelayRoutesOffset+ubx::kLocalTokenOffset<=ubx::kRelayWorkspaceBytes,
    "local send planner fits after the shared slots");
static_assert(ubx::kRelayPlanIndices+kRoutePollBytes<=ubx::kRelayWorkspaceBytes,
    "relay route polling scratch fits the shared workspace");
static_assert(ubx::kRelayWorkspaceBytes+ubx::kDispatchRelayEventBytes+ubx::kVectorEpochBytes+kDispatchArgumentBytes<=248U*1024U,"relay epoch/parameter UB budget");
static_assert(SenderReceiveContextOffset(ubx::kMaxBs)+kRdmaContextBytes+ubx::kDispatchEventBytes+
    ubx::kVectorEpochBytes+kDispatchArgumentBytes<=248U*1024U,"sender and local receiver UB budget");
namespace {
// 编译期选择记录器；空记录器不读取detail字段，也不执行内部计时或事件写入。
__aicore__ inline void ConfigureDispatchTrace(ubx::NoSenderProfile&,DispatchArguments&) {}
__aicore__ inline void ConfigureDispatchTrace(DeviceSenderProfile& trace,DispatchArguments& parameters) {
    trace.relayWatchDetail=parameters.Load<uint64_t>(offsetof(ubx::DispatchProfileArgs,relayWatchDetail))!=0U;
}
// 两种计时入口共用同一业务和同步顺序；各核保有独占业务UB及epoch状态。
template<class Trace>
__aicore__ inline uint32_t RunDispatch(DispatchArguments& parameters,AscendC::TPipe& pipe,
    uint32_t core,const LocalRoundSync& round,Trace& trace,AscendC::TBuf<AscendC::QuePosition::VECCALC>& buffer) {
    const uint32_t bytes=parameters.WorkspaceBytes(core);
    pipe.InitBuffer(buffer,bytes+ubx::kVectorEpochBytes);const auto w=buffer.Get<uint8_t>();
    ubx::VectorEpoch epoch(w[bytes]);
    uint32_t status=0U;
    if(core>=ubx::kDispatchReceiverBegin) {
        ReceiverDeviceIo io{w,&pipe,round};io.Init();
        // 复用Host现有末轮detail开关；生产入口仍实例化空记录器。
        ConfigureDispatchTrace(trace,parameters);
        const auto args=parameters.Load<ubx::ReceiverLaunchArgs>(offsetof(ubx::DispatchLaunchArgs,receiver));
        epoch.Begin(parameters.EpochAddress());
        const uint32_t lane=core-ubx::kDispatchReceiverBegin;
        const auto routes=parameters.Load<ubx::RouteSyncArgs>(offsetof(ubx::DispatchLaunchArgs,routes));
        if(lane!=args.rank%ubx::kRanksPerServer) {
            const auto copies=parameters.Load<ubx::LocalRouteCopyArgs>(offsetof(ubx::DispatchLaunchArgs,localRoutes));
            const auto original=parameters.Load<uint64_t>(
                offsetof(ubx::DispatchLaunchArgs,sender)+offsetof(ubx::SenderWithLocalLaunchArgs,remote)
                +offsetof(ubx::SenderLaunchArgs,expertIds));
            const auto* targets=reinterpret_cast<const __gm__ uint64_t*>(copies.targets);
            PublishLocalRoute(original,targets[lane],args.bs,w,epoch,trace);
        }
        // AIV40在读取对端路由前完成本机组前缀，两个组的专家计数留在本核UB。
        if(lane==0U) ubx::receiver_plan::PublishDenseGroup(io,args,w,args.rank/ubx::kRanksPerServer,epoch,trace);
        ReadDispatchPeerRoute(routes,args.bs,lane,w,epoch,trace);
        const uint32_t source=(1U-args.rank/ubx::kRanksPerServer)*ubx::kRanksPerServer+lane;
        status=ubx::ReceiveDenseSource<true>(io,args,source,w,trace,epoch);
        trace.Mark(ubx::profile::RoundSyncBegin);
        io.WaitRound(status);
        trace.Mark(ubx::profile::RoundSyncEnd);
    } else if(core>=ubx::kDispatchLocalBegin) {
        parameters.Finish();
        ConfigureDispatchTrace(trace,parameters);
        epoch.Begin(parameters.EpochAddress());
        const bool localSender=core<ubx::kDispatchRelayBegin;
        const uint32_t relayWorker=localSender?
            ubx::kRelayCores+core-ubx::kDispatchLocalBegin:core-ubx::kDispatchRelayBegin;
        LocalSenderIo localIo{w[ubx::kRelayRoutesOffset],w,&epoch};
        if(localSender) {
            const auto local=parameters.Load<ubx::LocalSenderLaunchArgs>(
                offsetof(ubx::DispatchLaunchArgs,sender)+offsetof(ubx::SenderWithLocalLaunchArgs,local));
            ubx::SendLocalTokens(localIo,local,core-ubx::kDispatchLocalBegin,trace);
            localIo.FinishTokenLoads();
        }
        RelayDeviceIo io{w,&pipe};io.round=round;
        ubx::RelayProfile relay{};
        const auto args=parameters.Load<ubx::RelayLaunchArgs>(offsetof(ubx::DispatchLaunchArgs,relay));
        const auto routes=parameters.Load<ubx::RouteSyncArgs>(offsetof(ubx::DispatchLaunchArgs,routes));
        PrepareRelayRoutes(routes,args.rank,args.bs,relayWorker,w,epoch,io.routeSend,trace);
        ubx::PrepareRelayWork<ubx::kDispatchRelayWorkers>(io,args,relayWorker,w,relay,trace);
        if(localSender) {
            // planning不碰仍由MTE3读取的槽。复用槽和事件前消费本地发送的完成通知。
            trace.Mark(ubx::profile::LocalSenderDrainBegin);
            localIo.FinishTokenWrites();
            trace.Mark(ubx::profile::LocalSenderDrainEnd);
        }
        io.Init();
        status=ubx::RunPreparedRelay(io,args,relayWorker,w,relay,trace,UINT32_MAX,&epoch);
        epoch.ReleaseJoin();
    } else {
        ConfigureDispatchTrace(trace,parameters);
        const uint64_t epochAddress=parameters.EpochAddress();epoch.Begin(epochAddress);
        const auto args=parameters.Load<ubx::SenderLaunchArgs>(
            offsetof(ubx::DispatchLaunchArgs,sender)+offsetof(ubx::SenderWithLocalLaunchArgs,remote));
        const auto receiver=parameters.Load<ubx::ReceiverLaunchArgs>(offsetof(ubx::DispatchLaunchArgs,receiver));
        const auto routes=parameters.Load<ubx::LocalRouteCopyArgs>(offsetof(ubx::DispatchLaunchArgs,localRoutes));
        const uint32_t contextOffset=SenderReceiveContextOffset(receiver.bs);
        ReceiveLocalAfterSubmit<Trace> receive{receiver,routes,args.expertIds,core,w,pipe,epoch,trace};
        status=Send(args,core,w,trace,&epoch,
            receive,contextOffset,contextOffset-TILEXR_RDMA_DEVICE_SCRATCH_BYTES);
        epoch.Join();
        trace.Mark(ubx::profile::RoundSyncBegin);
        const auto scratch=w[kControlOffset];
        if(core==0U) CompleteRoundEpoch(round,status,epochAddress,epoch,scratch);
        else round.Wait(status,scratch);
        trace.Mark(ubx::profile::RoundSyncEnd);
        epoch.ReleaseJoin();
    }
    return status;
}
}
extern "C" __global__ __aicore__ void ubx_dispatch(GM_ADDR argumentAddress) {
    const uint32_t core=AscendC::GetBlockIdx();
    const LocalRoundSync round{0U,core};
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> arguments,buffer;
    pipe.InitBuffer(arguments,kDispatchArgumentBytes);
    DispatchArguments parameters(arguments.Get<uint8_t>(),pipe);
    parameters.Begin<ubx::DispatchLaunchArgs>(argumentAddress);
    ubx::NoSenderProfile trace;
    RunDispatch(parameters,pipe,core,round,trace,buffer);
}
extern "C" __global__ __aicore__ void ubx_dispatch_profile(GM_ADDR argumentAddress) {
    const uint32_t core=AscendC::GetBlockIdx();
    const LocalRoundSync round{0U,core};
    const uint32_t capacity=ubx::DispatchEventCapacity(core),eventBytes=capacity*16U;
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> arguments,events,buffer;
    pipe.InitBuffer(arguments,kDispatchArgumentBytes);pipe.InitBuffer(events,eventBytes);
    const auto eventStorage=events.Get<uint8_t>();
    ubx::SenderProfileRecord record{};
    DeviceSenderProfile trace{&record,eventStorage.ReinterpretCast<uint64_t>(),false,capacity};
    record.start=trace.Now();record.active=1U;trace.Mark(ubx::profile::CoreBegin);
    DispatchArguments parameters(arguments.Get<uint8_t>(),pipe);
    parameters.Begin<ubx::DispatchProfileArgs>(argumentAddress);
    const uint32_t status=RunDispatch(parameters,pipe,core,round,trace,buffer);
    trace.Mark(ubx::profile::CoreEnd);record.end=trace.Now();record.status=status;
    const auto w=buffer.Get<uint8_t>();
    // 输出结果和运行时状态由测试核验；不在kernel内增加跨核状态审计。
    WriteGm(parameters.Load<uint64_t>(offsetof(ubx::DispatchProfileArgs,events))+ubx::DispatchEventOffset(core),
        eventStorage,uint32_t(record.eventCount)*16U);
    SaveProfile(parameters.Load<uint64_t>(offsetof(ubx::DispatchProfileArgs,profiles))+uint64_t(core)*sizeof(record),record,w);
}

// 仅core_total：中间业务以NoSenderProfile实例化，只有这里的首尾读取系统计数器。
// 首尾位置与完整入口相同；末尾同步/epoch释放包含在内，32 B记录写回在end之后。
extern "C" __global__ __aicore__ void ubx_dispatch_core_total(GM_ADDR argumentAddress) {
    const uint32_t core=AscendC::GetBlockIdx();
    const LocalRoundSync round{0U,core};
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> arguments,buffer;
    pipe.InitBuffer(arguments,kDispatchArgumentBytes);
    const uint64_t start=AscendC::GetSystemCycle();
    DispatchArguments parameters(arguments.Get<uint8_t>(),pipe);
    parameters.Begin<ubx::DispatchProfileArgs>(argumentAddress);
    ubx::NoSenderProfile trace;
    const uint32_t status=RunDispatch(parameters,pipe,core,round,trace,buffer);
    const uint64_t end=AscendC::GetSystemCycle();
    const auto w=buffer.Get<uint8_t>();
    const auto words=w.ReinterpretCast<uint64_t>();
    words.SetValue(0U,start);words.SetValue(1U,end);words.SetValue(2U,status);words.SetValue(3U,1U);
    WriteGm(parameters.Load<uint64_t>(offsetof(ubx::DispatchProfileArgs,profiles))+
        uint64_t(core)*sizeof(ubx::CoreTotalRecord),w,sizeof(ubx::CoreTotalRecord));
}

// 测试审计：独立检查 Flag，不计入 Dispatch 业务窗口。
/* 功能：测试专用逐轮Flag审计；Dispatch之后、barrier之前执行，不进入算子计时。 */
extern "C" __global__ __aicore__ void ubx_dispatch_flag_audit(GM_ADDR arguments) {
    const auto* a=reinterpret_cast<const __gm__ ubx::DispatchFlagAuditArgs*>(arguments);
    const uint32_t core=AscendC::GetBlockIdx(),recvFlags=ubx::kExpertsPerRank*ubx::kRanks*a->bs*8U;
    const uint32_t upperBegin=recvFlags+a->lowerFlagCount;
    const uint32_t flags=upperBegin+a->upperFlagCount;
    const uint32_t begin=core*flags/ubx::kDispatchCores,end=(core+1U)*flags/ubx::kDispatchCores;
    const auto* relayOffsets=reinterpret_cast<const __gm__ uint32_t*>(a->relayFlagOffsets);
    AscendC::TPipe pipe;AscendC::TBuf<AscendC::QuePosition::VECCALC> buffer;pipe.InitBuffer(buffer,2112U);
    const auto w=buffer.Get<uint8_t>();uint64_t failures=0U;
    for(uint32_t first=begin;first<end;) {
        const bool recv=first<recvFlags,upper=first>=upperBegin;
        const uint32_t boundary=recv?recvFlags:(upper?flags:upperBegin);
        const uint32_t n=(end<boundary?end:boundary)-first,count=n<32U?n:32U;
        AscendC::Duplicate(w.ReinterpretCast<uint32_t>(),recv?0U:a->epoch,256U);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_MTE2>();
        if (recv) {
            // 最终接收区允许历史 epoch，按片 stride 批量采样。
            constexpr uint32_t stride=ubx::kFragmentBytes;
            AscendC::GlobalTensor<uint8_t> gm;
            gm.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(a->recv+uint64_t(first)*stride+480U),
                (count-1U)*stride+32U);
            AscendC::DataCopyPad(w,gm,AscendC::DataCopyExtParams{static_cast<uint16_t>(count),32U,stride-32U,0U,0U},
                AscendC::DataCopyPadExtParams<uint8_t>{false,0U,0U,0U});
        } else {
            // Host 按测试路由提供实际包尾。双包首槽的旧 Flag 位置属于 hidden。
            const uint64_t base=upper?a->upperSourceBuffer:a->relay;
            for (uint32_t i=0U;i<count;++i)
                CopyInGm(base+relayOffsets[first-recvFlags+i],w[i*ubx::kFlagBytes],ubx::kFlagBytes);
        }
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::MTE2_V>();
        if (recv)
            AscendC::Compares(w[1024U],w.ReinterpretCast<uint32_t>(),a->epoch+1U,AscendC::CMPMODE::LT,256U);
        else
            AscendC::Compares(w[1024U],w.ReinterpretCast<uint32_t>(),a->epoch,AscendC::CMPMODE::EQ,256U);
        AscendC::PipeBarrier<PIPE_V>();uint64_t valid=0U;
        AscendC::GatherMask(w[1088U].ReinterpretCast<uint32_t>(),w.ReinterpretCast<uint32_t>(),w[1024U].ReinterpretCast<uint32_t>(),
            true,256U,AscendC::GatherMaskParams{1U,1U,8U,0U},valid);
        TileXR::RdmaDeviceDetail::Sync<AscendC::HardEvent::V_S>();failures+=256U-valid;first+=count;
    }
    w.ReinterpretCast<uint64_t>().SetValue(0U,failures);WriteGm(a->errors+uint64_t(core)*32U,w,32U);
}
