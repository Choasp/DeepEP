# EP32 native dispatch

This experiment runs the migrated UBX dispatch through a direct C Host interface.
It preserves EP32 (two servers, 16 NPUs each), 384 experts, TopK=8, BS32/64/128,
56 AIV roles, the two payload landing groups and replicate4 route exchange.
It uses DeepEP-owned device RDMA publication, completion and quiet operations,
and builds its native verbs/ibv_extend Host transport in this repository.
The default build requires the pinned SHMEM headers for queue metadata types;
the EP32 operator does not link or initialize SHMEM or require Torch/TileXR libraries.
`ElasticBuffer`, `EPHandle` and combine integration are outside this phase.

Input fields remain separate registered GM arrays: 3584 bytes of hidden per token,
128 bytes of scales (112 valid bytes plus 16 zero bytes), and eight FP32 weights.
Output is a dense sequence of 4096-byte records ordered by local expert, source
rank, source token and TopK slot. Each record retains hidden/scales/all eight
weights and appends expertId/sourceRank/sourceToken/TopK slot at byte 3744.
The output descriptor contains the begin/end addresses and 13 expert prefixes.

## Build

Use the same CANN/driver installation on both Ascend950 servers. The source
operator and this migration were validated on CANN 9.2.T101; see
[`VALIDATION.md`](VALIDATION.md) for the tested revision and cases.
The native Host build requires `infiniband/verbs.h`, ibv_extend 4.2
headers/runtime, the real Ascend driver HAL, and CANN runtime libraries.

From the repository root:

```bash
source /usr/local/Ascend/ascend-toolkit/latest/set_env.sh
cmake -S . -B build-ep32 -DDEEPEP_BUILD_UBX_DISPATCH_ONLY=ON \
  -DUBX_BUILD_HARDWARE_TESTS=ON -DCMAKE_BUILD_TYPE=Release \
  -DUBX_SHMEM_ROOT=/path/to/pinned/shmem-sdk \
  -DASCEND_DRIVER_PATH=/usr/local/Ascend/driver
cmake --build build-ep32 -j4
```

Artifacts are under `build-ep32/experiments/ubx_dispatch`:

- `libdeepep_ep32_transport.so`: pinned native RDMA/socket components and the
  EP32 peer-memory facade. Its exported facade symbols use `deepepEp32` names.
- `libubx_dispatch_host.so`: direct-launch Host functions.
- `ubx_dispatch_ep32.o` and `ubx_dispatch_round_barrier.o`: device ELF files.
- `ubx_dispatch_hardware_ep32`: full EP32 correctness worker.

Set `LD_LIBRARY_PATH` to the artifact directory plus the matching CANN and driver
runtime directories. Keep driver `devlib` stubs out of runtime paths.
The directory also supports `cmake -S experiments/ubx_dispatch ...` independently.

## CPU checks

```bash
cmake -S . -B build-ep32-cpu -DDEEPEP_BUILD_UBX_DISPATCH_ONLY=ON \
  -DUBX_BUILD_ASCEND=OFF -DBUILD_TESTING=ON \
  -DCMAKE_CXX_FLAGS=-fno-strict-aliasing
cmake --build build-ep32-cpu -j4
ctest --test-dir build-ep32-cpu --output-on-failure
```

These tests exercise planning, WQE encoding, output layout, launch ABI and Host
allocation ownership with CPU substitutes. They do not establish device IPC,
NIC visibility, actual event ordering or performance.

## Hardware validation

Transfer source and dependencies from the workstation using SSH/SCP before
building; the experiment servers cannot fetch GitHub dependencies. Use the same
source revision, generated fixtures and toolchain on both servers. Check all
16 devices on each server are available, and determine the actual per-device NIC
mapping. Existing matching HCCL environment-qualification evidence may be reused.
Qualify the NIC mapping with native NDA MR registration: PCI proximity alone did
not identify usable NICs on the tested machines. Inspect each NIC's
`/sys/class/infiniband/NIC/ports/1/gids` and `gid_attrs/types`; select a reachable
RoCEv2 GID explicitly with `TILEXR_RDMA_GID_INDEX`. The two hosts can have different
GID indices. Automatic selection can choose a link-local IPv6 address.

On each server run, substituting the server index, physical device IDs, matching
NIC names and a shared reachable coordinator address:

```bash
export TILEXR_RDMA_GID_INDEX=LOCAL_REACHABLE_GID_INDEX
python3 experiments/ubx_dispatch/tests/hardware/run_dispatch_node.py \
  --host-index 0 --local-ranks 16 --devices DEVICE_0 DEVICE_1 ... DEVICE_15 \
  --nics NIC_0 NIC_1 ... NIC_15 --coordinator COORDINATOR_IP --port 48200 \
  --build build-ep32/experiments/ubx_dispatch --output results/ep32-bs32-node0 \
  --bs 32 --tick-hz 1000000000 --revision SOURCE_REVISION --profile-mode none
```

Use host-index 1 and a distinct output directory on the second server. The runner
uses 10 warmup iterations and 50 measured iterations, verifies every iteration
against independent data/routing references, and checks payload and route queue
completion after the batch. Repeat with BS64 and BS128. Keep all rank results;
the same-stream round barrier is excluded from dispatch timing.
Both the initial native-device migration and the new DeepEP-device API have
separate revision-bound BS32/64/128 qualification records. See
[`VALIDATION.md`](VALIDATION.md#deepep-device-api-validation) for the new API
results. Those correctness checks do not establish performance parity.
The new API's synchronized full-profile measurements and comparison are in
[the performance record](VALIDATION.md#deepep-device-api-clock-aligned-performance).
Separate measurements with clock synchronization and full internal profiling are
recorded in [`VALIDATION.md`](VALIDATION.md#clock-aligned-full-profiling), including
the timing boundaries and observed rank entry alignment.

The native entry points remain `ubxDispatchGetLayout`, `ubxDispatchCreate`,
`ubxDispatchLaunch` and `ubxDispatchDestroy`, declared in
[`include/ubx/dispatch_launch.h`](include/ubx/dispatch_launch.h).
The caller owns buffers, device arguments and stream lifetime. A stream must
finish and all ranks must stop using a resource before it is destroyed.

## Implementation and provenance

The kernel retains the original algorithm and vectorized four-SGE WQE encoder.
[`include/ubx/deepep_rdma.h`](include/ubx/deepep_rdma.h) adapts its existing Host
resources to `deep_ep::rdma`; submission and completion use the new API.
The separate round-barrier kernel retains its private native RDMA implementation
outside operator timing. `UBX_USE_DEEPEP_RDMA=OFF` selects the previous device
implementation for baseline reproduction.

The
[`host/transport.cpp`](host/transport.cpp) supplies the same local IPC address
skew and native RDMA resources through a narrow facade. The source RDMA provider,
MR registration, queue allocation callbacks and socket bootstrap are carried at
the pinned runtime revision; no SHMEM QP state is read or modified.

See [`upstream.json`](upstream.json) and
[`third_party/TileXR/NOTICE.md`](third_party/TileXR/NOTICE.md) for exact revisions,
source hashes and licenses. Migrated device sources are excluded from automatic
format rewriting so their source comparison remains meaningful.

The API's separate two-peer test uses actual SHMEM-created queues and heap
registrations. It exercises single-SGE and four-SGE writes, completion checks
and persistent queue state across launches. The EP32 integration retains
native Host resource creation and changes its device queue operations.
See [the API and SHMEM source analysis](RDMA_API.md) and
[the implementation contract](../../docs/plans/2026-11-29-ep32-shmem-rdma.md).
