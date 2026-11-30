# Migration validation

The initial native-device migration was validated on 2026-11-29. Local CPU checks used GCC 12.2.0 and Python 3.11.2;
the two-server hardware checks below tested the published implementation commit
`6863d3b1017e7870a10f69a937488ca13b5481fd`. Subsequent documentation updates do
not change the sources or build configuration used for that initial result.
The separate DeepEP device-API qualification is recorded at the end of this file.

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

## Initial native-device hardware results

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

## DeepEP device API validation

The new device implementation at `13eee615ad759cc3174e44ebb61c64e0fd681294`
passed the checks below on 2026-11-29, using the same two Ascend950PR hosts and
CANN 9.2.T101. All communication tests used DeepEP-owned kernel send, SGL,
poll and quiet operations. The standalone operator retains native Host QP/MR
creation; the independent API test uses actual SHMEM-created QP1/QP2 and
symmetric heap MRs. SHMEM QP0 remains SDK-owned.

- CPU: CTest 16/16; Python 48 tests and 27 subtests passed.
- Two-peer API: both directions passed 32 single-SGE writes and 32 four-SGE
  writes per peer, with payload verification and state continuation across four
  launches per stage. Single-SGE advances 32 SQ blocks; four-SGE advances 64.
  Synchronization uses the Host bootstrap barrier, with no SDK device send,
  completion, quiet or barrier call.
- Full BS32 smoke: all 32 ranks passed 10 warmup plus one measured round with
  independent raw output verification.
- Production: a separate build used `UBX_RDMA_CAPTURE_VIEW=OFF` and
  `UBX_USE_DEEPEP_RDMA=ON`. The controller checked the actual compile commands,
  matched all five artifact hashes between hosts, verified every output round
  against the existing independent oracle, checked queue completion and checked
  serial per-device occupancy before and after each case.

| Batch size | Ranks | Warmup + measured rounds per rank | Verified rank-rounds | Result |
| --- | --- | --- | --- | --- |
| 32 | 32 | 10 + 50 | 1,920 | Passed |
| 64 | 32 | 10 + 50 | 1,920 | Passed |
| 128 | 32 | 10 + 50 | 1,920 | Passed |

These results are bound to Cross-Zone task `ep32-production-qualification`,
iteration 1, event `green-a2d92c568c9c44a090e0a55a6fe06e00`, script commit
`09d2c99bb5ef6d247cd2682550afc788c73a5e8f`. API evidence is task
`ep32-scalar-api-after-cleanup`, event `green-497c56d3c8fc484ba927e91292df1c43`.
The isolated server root is `/root/deepep-rdma-13eee615ad75`; production output
is in `results/dispatch-deepep-rdma-production-bs{32,64,128}-01-host{0,1}`.

Before the alignment change, the full kernel failed with a Scalar address
exception. A separate line-table ELF had an identical executable section and
mapped the fault to `CompactWqeBatch` construction. Metadata, planning, actual
vector encoding and epoch preparation all passed isolated 1/56-AIV probes.
Removing `QueueState`'s type-level 64-byte alignment changed the local Scalar
frame and allowed the full kernel to pass. GM state addresses still require
64-byte alignment in both binding overloads, and state size/field offsets are
unchanged. This identifies a working local-layout change; it does not establish
that over-aligned C++ objects are generally unsupported by the compiler.

