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
        // Host keeps this view and its MRs immutable until all WRs complete.
        view_ = TileXR::RdmaDeviceDetail::LoadView(source);
        return Check(deep_ep::rdma::bind_queue(context_, normalize_rdma_queue(view_), view_.queue.state));
    }
    __aicore__ uint32_t FinishRestore()
    {
        return Check(context_.state.error);
    }
    __aicore__ uint32_t Restore(const __gm__ TileXRRDMADeviceView* source)
    {
        BeginRestore(source);
        return FinishRestore();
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
    __aicore__ void copy_sq(uint64_t address, uint32_t offset, uint32_t bytes)
    {
        // Native SQ/DBR bytes are written only through MTE3. The Scalar-owned
        // stop byte is separately cleaned/invalidated before this publication.
        // Match the native publication dependency; no Scalar dirty line follows
        // this MTE3 write. Completion is required before DB or scratch reuse.
        AscendC::GlobalTensor<uint8_t> target;
        target.SetGlobalBuffer(reinterpret_cast<__gm__ uint8_t*>(address), bytes);
        deep_ep::rdma::detail::sync<AscendC::HardEvent::S_MTE3>();
        AscendC::DataCopyPad(target, scratch_[offset], AscendC::DataCopyExtParams{1, bytes, 0, 0, 0});
        deep_ep::rdma::detail::sync<AscendC::HardEvent::MTE3_S>();
    }
    __aicore__ void publish_sq(const deep_ep::rdma::Queue& queue, uint32_t head)
    {
        if (!queue.pi_on_chip) {
            write_word(384, deep_ep::rdma::be32(head));
            copy_sq(queue.sq_doorbell_record, 384, 4);
        }
        // normalize_rdma_queue aliases software counters into private state.
        // post_send_batch already advanced that state; Save persists it once.
        ring_sq_doorbell(queue, head);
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
    __aicore__ void publish_completion(const deep_ep::rdma::Queue& queue, uint32_t, uint32_t cq_tail)
    {
        trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::PollEnd);
        trace_.Mark(uint32_t(TileXR::RdmaWire::TaskPipelineEvent::PollSummary),
                    polls_ & 65535U, (polls_ >> 16) & 255U, polls_ >> 24);
        write_word(384, deep_ep::rdma::be32(cq_tail & 0xffffffU));
        copy_sq(queue.cq_doorbell_record, 384, 4);
        trace_.Mark(TileXR::RdmaWire::TaskPipelineEvent::RetireEnd);
        polling_ = false;
        polls_ = 0;
    }
    __aicore__ void quiet()
    {
        auto& q = context_.Queue();
        const auto status = deep_ep::rdma::quiet(q.queue, q.state, *this, 10000000);
        // The owning dispatch/route caller saves once after quiet. Check still
        // persists a failed queue before trapping.
        context_.Check(status);
    }
    __aicore__ uint32_t post_send(uint64_t remote_offset, uint64_t local_offset, uint32_t bytes)
    {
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
