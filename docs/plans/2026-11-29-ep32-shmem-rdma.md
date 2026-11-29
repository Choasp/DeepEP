# EP32 dispatch with DeepEP-owned RDMA device operations

This work implements the user's four stages: a single-segment device send,
true scatter/gather sends, completion/quiet operations, and their integration
into the migrated EP32 dispatch. Existing DeepEP operators are outside the edit
scope. SHMEM is referenced at the repository lock's commit
`b41a8fa560b03ddfd9001052cd6002c6a28de809`, not a moving release branch.

## Operator being adapted

The target is `experiments/ubx_dispatch`: two hosts with 16 ranks each, 384
experts, TopK 8, BS32/64/128 and 56 AIVs. It preserves the original hidden/scales/
weights inputs, two groups of payload landing ranks, replicate4 route exchange,
local transfer and relay stages, and 4096-byte expert-ordered output records.
It is the previously migrated standalone direct-launch dispatch, not combine or
the Python low-latency ElasticBuffer operator. Its existing independent oracle
remains the acceptance criterion for output correctness.

## Implementation contract

- Put new device interfaces in DeepEP's own namespace and headers, using the
  existing snake_case parameter/function conventions. Do not change shared APIs
  already used by other operators.
- Support SHMEM's queue/MR metadata, `[peer][qp_idx]` indexing and symmetric-heap
  address translation, plus a normalized queue view for existing Host resources.
  The two-peer API test uses real SHMEM queues. EP32 dispatch retains its
  previously qualified native Host QP/MR creation and IPC mappings; it adapts
  those resource descriptors to the same DeepEP publication/completion layer.
  Give every active queue exactly one AIV writer. Host setup is outside timing.
- Implement WQE construction, publication, completion polling and quiet in the
  new layer. Do not mix SHMEM's public put/poll/quiet helpers into queues whose
  accounting has been extended for SGL.
  Reserve QP0 for SDK control traffic and use QP1 and above exclusively for the
  new layer, including after draining: its WR counter can differ from the SQ
  block position permanently after an SGL send.
- Preserve the HNS-1825 wire contract: big-endian NIC-visible records, 64-byte
  SQ blocks, owner bits, an invalid next entry before publishing a valid WQE,
  completed UB-to-GM copies and cache maintenance before doorbells, and the
  configured hardware/software PI mode.
  Host supplies the local SGID index matching the QP's RoCE address family:
  the pinned SQ context omits it, while the SDK send path hardcodes index 1.
- Track SQ block positions, WR ordinals and CQ consumer positions separately.
  A four-SGE WRITE occupies two SQ blocks but is one WR; a signaled batch tail
  can complete multiple preceding unsignaled WRs. Retain enough state to map
  each completion to its proven SQ boundary across kernel launches.
- Polling must check owner, opcode/status, expected completion identity and
  timeout, and must never publish unproven completion progress. `quiet` drains
  the queue's submitted work. Source buffers and MRs remain live until then;
  remote consumption still uses the operator's existing epoch/flag protocol.
- SGL concatenates separate local hidden/scales/weights/flag segments into one
  contiguous remote WRITE, including the existing adjacent-token packing. It
  must not silently replace this with a gather copy or several independent
  remote writes.

## Execution and evidence

1. Audit the pinned SHMEM SQ/CQ types, metadata lookup, single-WR send path,
   Host allocation/QP creation and available target SDK. Record the ABI and
   completion-accounting differences relevant to SGL.
2. Implement and test the single-segment interface and its queue state machine.
   Verify wire bytes, publication order, CQ readiness/error/timeout behavior and
   completion progress with a CPU NIC model, then send actual data between the
   two selected servers from a device kernel.
3. Extend the encoder/submission layer to multiple SGEs. Exercise segmented
   source data, queue capacity/owner boundaries, batch-tail CQEs and continuation
   across launches; then verify actual SGL reception on the hardware.
4. Adapt only the standalone EP32 dispatch's cross-host payload and route paths.
   Preserve algorithm roles, raw inputs/outputs, Host resource creation,
   IPC/MTE dependencies and profiling modes. Its independent round-barrier
   kernel keeps its existing private QP and implementation outside operator
   timing. Read the new state ABI for Host queue evidence. With SHMEM resources,
   drain all custom queues before SDK synchronization/finalization.
5. Run the existing CPU and Python checks and inspect the final scoped diff.
   Fetch source/dependencies on the green workstation, SCP them to the servers,
   build against CANN 9.2.T101 and qualify all 32 ranks for BS32/64/128. Preserve
   failed-run evidence and check occupancy before any next launch.

Hardware communication, SDK/SoC compatibility and performance are separate from
CPU-model evidence. Do not report an unrun hardware stage as passing, and do not
change SHMEM or another operator to hide a failure of the new interfaces.
