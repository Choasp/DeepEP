// Host transport test declarations only; this does not model NPU memory access.
#pragma once
#include <cstddef>
#include <cstdint>
constexpr int ACL_SUCCESS = 0;
constexpr int ACL_MEM_MALLOC_HUGE_FIRST = 0;
constexpr int ACL_MEMCPY_HOST_TO_DEVICE = 0;
int aclrtGetDevice(int32_t*);
int aclrtDeviceEnablePeerAccess(int32_t, uint32_t);
int aclrtMalloc(void**, size_t, int);
int aclrtFree(void*);
int aclrtMemset(void*, size_t, int, size_t);
int aclrtMemcpy(void*, size_t, const void*, size_t, int);
