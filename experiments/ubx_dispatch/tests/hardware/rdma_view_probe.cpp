// Copyright (c) 2026, Lu Lu
// Exercise the real adapter's metadata path without submitting any NIC work.
#include "tilexr_rdma_write_tasks.h"
#include "ubx/deepep_rdma.h"
#include "ubx/rdma_view_probe.h"
#include "ubx/vector_sender_plan.h"
#include "ubx/compact_wqe.h"
#include "ubx/vector_epoch.h"

namespace {
constexpr uint32_t kMaskOffset = ubx::kFullRouteBytes;
constexpr uint32_t kRecordsOffset = kMaskOffset + ubx::kVectorPlanBytes;
constexpr uint32_t kContextOffset = kRecordsOffset + ubx::kMaxTasks * sizeof(ubx::SendTask) + 512;
constexpr uint32_t kWireOffset = kContextOffset + 1024;
constexpr uint32_t kEpochCopyOffset = kWireOffset + 1024;
constexpr uint32_t kEpochOffset = kWireOffset + 2048;

__aicore__ inline void FinishSnapshot(__gm__ ubx::RdmaViewProbeResult* output, uint32_t stage)
{
    output->snapshots[stage].stage = stage;
    output->snapshots[stage].stamp = ubx::kRdmaViewStamp + stage;
    deep_ep::rdma::detail::flush(reinterpret_cast<uint64_t>(&output->snapshots[stage]), 64);
    output->completed = stage + 1;
    deep_ep::rdma::detail::flush(reinterpret_cast<uint64_t>(output), 64);
}

__aicore__ inline void SnapshotView(__gm__ ubx::RdmaViewProbeResult* output, uint32_t stage,
                                    const TileXRRDMADeviceView& view)
{
    auto& record = output->snapshots[stage];
    record.local_address = view.localAddress;
    record.local_bytes = view.localBytes;
    record.remote_address = view.remoteAddress;
    record.remote_bytes = view.remoteBytes;
    record.local_key = view.localKey;
    record.remote_key = view.remoteKey;
    record.qpn = view.queue.qpn;
    record.state_address = view.queue.state;
    FinishSnapshot(output, stage);
}

__aicore__ inline void SnapshotRaw(__gm__ ubx::RdmaViewProbeResult* output, uint64_t address)
{
    deep_ep::rdma::detail::flush(address, sizeof(TileXRRDMADeviceView));
    const auto* words = reinterpret_cast<const __gm__ volatile uint64_t*>(address);
    const auto* narrow = reinterpret_cast<const __gm__ volatile uint32_t*>(address);
    auto& record = output->snapshots[0];
    record.local_address = words[1];
    record.local_bytes = words[2];
    record.remote_address = words[3];
    record.remote_bytes = words[4];
    record.local_key = narrow[10];
    record.remote_key = narrow[11];
    record.qpn = narrow[28];
    record.state_address = words[11];
    FinishSnapshot(output, 0);
}

__aicore__ inline void SnapshotQueue(__gm__ ubx::RdmaViewProbeResult* output, uint32_t stage,
                                     const deep_ep::rdma::QueueContext& context)
{
    auto& record = output->snapshots[stage];
    record.local_address = context.queue.local_address;
    record.local_bytes = context.queue.local_bytes;
    record.remote_address = context.queue.remote_address;
    record.remote_bytes = context.queue.remote_bytes;
    record.local_key = context.queue.local_key;
    record.remote_key = context.queue.remote_key;
    record.qpn = context.queue.qpn;
    record.state_address = context.state_address;
    FinishSnapshot(output, stage);
}
}  // namespace

