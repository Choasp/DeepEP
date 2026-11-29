// Copyright (c) 2026, Lu Lu
#pragma once
#include <deep_ep/comm/rdma_wire.hpp>

namespace ubx {
constexpr uint32_t kRdmaProbeRegionBytes = 65536;
constexpr uint32_t kRdmaProbeSourceStride = 1024;
constexpr uint32_t kRdmaProbeTargetOffset = 32768;
constexpr uint32_t kRdmaProbeTransferBytes = 256;
constexpr uint32_t kRdmaProbeSgeOffsets[4] = {0, 256, 512, 768};
constexpr uint32_t kRdmaProbeSgeBytes[4] = {32, 64, 32, 128};

struct RdmaProbeArgs {
    uint64_t region, state, pending, result;
    uint32_t peer, qp_idx, num_sges, first, count, gid_index;
};
struct alignas(64) RdmaProbeResult {
    deep_ep::rdma::QueueState state;
    uint32_t status, qpn, sq_depth, cq_depth;
};
}  // namespace ubx
