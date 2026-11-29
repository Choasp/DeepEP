// EP32 Host transport facade; callers retain streams and payload buffers until
// all ranks finish. The implementation owns IPC mappings and native RDMA queues.
#pragma once
#include "tilexr_api.h"

#define DEEPEP_EP32_API __attribute__((visibility("default")))
extern "C" {
DEEPEP_EP32_API int deepepEp32CommInitRankWithDomain(int domain, int world, int rank, TileXRCommPtr* comm);
DEEPEP_EP32_API int deepepEp32CommInitRankMemoryDomain(int domain, int world, int rank, TileXRCommPtr* comm);
DEEPEP_EP32_API int deepepEp32CommInitRankMemoryDomainWithSize(int domain, int bufferMiB, int world, int rank,
                                                               TileXRCommPtr* comm);
DEEPEP_EP32_API int deepepEp32GetCommArgsHost(TileXRCommPtr comm, TileXR::CommArgs*& args);
DEEPEP_EP32_API int deepepEp32GetCommArgsDev(TileXRCommPtr comm, GM_ADDR& args);
DEEPEP_EP32_API int deepepEp32CommNextMagic(TileXRCommPtr comm, int64_t* generation);
DEEPEP_EP32_API int deepepEp32CommDestroy(TileXRCommPtr comm);
DEEPEP_EP32_API int deepepEp32RDMAConfigureQps(TileXRCommPtr comm, uint32_t count);
DEEPEP_EP32_API int deepepEp32RDMARegister(TileXRCommPtr comm, void* buffer, size_t bytes, TileXRRDMAMemHandle* handle);
DEEPEP_EP32_API int deepepEp32RDMAUnregister(TileXRCommPtr comm, TileXRRDMAMemHandle handle);
DEEPEP_EP32_API int deepepEp32RDMAGetDeviceViews(TileXRCommPtr comm, TileXRRDMAMemHandle handle, int peer,
                                                 TileXRRDMADeviceView* views, uint32_t count);
DEEPEP_EP32_API int deepepEp32RDMAShutdown(TileXRCommPtr comm);
}
