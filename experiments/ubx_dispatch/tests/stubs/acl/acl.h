/* 功能：屏障Host测试只允许首次同步memset；不提供stream同步替身，防止轮间偷偷阻塞Host。 */
#pragma once
#include "ep32_transport.h"
#include <cstring>
inline int aclrtMemset(void* address, size_t capacity, int value, size_t bytes)
{
    if (bytes > capacity) return -1;
    ++BarrierHostTest::Runtime().memsets;
    std::memset(address, value, bytes);
    return 0;
}