extern "C" __global__ __aicore__ void deepep_rdma_view_probe(__gm__ ubx::RdmaViewProbeArgs* args)
{
    const uint32_t core = AscendC::GetBlockIdx();
    if (core >= args->cores) return;
    AscendC::TPipe pipe;
    AscendC::TBuf<AscendC::TPosition::VECCALC> buffer;
    pipe.InitBuffer(buffer, 192 * 1024);
    const auto workspace = buffer.Get<uint8_t>();
    auto* output = reinterpret_cast<__gm__ ubx::RdmaViewProbeResult*>(args->result) + core;
    const uint64_t sourceAddress = args->view + uint64_t(core) * sizeof(TileXRRDMADeviceView);
    const auto* source = reinterpret_cast<const __gm__ TileXRRDMADeviceView*>(sourceAddress);
    SnapshotRaw(output, sourceAddress);
    const auto loaded = TileXR::RdmaDeviceDetail::LoadView(source);
    SnapshotView(output, 1, loaded);
    ubx::VectorEpoch epoch(workspace[kEpochOffset]);
    if (args->mode == 4) epoch.Begin(loaded.localAddress);

    if (args->mode) {
        AscendC::GlobalTensor<uint32_t> routes;
        routes.SetGlobalBuffer(reinterpret_cast<__gm__ uint32_t*>(args->routes), 32 * ubx::kTopK);
        deep_ep::rdma::detail::sync<AscendC::HardEvent::S_MTE2>();
        AscendC::DataCopyPad(workspace.ReinterpretCast<uint32_t>(), routes,
                             AscendC::DataCopyExtParams{1, 32 * ubx::kTopK * 4, 0, 0, 0},
                             AscendC::DataCopyPadExtParams<uint32_t>{false, 0, 0, 0});
        deep_ep::rdma::detail::sync<AscendC::HardEvent::MTE2_V>();
        ubx::CompareRouteMasks(32, 16, args->mode >= 3 ? 8 : 4, workspace.ReinterpretCast<uint32_t>(),
                               workspace[kMaskOffset]);
    }
    uint32_t count = 0;
    if (args->mode >= 2)
        ubx::PackFullMasks(32, workspace[kMaskOffset], workspace[kRecordsOffset].ReinterpretCast<uint32_t>(), count);

    ubx::DispatchRdmaContext context(workspace[kContextOffset]);
    context.BeginRestore(source);
    SnapshotView(output, 2, context.View());
    SnapshotQueue(output, 3, context.Queue());
    if (args->mode == 1)
        ubx::PackFullMasks(32, workspace[kMaskOffset], workspace[kRecordsOffset].ReinterpretCast<uint32_t>(), count);
    output->reserved = count;
    SnapshotView(output, 4, context.View());
    SnapshotQueue(output, 5, context.Queue());
    context.FinishRestore();
    if (args->mode >= 3) {
        // The failing full-kernel PC maps to this same value-copy constructor.
        // Encoding writes UB only; this probe never publishes or rings a NIC.
        auto config = ubx::SenderConfig{0, 32, {0, 114688, 118784, 119808, 0, 131072}};
        int32_t epochReady = -1;
        if (args->mode == 4) {
            config.layout.epochFlags += uint64_t(core) * ubx::kFlagBytes;
            epoch.Copy(workspace[kEpochCopyOffset].ReinterpretCast<uint32_t>(), 8);
            epochReady = GetTPipePtr()->AllocEventID<AscendC::HardEvent::V_MTE3>();
            AscendC::SetFlag<AscendC::HardEvent::V_MTE3>(epochReady);
            AscendC::WaitFlag<AscendC::HardEvent::V_MTE3>(epochReady);
            AscendC::GlobalTensor<uint8_t> target;
            target.SetGlobalBuffer(
                reinterpret_cast<__gm__ uint8_t*>(context.View().localAddress + config.layout.epochFlags), 32);
            AscendC::DataCopyPad(target, workspace[kEpochCopyOffset], AscendC::DataCopyExtParams{1, 32, 0, 0, 0});
        }
        const auto records = workspace[kRecordsOffset].ReinterpretCast<uint32_t>();
        const auto owned = ubx::OwnedTasks(count, 0);
        ubx::CompactWqeBatch batch(config, records, owned, workspace[kWireOffset]);
        TileXR::RdmaWire::NullTaskTrace trace;
        uint32_t unusedIo = 0;
        batch.Encode(unusedIo, context.View(), 0, 0, trace);
        AscendC::GlobalTensor<uint8_t> target;
        target.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(output->wire), 128);
        AscendC::DataCopyPad(target, workspace[kWireOffset + TileXR::RdmaWire::kPipelineWqeOffset],
                             AscendC::DataCopyExtParams{1, 128, 0, 0, 0});
        deep_ep::rdma::detail::sync<AscendC::HardEvent::MTE3_S>();
        if (epochReady >= 0) {
            GetTPipePtr()->ReleaseEventID<AscendC::HardEvent::V_MTE3>(epochReady);
            epoch.ReleaseInput();
        }
    }
    SnapshotView(output, 6, context.View());
    context.Save();
}
