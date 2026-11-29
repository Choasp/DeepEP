# UBX EP32 native dispatch migration

The user approved keeping the TileXR branch's EP32 algorithm, input/output layout,
QP/MR creation and device RDMA path while moving it into this DeepEP repository.
This phase supplies an independently buildable operator under
`experiments/ubx_dispatch`; it does not adapt `ElasticBuffer`, `EPHandle` or combine.

Sources: TileXR operator `8d22660`, pinned communication runtime `0797410`;
DeepEP base `433ecd2`. Keep the 312-byte launch ABI, 56 AIV roles, two payload
landing groups, replicate4 routes, 4-SGE WQEs and epoch/round-barrier behavior.

1. Copy the operator and its existing CPU/hardware validation into the experiment.
   Keep source attribution and licensing. Do not copy historical reports/baselines.
2. Carry the pinned verbs/ibv_extend RDMA provider, transport and socket bootstrap.
   Supply only the peer-memory/transport Host facade needed by this operator.
   Build it locally without an external TileXR install or changes to SHMEM.
   Use experiment-specific exported symbols; keep device layouts unchanged.
3. Wire independent CMake device/Host builds and a root opt-in build entry.
   Preserve the existing worker's input generation, independent output oracle,
   round barrier and queue completion checks.
4. Run CPU algorithm and launch tests, check the copied runtime provenance and
   device-source equality, and run relevant repository checks. Review the final
   code independently because IPC ownership and RDMA lifecycle are affected.
5. Upload local source/dependencies to the selected servers through SSH/SCP;
   servers cannot access GitHub. Build on both servers and inspect actual devices,
   NIC mapping and occupancy before EP32 hardware runs. Exercise BS32/64/128 with
   the existing oracle. Record unavailable hardware checks explicitly.

Primary risks are Host IPC lifetime, QP/MR ownership and preserving source/kernel
provenance. CPU results cannot establish NIC visibility or real MTE synchronization.
The selected hardware servers are supplied by the operator outside the repository;
do not commit site-specific addresses, credentials or one-off deployment scripts.