Temporary metadata/encoding probes were removed after diagnosis; the real
two-peer communication test remains. The original clock-aligned performance
numbers above describe commit `6863d3b`, not the new device-API implementation.
The new implementation also has synchronized performance measurements in
[the following section](#deepep-device-api-clock-aligned-performance).

### Final source qualification

After removing the temporary probes, final implementation commit
`b776d5d27f4fd394860e0aa2c8a238d2ae2b8fbe` rebuilt successfully on both hosts.
Its dispatch and round-barrier ELF hashes exactly match the qualified
`13eee61` production binaries. The new Host build and real SHMEM two-peer
API test also passed. The complete BS32/64/128 cases were then repeated on
these final artifacts, each with 32 ranks and 10 + 50 rounds: all 5,760
rank-rounds passed, with matching Host/device artifacts across both machines
and idle devices after each case. Diagnostic capture remained disabled.

Final evidence is Cross-Zone task `ep32-final-free-port-cases`, iteration 1,
event `green-eadad4c0a0704e3f91ca26d439422ac7`, script commit
`62282bd6f67be2ae618d9f0644cb84bdcbeb8d08`. Result directories are
`/root/deepep-rdma-b776d5d27f4f/results/dispatch-deepep-rdma-final-bs{32,64,128}-02-host{0,1}`.

Earlier attempts against these final binaries stopped during peer-memory
initialization (`507899`, driver SMM mapping `ret=8`) or before launch because
of occupied devices/ports. Those attempts remain recorded as failures, not
completed cases. The final successful run used the user's authorized NPU
workload cleanup, confirmed idle devices and port ranges available on both
hosts. It required no NPU reset or further operator changes.

## DeepEP device API clock-aligned performance

The same final device artifact at
`b776d5d27f4fd394860e0aa2c8a238d2ae2b8fbe` was measured on the two 16-device
Ascend950PR hosts with clock synchronization and `--profile-mode full`.
`UBX_USE_DEEPEP_RDMA=ON` and `UBX_RDMA_CAPTURE_VIEW=OFF` were checked from the
build configuration. The dispatch ELF SHA256 is
`625048bddb6521ff1cf91bfb7c183ee00cf03b6c9c24988dfc6b331587f5778d`.
The five Host/device artifact hashes match across the two machines. No operator
or compiled dispatch artifact changed for these measurements.

Each BS recalibrated the 16-rank local clocks and the two-host bridge in
isolated processes, using clock diagnostics SDK
`3c7195b5fc8bc1584fcb05f891bc32d07e359dff`. All local/bridge models were READY,
reported 1 GHz, contained at least four samples and covered at least 20 seconds.
The worker used those frozen models and `sleep_at` to target the same reference
millisecond on every rank, with 1 ms between rounds. Calibration processes had
exited before the dispatch workers launched.

All 32 ranks verified all 10 warmup and 30 measured rounds for each BS, totaling
3,840 verified rank-rounds. Each BS includes 53,760 measured AIV durations and
32 last-round traces. The hardware checks also confirmed that all devices were
idle after each case.

The timing boundary is unchanged from the previous synchronized measurement:
transform every AIV's start/end through the local and bridge models, then take
the earliest start to the latest end across all 32 ranks in each round. It
includes the kernel's final rendezvous and full instrumentation. Calibration,
`sleep_at`, Host initialization, Flag audit and the external round barrier are
excluded. Percentiles interpolate over the 30 measured rounds. All values below
are microseconds.

| Batch size | Global span mean | P50 | P95 | Min–max | Stddev | Mean rank entry spread | Maximum-rank CANN event mean |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 32 | 34.321 | 34.049 | 36.084 | 33.432–36.647 | 0.830 | 0.261 | 41.496 |
| 64 | 44.992 | 44.834 | 46.395 | 43.692–47.604 | 0.772 | 0.644 | 52.784 |
| 128 | 64.822 | 64.813 | 65.494 | 63.585–65.901 | 0.458 | 0.723 | 73.133 |

Compared with the earlier native-device migration on these same hosts, using
the same synchronized full-profile global-span definition:

| Batch size | Previous mean (`6863d3b`) | New API mean (`b776d5d`) | Difference | Change |
| --- | --- | --- | --- | --- |
| 32 | 32.156 | 34.321 | +2.165 | +6.73% |
| 64 | 41.525 | 44.992 | +3.467 | +8.35% |
| 128 | 62.404 | 64.822 | +2.418 | +3.87% |

These are measurements from separate runs with independently trained clock
models. The difference does not isolate the cost of a particular API operation.
Rank entry spread is relative to the clock models, not an independent bound on
absolute clock error. CANN events include launch/retirement and are reported
separately from the internal global span.

Evidence is bound to Cross-Zone tasks `ep32-rdma-clock-bs32`,
`ep32-rdma-clock-bs64` and `ep32-rdma-clock-bs128`, each iteration 1. Their result
events are `green-160fd144aaef497893d420628c04c58d`,
`green-9e2f12b017b54776868c03d0b3077877` and
`green-82de75c15c8742ba8a0de015cfd2ef4a`, respectively. The pinned operational
script commit is `1b6985d95ff0b22a895ecedcaba1e3d09a33e9e8`.
Server output is under
`/root/deepep-rdma-b776d5d27f4f/results/rdma-clock-full-bs{32,64,128}-01-host{0,1}`.

All 96 traces and their clock/core metadata were copied to the original green
computer, with archive and per-file SHA256 verification (300 data files).
Collection evidence is task `ep32-rdma-clock-traces`, event
`green-ec6e83d0557e45e4ad92d616b61843c9`, script commit
`6e15f6d1d0e9be67f217dfd0dfd740708076a863`. The green-local directory is
`D:\ChenBohao\02-TileXR\harness\plugins\cross-zone-development\.state\8e05b21d-d1d6-407d-b916-1902c06557d2\artifacts\ep32-rdma-clock-full-b776d5d`.

## Submission bookkeeping optimization: synchronized performance

Implementation `a6c557c4adeca7d6ce8dd839b70d4f55ea294a3b` was measured with
the same EP32 topology, clock SDK and full-profile global-span boundary described
above, using 10 warmup and 30 measured rounds per batch size. The changes reuse
one immutable QP/MR snapshot, start QP restoration before mask packing finishes,
save queue state once per submission, and remove redundant native-adapter cache
flushes and software counter mirrors. Other operators are unchanged.

The profile record now uses natural Scalar alignment instead of `alignas(32)`;
its 192-byte size, field offsets, GM allocation alignment and record stride are
unchanged. This restored usable profile timestamps in this build. It does not
establish a general compiler restriction on over-aligned objects. Timing
acceptance remains strict for all rounds, including warmups; the unsuccessful
serialization and staging workarounds were removed.

All times below are microseconds. These runs completed with clock alignment and
32 last-round traces per batch size.

| Batch size | Global span mean | P50 | P95 | Min–max | Stddev | Mean rank entry spread | Maximum-rank CANN event mean |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 32 | 35.971 | 36.025 | 38.259 | 33.708–38.709 | 1.232 | 0.201 | 43.701 |
| 64 | 43.914 | 43.824 | 45.019 | 42.673–46.703 | 0.705 | 0.570 | 51.277 |
| 128 | 63.925 | 63.894 | 64.949 | 62.673–65.478 | 0.674 | 0.391 | 71.592 |

For BS32, the unchanged `b776d5d` baseline was also remeasured in this session:
mean 33.957, P50 33.818, P95 34.795, standard deviation 0.592, rank entry spread
0.256 and maximum-rank CANN event mean 41.430. That measurement completed all
rounds; a subsequent occupancy check failed, so its saved timing records were
recovered without calibration or kernel relaunch. Evidence is task
`ep32-baseline-recover`, event `green-28274d4e45dd489c8c95ce333f0bf43d`, with
server results `baseline-clock-full-bs32-control-02-host{0,1}` under the baseline
root above.

| Batch size | Baseline mean | Optimized mean | Difference | Baseline provenance |
| --- | --- | --- | --- | --- |
| 32 | 33.957 | 35.971 | +2.014 | Fresh baseline control |
| 64 | 44.992 | 43.914 | -1.078 | Previous synchronized measurement |
| 128 | 64.822 | 63.925 | -0.897 | Previous synchronized measurement |

The measured benefit is mixed: BS64 and BS128 are faster in these separate runs,
while BS32 is slower. These observations do not establish a general speedup or
elimination of the fixed overhead, and they do not isolate individual changes.
Per the user's narrowed scope, this final measurement phase ran performance
cases only; no additional API, correctness or metadata-probe suites were run.

Performance evidence is bound to tasks `ep32-perf-natural-align`,
`ep32-opt-clock-bs64` and `ep32-opt-clock-bs128`, iteration 1, result events
`green-3df5378fede245eb913782bb4c717c0d`,
`green-bd3c17a69b0f4b448178569a0012718c` and
`green-31a551bd6526404b817d1c8bd31fb15a`. The BS64/128 operational script commit
is `a228d1ba85b2d529e305bd7390227f140d3b9a5b`. Server outputs are
`/root/deepep-rdma-a6c557c4adec/results/rdma-clock-full-bs{32,64,128}-01-host{0,1}`.

All 96 traces and clock/core metadata were collected on the original green
computer, with archive and per-file SHA256 verification of 300 data files.
Collection task `ep32-opt-clock-traces`, event
`green-a370063e0e9d4ec19316731164ad92d9`, used the same operational script commit.
The green-local directory is
`D:\ChenBohao\02-TileXR\harness\plugins\cross-zone-development\.state\8e05b21d-d1d6-407d-b916-1902c06557d2\artifacts\ep32-rdma-clock-full-a6c557c`.
