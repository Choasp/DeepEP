// Copyright (c) 2026, Lu Lu
#pragma once
#include <cstddef>
#include <deep_ep/comm/rdma_wire.hpp>
#include "tilexr_rdma_device_types.h"

namespace ubx {
#if defined(__CCE_AICORE__) || defined(__CCE__) || defined(__NPU_ARCH__)
__aicore__
#endif
inline deep_ep::rdma::Queue normalize_rdma_queue(const TileXRRDMADeviceView& view)
{
    const auto& q = view.queue;
    // Native resources allocate min(SQ-1,CQ-1,WR) records (usually8191).
    // DeepEP uses a power-of-two ring within that allocation, without enlarging it.
    uint32_t pending_capacity = 1;
    while (pending_capacity <= q.pendingCapacity / 2) pending_capacity *= 2;
    return deep_ep::rdma::Queue{
        q.sq, q.cq, q.state + offsetof(deep_ep::rdma::QueueState, sq_head),
        q.state + offsetof(deep_ep::rdma::QueueState, sq_completed),
        q.state + offsetof(deep_ep::rdma::QueueState, cq_completed),
        q.doorbell, q.sqDbr, q.cqDbr, q.pendingBatches,
        view.localAddress, view.localBytes, view.remoteAddress, view.remoteBytes,
        q.sqDepth, q.cqDepth, q.cqEntryBytes, pending_capacity, q.qpn,
        view.localKey, view.remoteKey, q.maxSendSge,
        uint32_t((q.sqDbValue >> 50) & 7U), uint32_t((q.sqDbValue >> 24) & 7U),
        uint32_t(q.dbMode == TILEXR_RDMA_DB_HARD), uint32_t((q.sqDbValue >> 53) & 127U)};
}
}  // namespace ubx
