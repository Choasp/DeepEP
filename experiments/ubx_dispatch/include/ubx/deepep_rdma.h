// Copyright (c) 2026, Lu Lu
// EP32 adapter: preserve the existing Host resource descriptors and vector WQE
// encoder; all device queue publication/completion uses DeepEP's RDMA layer.
#pragma once
#include <deep_ep/comm/rdma.hpp>
#include "tilexr_rdma_device.h"
#include "ubx/rdma_binding.h"

namespace ubx {
class DispatchRdmaContext {
public:
    __aicore__ DispatchRdmaContext() {}
    __aicore__ explicit DispatchRdmaContext(const AscendC::LocalTensor<uint8_t>&) {}
    __aicore__ uint32_t BeginRestore(const __gm__ TileXRRDMADeviceView* source)
    {
        source_ = source;
        view_ = TileXR::RdmaDeviceDetail::LoadView(source);
        return Check(deep_ep::rdma::bind_queue(context_, normalize_rdma_queue(view_), view_.queue.state));
    }
    __aicore__ uint32_t FinishRestore()
    {
        Check(context_.state.error);
        RefreshMemory();
        return 0;
    }
    __aicore__ uint32_t Restore(const __gm__ TileXRRDMADeviceView* source)
    {
        BeginRestore(source);
        return FinishRestore();
    }
    __aicore__ void RefreshMemory()
    {
        // The Host descriptor remains immutable through quiet. Load its MR
        // fields at use rather than keeping a scalar snapshot across planning.
        const auto* source = reinterpret_cast<const __gm__ volatile TileXRRDMADeviceView*>(source_);
        auto& queue = context_.queue;
        if (source->queue.state != context_.state_address || source->queue.qpn != queue.qpn ||
            source->queue.sq != queue.sq || source->queue.cq != queue.cq)
            Check(deep_ep::rdma::Status::protocol_error);
        queue.local_address = source->localAddress;
        queue.local_bytes = source->localBytes;
        queue.remote_address = source->remoteAddress;
        queue.remote_bytes = source->remoteBytes;
        queue.local_key = source->localKey;
        queue.remote_key = source->remoteKey;
        view_.localAddress = queue.local_address;
        view_.localBytes = queue.local_bytes;
        view_.remoteAddress = queue.remote_address;
        view_.remoteBytes = queue.remote_bytes;
        view_.localKey = queue.local_key;
        view_.remoteKey = queue.remote_key;
    }
    __aicore__ uint32_t Save()
    {
        deep_ep::rdma::detail::save_state(context_.state_address, context_.state);
        return uint32_t(context_.state.error);
    }
    __aicore__ const TileXRRDMADeviceView& View() const { return view_; }
    __aicore__ deep_ep::rdma::QueueContext& Queue() { return context_; }
    __aicore__ uint32_t Check(deep_ep::rdma::Status status)
    {
        if (status != deep_ep::rdma::Status::success) {
            context_.state.error = status;
            if (context_.state_address) Save();
            trap();
        }
        return uint32_t(status);
    }

private:
    TileXRRDMADeviceView view_{};
    deep_ep::rdma::QueueContext context_{};
    const __gm__ TileXRRDMADeviceView* source_ = nullptr;
};

template <class Trace>
class DispatchRdmaIo : public deep_ep::rdma::detail::DeviceIo {
public:
    __aicore__ DispatchRdmaIo(DispatchRdmaContext& context, const AscendC::LocalTensor<uint8_t>& scratch,
                             Trace& trace)
        : DeviceIo(scratch), context_(context), trace_(trace) {}

    template <class Batch, class BatchTrace>
    __aicore__ uint32_t PostPrepared(const TileXRRDMADeviceView& view, uint32_t count, uint32_t blocks,
                                    const Batch& batch, BatchTrace& trace)
    {
        if (!count) return 0;
        (void)view;
        context_.RefreshMemory();
        const auto& memory = context_.View();
        auto& q = context_.Queue();
#ifdef UBX_RDMA_CAPTURE_VIEW
        q.state.reserved[2] = memory.localAddress;
        q.state.reserved[3] = (uint64_t(memory.localKey) << 32) | memory.remoteKey;
#endif
        batch.Encode(*this, memory, q.state.sq_head, q.state.wr_head, trace);
        context_.Check(deep_ep::rdma::post_send_batch(q.queue, q.state, *this,
                                                    TileXR::RdmaWire::kPipelineWqeOffset, count, blocks));
        return 0;
    }
    __aicore__ void read_cqe(uint64_t address)
    {
        if (!polling_) {
            polling_ = true;
            trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::PollBegin);
        }
        ++polls_;
        DeviceIo::read_cqe(address);
    }
    __aicore__ void publish_completion(const deep_ep::rdma::Queue& queue, uint32_t sq_tail, uint32_t cq_tail)
    {
        trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::PollEnd);
        trace_.Mark(uint32_t(TileXR::RdmaWire::TaskPipelineEvent::PollSummary),
                    polls_ & 65535U, (polls_ >> 16) & 255U, polls_ >> 24);
        DeviceIo::publish_completion(queue, sq_tail, cq_tail);
        trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::RetireEnd);
        polling_ = false;
        polls_ = 0;
    }
    __aicore__ void quiet()
    {
        auto& q = context_.Queue();
        const auto status = deep_ep::rdma::quiet(q.queue, q.state, *this, 10000000);
        context_.Save();
        context_.Check(status);
    }
    __aicore__ uint32_t post_send(uint64_t remote_offset, uint64_t local_offset, uint32_t bytes)
    {
        context_.RefreshMemory();
        auto& q = context_.Queue();
        return context_.Check(deep_ep::rdma::post_send(q.queue, q.state, *this, remote_offset,
                                                       local_offset, bytes));
    }

private:
    DispatchRdmaContext& context_;
    Trace& trace_;
    uint32_t polls_ = 0;
    bool polling_ = false;
};
}  // namespace ubx
