// Copyright (c) 2026, Lu Lu
#pragma once
#include <cstdint>

namespace ubx {
struct RdmaViewProbeArgs {
    uint64_t view, routes, result;
    uint32_t mode, reserved;
};
struct RdmaViewSnapshot {
    uint64_t local_address, local_bytes, remote_address, remote_bytes;
    uint32_t local_key, remote_key, qpn, stage;
    uint64_t state_address, stamp;
};
constexpr uint32_t kRdmaViewSnapshots = 7;
constexpr uint64_t kRdmaViewStamp = 0x4d52564945570000ULL;
struct RdmaViewProbeResult {
    uint32_t completed, reserved;
    uint64_t padding[7];
    RdmaViewSnapshot snapshots[kRdmaViewSnapshots];
    uint32_t wire[32];
};
static_assert(sizeof(RdmaViewSnapshot) == 64, "MR snapshot ABI");
static_assert(sizeof(RdmaViewProbeResult) == 640, "MR probe result ABI");
}  // namespace ubx
