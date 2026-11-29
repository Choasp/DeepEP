/* 功能：复用本阶段ELF生命周期，屏障kernel按值接收16 B启动参数。 */
#pragma once
#include <cstdint>
extern "C" int ubxBarrierKernelCreate(const char* path, void** handle);
extern "C" int ubxBarrierKernelLaunch(void* handle, uint64_t comm, uint64_t generation, void* stream);
extern "C" int ubxTwoServerBarrierKernelCreate(const char*, void**);
extern "C" int ubxTwoServerBarrierKernelLaunch(void*, uint64_t, uint64_t, uint64_t, void*);
