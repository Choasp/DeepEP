// EP32-only communicator facade using TileXR 0797410's socket/RDMA components.
// IPC allocation, rank skew and same-host PID authorization follow that version's
// memory-domain path. This file does not initialize SHMEM or optional transports.
// Copyright (c) 2024 Huawei Technologies Co., Ltd.; derived IPC code is subject
// to CANN Open Software License Agreement Version 1.0. See third_party/TileXR/NOTICE.md.
#include "ep32_transport.h"
#include "rdma/tilexr_rdma_transport.h"
#include "tools/socket/tilexr_sock_exchange.h"
#include <acl/acl.h>
#include <runtime/dev.h>
#include <runtime/mem.h>
#include <array>
#include <memory>
#include <vector>

namespace {
constexpr uint64_t kMiB = 1024ULL * 1024;
constexpr uint64_t kFlags = 4 * kMiB;
constexpr uint64_t kRankSkew = 1024;
constexpr size_t kIpcNameBytes = 65;

struct Comm {
    TileXR::CommArgs args{};
    GM_ADDR deviceArgs = nullptr;
    std::vector<void*> allocations;
    std::unique_ptr<TileXR::TileXRSockExchange> exchange;
    std::unique_ptr<TileXR::TileXRRDMATransport> rdma;
    int64_t generation = 0;

    int ReleaseMemory()
    {
        for (int peer = 0; peer < args.rankSize; ++peer) {
            if (peer == args.rank || allocations[peer] == nullptr) continue;
            const int rc = rtIpcCloseMemory(allocations[peer]);
            if (rc) return rc;
            allocations[peer] = nullptr;
        }
        if (deviceArgs) {
            const int rc = aclrtFree(deviceArgs);
            if (rc) return rc;
            deviceArgs = nullptr;
        }
        if (allocations[args.rank]) {
            const int rc = aclrtFree(allocations[args.rank]);
            if (rc) return rc;
            allocations[args.rank] = nullptr;
        }
        return 0;
    }
};

int InitMemory(Comm& comm, int bufferMiB)
{
    auto& a = comm.args;
    int device = -1;
    int rc = aclrtGetDevice(&device);
    if (rc) return rc;
    std::vector<int> devices(a.rankSize);
    rc = comm.exchange->AllGather(&device, 1, devices.data());
    if (rc) return rc;
    for (int peer : devices) {
        if (peer == device) continue;
        rc = aclrtDeviceEnablePeerAccess(peer, 0);
        if (rc) return rc;
    }

    a.peerMemBytes = uint64_t(bufferMiB) * kMiB + kFlags;
    const uint64_t allocationBytes = a.peerMemBytes + kMiB;
    rc = aclrtMalloc(&comm.allocations[a.rank], allocationBytes, ACL_MEM_MALLOC_HUGE_FIRST);
    if (rc) return rc;
    rc = aclrtMemset(comm.allocations[a.rank], allocationBytes, 0, allocationBytes);
    if (rc) return rc;

    uint32_t pid = 0;
    rc = rtDeviceGetBareTgid(&pid);
    if (rc) return rc;
    std::vector<uint32_t> pids(a.rankSize);
    rc = comm.exchange->AllGather(&pid, 1, pids.data());
    if (rc) return rc;
    std::array<char, kIpcNameBytes> name{};
    rc = rtIpcSetMemoryName(comm.allocations[a.rank], allocationBytes, name.data(), name.size());
    if (rc) return rc;
    for (int peer = 0; peer < a.rankSize; ++peer) {
        if (peer == a.rank) continue;
        int32_t authorizedPid = static_cast<int32_t>(pids[peer]);
        rc = rtSetIpcMemPid(name.data(), &authorizedPid, 1);
        if (rc) return rc;
    }
    std::vector<std::array<char, kIpcNameBytes>> names(a.rankSize);
    rc = comm.exchange->AllGather(name.data(), name.size(), names[0].data());
    if (rc) return rc;
    for (int peer = 0; peer < a.rankSize; ++peer) {
        if (peer != a.rank) {
            rc = rtIpcOpenMemory(&comm.allocations[peer], names[peer].data());
            if (rc) return rc;
        }
        a.peerMems[peer] = static_cast<GM_ADDR>(comm.allocations[peer]) + uint64_t(peer) * kRankSkew;
    }
    rc = aclrtMalloc(reinterpret_cast<void**>(&comm.deviceArgs), sizeof(a), ACL_MEM_MALLOC_HUGE_FIRST);
    if (rc) return rc;
    return aclrtMemcpy(comm.deviceArgs, sizeof(a), &a, sizeof(a), ACL_MEMCPY_HOST_TO_DEVICE);
}

int Init(int domain, int bufferMiB, int world, int rank, TileXRCommPtr* output, bool memory)
{
    if (!output) return TileXR::TILEXR_ERROR_PARA_CHECK_FAIL;
    *output = nullptr;
    if (domain < 0 || world < 1 || world > 16 || rank < 0 || rank >= world || bufferMiB < 1 || (!memory && world != 2))
        return TileXR::TILEXR_ERROR_PARA_CHECK_FAIL;
    std::unique_ptr<Comm> comm(new Comm);
    auto& a = comm->args;
    a.rank = a.localRank = rank;
    a.rankSize = a.localRankSize = world;
    a.commDomain = domain;
    comm->allocations.resize(world, nullptr);
    comm->exchange.reset(new TileXR::TileXRSockExchange(rank, world, domain));
    // Publish partial ownership too: peers may already have opened our mapping.
    *output = comm.release();
    auto& state = *static_cast<Comm*>(*output);
    if (memory) return InitMemory(state, bufferMiB);

    TileXR::RdmaOptions options;
    options.rank = rank;
    options.rankSize = world;
    std::string error;
    int rc = TileXR::LoadRdmaConfig(options.config, error);
    if (rc) return rc;
    int device = -1;
    rc = aclrtGetDevice(&device);
    if (rc) return rc;
    options.config.deviceId = static_cast<uint32_t>(device);
    options.allGather = [&state](const void* send, size_t bytes, void* receive) {
        return state.exchange->AllGather(static_cast<const uint8_t*>(send), bytes, static_cast<uint8_t*>(receive));
    };
    state.rdma.reset(new TileXR::TileXRRDMATransport(TileXR::MakeRdmaVerbsProvider()));
    return state.rdma->Init(options);
}
}  // namespace

