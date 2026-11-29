# Migration validation

Validated on 2026-11-29. Local CPU checks used GCC 12.2.0 and Python 3.11.2;
the two-server hardware checks below tested the published implementation commit
`6863d3b1017e7870a10f69a937488ca13b5481fd`. Subsequent documentation updates do
not change the tested sources or build configuration.

- Root standalone mode configured and built with
  `DEEPEP_BUILD_UBX_DISPATCH_ONLY=ON`, `UBX_BUILD_ASCEND=OFF`,
  `BUILD_TESTING=ON`, `CMAKE_CXX_FLAGS=-fno-strict-aliasing`.
- CTest: 15/15 passed. Existing checks cover EP32 routing, WQE encoding,
  relay/receiver behavior, raw output fixtures, kernel CPU substitutes and
  Host launch ABI. The new native transport check compiles the actual facade,
  socket bootstrap and transport code with CPU ACL/IPC declarations; it checks
  allocation ownership, published CommArgs and cleanup after partial init.
  Its verbs provider is deliberately unavailable, so it does not test NDA QPs.
- Python: `pytest -q experiments/ubx_dispatch/tests` passed 48 tests and
  27 subtests, including fixture integrity and trace/controller checks.
- Provenance: all 55 imported kernel/helper/ABI files and all 11 selected native
  runtime files match the fixed revisions and SHA256 entries in `upstream.json`.
- Independent review found the CANN ACL link-path issue and a live-source-copy
  mismatch; both were corrected. Final review found no outstanding confirmed
  defect. Hardware validation was completed afterward as recorded below.
- All configured pre-commit hooks pass for the task files. The requested
  full-repository run also examines unmodified upstream files. The same failures
  were reproduced in a separate clean checkout of base `433ecd2`: end-of-file,
  Ruff (8 errors), Ruff formatting, clang-format and spelling warnings in MegaMoE JIT.
  Unrelated automatic formatting changes were discarded from this branch.

## Hardware results

Both x86_64 hosts have 16 Ascend950PR devices, CANN 9.2.T101, driver software
25.9.0.1 and firmware 7.0.9.10.200. Source was fetched on the workstation and
uploaded with SCP; both hosts compiled the standalone Host libraries, worker and
device objects successfully. All five artifact hashes match between the hosts.

| Batch size | Ranks | Warmup + measured rounds per rank | Verified rank-rounds | Result |
| --- | --- | --- | --- | --- |
| 32 | 32 | 10 + 50 | 1,920 | Passed |
| 64 | 32 | 10 + 50 | 1,920 | Passed |
| 128 | 32 | 10 + 50 | 1,920 | Passed |

These runs used `--profile-mode none`. The existing independent oracle verified
every round's raw output and metadata, and the runner checked payload/route queue
completion. This exercises each host's 16-rank IPC mappings and cross-host native
RDMA. Serial per-device occupancy checks found all devices idle before and after
each case. The short BS32 smoke test also passed 11 rounds on all 32 ranks.

The worker loaded `libdeepep_ep32_transport.so` from this build. Its dependency
check found no unresolved library and no external `libtile-comm.so` dependency.
Successful compilation and execution used the original implementation commit;
the following setup corrections required no operator or transport source changes:

- PCI proximity did not identify usable NICs for NDA MR registration on these
  hosts. A 2 MiB allocation and native bootstrap MR probe checked all 256
  device/NIC combinations across the two hosts. On both hosts, devices 0–3 can
  register through NIC0/1, devices 4–7 through NIC2/3, devices 8–11 through NIC4/5,
  and devices 12–15 through NIC6/7. Other combinations returned `errno=14`.
  The tests assigned devices 0–15 to `hrn5_0, hrn5_0, hrn5_1, hrn5_1, ...,
  hrn5_7, hrn5_7`.
- Automatic GID selection chose link-local IPv6 GID0 and QP RTR timed out with
  `errno=110`. Explicit IPv4 RoCEv2 GIDs established the connection: index 1 on
  host0 and index 2 on host1. Set `TILEXR_RDMA_GID_INDEX` independently per host;
  discover the actual table rather than assuming the indices match.
- Concurrent occupancy queries produced indeterminate results; qualification
  used serial queries. A separate attempt stopped at an occupied TCP port before
  the second host launched. The successful cases used distinct available ports.

Successful hardware evidence is bound to Cross-Zone task `ep32-full-validation`,
iteration 2, event `green-b94f40331fb8480e8549846dd8c30b28`, using operational-script
commit `5cf951b878b349e99079a1532bcbbab9f8ee99ea`. Server result directories are
`results/validation-bs{32,64,128}-native-02-host{0,1}` under the isolated build root.

