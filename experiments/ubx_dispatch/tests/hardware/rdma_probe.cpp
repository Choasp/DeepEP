// Copyright (c) 2026, Lu Lu
// One AIV owns QP1 (single SGE) or QP2 (four SGEs); QP0 remains SDK-owned.
#include <deep_ep/comm/rdma.hpp>
#include "ubx/rdma_probe.h"

extern "C" __global__ __aicore__ void deepep_rdma_probe(__gm__ ubx::RdmaProbeArgs* args)
{
    AscendC::TPipe pipe;
    AscendC::TBuf<AscendC::TPosition::VECCALC> buffer;
    pipe.InitBuffer(buffer, deep_ep::rdma::kScratchBytes);
    const auto scratch = buffer.Get<uint8_t>();
    deep_ep::rdma::QueueContext context{};
    auto status =
        deep_ep::rdma::bind_queue(context, args->peer, args->qp_idx, reinterpret_cast<__gm__ uint8_t*>(args->region),
                                  ubx::kRdmaProbeRegionBytes, reinterpret_cast<__gm__ uint8_t*>(args->region),
                                  ubx::kRdmaProbeRegionBytes, args->state, args->pending, args->gid_index);
    for (uint32_t i = 0; i < args->count && status == deep_ep::rdma::Status::success; ++i) {
        const uint32_t packet = args->first + i;
        const uint64_t source = uint64_t(packet) * ubx::kRdmaProbeSourceStride;
        const uint64_t target = ubx::kRdmaProbeTargetOffset + uint64_t(packet) * ubx::kRdmaProbeTransferBytes;
        if (args->num_sges == 1) {
            status = deep_ep::rdma::post_send(context, target, source, ubx::kRdmaProbeTransferBytes, scratch);
        } else if (args->num_sges == 4) {
            deep_ep::rdma::Sge sges[4];
            for (uint32_t j = 0; j < 4; ++j)
                sges[j] = {source + ubx::kRdmaProbeSgeOffsets[j], ubx::kRdmaProbeSgeBytes[j], 0};
            status = deep_ep::rdma::post_send_sgl(context, target, sges, 4, scratch);
        } else {
            status = deep_ep::rdma::Status::invalid;
        }
    }
    if (status == deep_ep::rdma::Status::success) {
        status = deep_ep::rdma::poll_completion(context, scratch);
        if (status == deep_ep::rdma::Status::pending || status == deep_ep::rdma::Status::success)
            status = deep_ep::rdma::quiet(context, scratch);
    }
    auto* result = reinterpret_cast<__gm__ ubx::RdmaProbeResult*>(args->result);
    deep_ep::rdma::detail::save_state(args->result, context.state);
    result->status = uint32_t(status);
    result->qpn = context.queue.qpn;
    result->sq_depth = context.queue.sq_depth;
    result->cq_depth = context.queue.cq_depth;
    deep_ep::rdma::detail::flush(args->result, sizeof(ubx::RdmaProbeResult));
}