extern "C" int deepepEp32CommInitRankWithDomain(int domain, int world, int rank, TileXRCommPtr* comm)
{
    return Init(domain, 8, world, rank, comm, false);
}
extern "C" int deepepEp32CommInitRankMemoryDomain(int domain, int world, int rank, TileXRCommPtr* comm)
{
    return Init(domain, 8, world, rank, comm, true);
}
extern "C" int deepepEp32CommInitRankMemoryDomainWithSize(int domain, int bufferMiB, int world, int rank,
                                                          TileXRCommPtr* comm)
{
    return Init(domain, bufferMiB, world, rank, comm, true);
}
extern "C" int deepepEp32GetCommArgsHost(TileXRCommPtr comm, TileXR::CommArgs*& args)
{
    args = &static_cast<Comm*>(comm)->args;
    return 0;
}
extern "C" int deepepEp32GetCommArgsDev(TileXRCommPtr comm, GM_ADDR& args)
{
    args = static_cast<Comm*>(comm)->deviceArgs;
    return 0;
}
extern "C" int deepepEp32CommNextMagic(TileXRCommPtr comm, int64_t* generation)
{
    *generation = ++static_cast<Comm*>(comm)->generation;
    return 0;
}
extern "C" int deepepEp32RDMAConfigureQps(TileXRCommPtr comm, uint32_t count)
{
    return static_cast<Comm*>(comm)->rdma->ConfigureQps(count);
}
extern "C" int deepepEp32RDMARegister(TileXRCommPtr comm, void* buffer, size_t bytes, TileXRRDMAMemHandle* handle)
{
    return static_cast<Comm*>(comm)->rdma->Register(buffer, bytes, handle);
}
extern "C" int deepepEp32RDMAUnregister(TileXRCommPtr comm, TileXRRDMAMemHandle handle)
{
    return static_cast<Comm*>(comm)->rdma->Unregister(handle);
}
extern "C" int deepepEp32RDMAGetDeviceViews(TileXRCommPtr comm, TileXRRDMAMemHandle handle, int peer,
                                            TileXRRDMADeviceView* views, uint32_t count)
{
    return static_cast<Comm*>(comm)->rdma->DeviceViews(handle, peer, views, count);
}
extern "C" int deepepEp32RDMAShutdown(TileXRCommPtr comm)
{
    auto& rdma = static_cast<Comm*>(comm)->rdma;
    return rdma ? rdma->Shutdown() : 0;
}
extern "C" int deepepEp32CommDestroy(TileXRCommPtr comm)
{
    if (!comm) return 0;
    auto* state = static_cast<Comm*>(comm);
    int rc = deepepEp32RDMAShutdown(comm);
    if (rc) return rc;
    rc = state->ReleaseMemory();
    if (!rc) delete state;
    return rc;
}
