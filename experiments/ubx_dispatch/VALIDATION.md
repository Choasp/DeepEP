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

Latency and performance parity have not been qualified: these correctness runs
used the supplied 1 GHz tick conversion without a fresh clock calibration or a
same-host comparison against the original TileXR build. Profiling variants were
compiled but not executed. DeepEP tensor/handle output adaptation and combine
remain outside this migration phase.
