# Migration validation

Validated locally on 2026-11-29 with GCC 12.2.0 and Python 3.11.2.
These are CPU results, not a hardware qualification.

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
  defect, with hardware validation still required.
- All configured pre-commit hooks pass for the task files. The requested
  full-repository run also examines unmodified upstream files. The same failures
  were reproduced in a separate clean checkout of base `433ecd2`: end-of-file,
  Ruff (8 errors), Ruff formatting, clang-format and spelling warnings in MegaMoE JIT.
  Unrelated automatic formatting changes were discarded from this branch.

Not yet validated: real CANN/ibv_extend Host and device compilation, installed
library loading, 16-rank IPC mapping on each host, all 32 ranks' RDMA completion,
BS32/64/128 hardware output correctness, and latency. The local machine lacks
CANN; server access is waiting for the user's blue/green coordination setup.
After access is established, transfer this repository/dependencies from the
workstation and run the README's two-server validation before claiming success.