| Artifact | SHA256 on both hosts |
| --- | --- |
| libdeepep_ep32_transport.so | `4ddbdebc5f7d0797fc2383c31b4620d5afb80528850e57cc4dc962cbeb2e9a60` |
| libubx_dispatch_host.so | `c30b8abb26e34e11f7c194f271c1742285445598d1b2f8f6d98a07c55e75cbe6` |
| ubx_dispatch_hardware_ep32 | `e868110b9f00a8d2f99590a5301897d58d7e9faf64802fd91fa367103c947508` |
| ubx_dispatch_ep32.o | `b87fd3bb847ba93455e4c381c808607b818763ee9947b5ff929bfc8837ddc1c9` |
| ubx_dispatch_round_barrier.o | `f11f34cdb9a649bd23ab0b42a569527766e2628a1cf374541ede6f1f62c0223e` |

## Clock-aligned full profiling

The same implementation commit was measured with `--profile-mode full`, 10
warmup rounds and 30 measured rounds per batch size. All 32 ranks verified all
40 rounds for BS32, BS64 and BS128: 3,840 verified rank-rounds in total. Each case
contains 53,760 measured AIV durations (32 ranks × 56 AIVs × 30 rounds) and 32
last-round traces. All requested cases passed; post-run device occupancy checks
also passed.

Clock synchronization used the original standalone calibration tools from
operator `8d22660` and the isolated TileXR diagnostics SDK at
`3c7195b5fc8bc1584fcb05f891bc32d07e359dff`. Those processes train each host's
16-rank MTE clock models and a two-host RDMA bridge model, then exit. The dispatch
worker continues to load the migrated transport, not the diagnostics runtime.
Each model was READY, had a training span of at least 20 seconds and at least
four samples, and reported 1 GHz. The worker uses those frozen models and
`sleep_at` to target the same reference-clock millisecond on every rank; measured
round targets are 1 ms apart. Output verification and trace validation remain on.

The global span below transforms the earliest AIV start and latest AIV end on
each rank through its local and bridge models, then subtracts the earliest start
from the latest end across all 32 ranks. AIV durations include the kernel's final
rendezvous. Calibration, `sleep_at`, Host setup, Flag audit and the external round
barrier are excluded. Values are microseconds; percentiles use linear
interpolation over the 30 measured rounds.

| Batch size | Global span mean | Global span P95 | Global span min–max | Global span stddev | Maximum AIV duration per round, mean |
| --- | --- | --- | --- | --- | --- |
| 32 | 32.156 | 33.078 | 31.387–33.153 | 0.430 | 31.780 |
| 64 | 41.525 | 42.812 | 40.640–43.073 | 0.629 | 41.138 |
| 128 | 62.404 | 65.681 | 60.692–67.687 | 1.583 | 61.871 |

Rank entry spread means the difference between the earliest and latest rank's
first AIV start in a round, after clock correction. It is model-relative evidence
of entry alignment, not an independent bound on absolute clock error.

| Batch size | Rank entry spread mean | Rank entry spread maximum | Maximum CANN event duration per round, mean |
| --- | --- | --- | --- |
| 32 | 0.242 | 0.299 | 39.924 |
| 64 | 0.392 | 0.717 | 49.623 |
| 128 | 0.531 | 0.702 | 70.240 |

The CANN event interval includes launch/retirement around the kernel, so it is a
different measurement from the internal AIV interval. The earlier unsynchronized
production runs had per-round maximum-rank event means of 41.553, 48.500 and
69.362 us for BS32/64/128. Comparing those numbers directly with the synchronized
internal spans would mix both instrumentation and timing boundaries; it does not
establish a speedup or profiling overhead.

Evidence is bound to Cross-Zone task `ep32-clock-performance`, iteration 1, event
`green-20f93ba28a7e4e97b6fdba4e3bbca566`, operational-script commit
`882a9af715eab14c3427d0e48d25d8d7c9b458e2`. Per-rank records, frozen models,
traces and compact host measurements remain in
`results/clock-full-bs{32,64,128}-01-host{0,1}` under the isolated migration root.
No operator source or compiled dispatch artifact was changed for these runs.

The original TileXR operator and runtime have also compiled on both hosts, but
have not been benchmarked there; performance parity remains unmeasured. The
`core-total` profiling variant was compiled but not executed. DeepEP tensor/handle
output adaptation and combine remain outside this migration phase.
