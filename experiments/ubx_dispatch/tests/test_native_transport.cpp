// Exercise the real Host facade and socket bootstrap with tracked CPU allocations.
// This verifies ownership and published metadata, not inter-device IPC or RDMA.
#include "ep32_transport.h"
#include <acl/acl.h>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <map>
#include <unistd.h>

namespace {
std::map<void*, size_t> allocations;
int failAllocation = -1;
}  // namespace
int aclrtGetDevice(int32_t* device)
{
    *device = 0;
    return 0;
}
int aclrtDeviceEnablePeerAccess(int32_t, uint32_t)
{
    assert(false);
    return -1;
}
int aclrtMalloc(void** address, size_t bytes, int)
{
    if (failAllocation == 0) {
        *address = nullptr;
        return 73;
    }
    if (failAllocation > 0) --failAllocation;
    *address = std::malloc(bytes);
    assert(*address);
    allocations[*address] = bytes;
    return 0;
}
int aclrtFree(void* address)
{
    assert(allocations.erase(address) == 1);
    std::free(address);
    return 0;
}
int aclrtMemset(void* address, size_t capacity, int value, size_t bytes)
{
    assert(bytes <= capacity);
    std::memset(address, value, bytes);
    return 0;
}
int aclrtMemcpy(void* address, size_t capacity, const void* source, size_t bytes, int)
{
    assert(bytes <= capacity);
    std::memcpy(address, source, bytes);
    return 0;
}
int rtDeviceGetBareTgid(uint32_t* pid)
{
    *pid = uint32_t(getpid());
    return 0;
}
int rtIpcSetMemoryName(void*, size_t, char* name, uint32_t bytes)
{
    assert(bytes >= 5);
    std::memcpy(name, "test", 5);
    return 0;
}
int rtSetIpcMemPid(const char*, int32_t*, int32_t)
{
    assert(false);
    return -1;
}
int rtIpcOpenMemory(void**, const char*)
{
    assert(false);
    return -1;
}
int rtIpcCloseMemory(void*)
{
    assert(false);
    return -1;
}

int main()
{
    setenv("TILEXR_COMM_ID", "127.0.0.1:0", 1);
    // domain zero lets the one-rank bootstrap bind an ephemeral local port.
    TileXRCommPtr comm = nullptr;
    assert(deepepEp32CommInitRankMemoryDomainWithSize(0, 2, 1, 0, &comm) == 0);
    TileXR::CommArgs* args = nullptr;
    assert(deepepEp32GetCommArgsHost(comm, args) == 0);
    assert(args->rankSize == 1 && args->peerMemBytes == 6U * 1024U * 1024U);
    GM_ADDR deviceArgs = nullptr;
    assert(deepepEp32GetCommArgsDev(comm, deviceArgs) == 0);
    assert(std::memcmp(args, deviceArgs, sizeof(*args)) == 0);
    int64_t generation = 0;
    assert(deepepEp32CommNextMagic(comm, &generation) == 0 && generation == 1);
    assert(deepepEp32CommNextMagic(comm, &generation) == 0 && generation == 2);
    assert(allocations.size() == 2);
    assert(deepepEp32CommDestroy(comm) == 0 && allocations.empty());

    // Failure after backing allocation must leave a destroyable partial handle.
    failAllocation = 1;
    comm = nullptr;
    assert(deepepEp32CommInitRankMemoryDomainWithSize(0, 2, 1, 0, &comm) == 73);
    assert(comm && allocations.size() == 1);
    assert(deepepEp32CommDestroy(comm) == 0 && allocations.empty());
    comm = reinterpret_cast<void*>(1);
    assert(deepepEp32CommInitRankWithDomain(0, 16, 0, &comm) != 0 && !comm);
}
