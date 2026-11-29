/* 功能：仅替代屏障Host运行时，记录私有域、generation和初始化调用，不模拟通信。 */
#pragma once
#include "comm_args.h"
#include <vector>
using TileXRCommPtr = void*;
namespace BarrierHostTest {
struct State {
    TileXR::CommArgs args;
    std::vector<uint8_t> memory;
    int domain = 0, memsets = 0, destroyed = 0;
    int64_t next = 1;
};
inline State& Runtime()
{
    static State state;
    return state;
}
}  // namespace BarrierHostTest
inline int deepepEp32CommInitRankMemoryDomain(int domain, int world, int rank, TileXRCommPtr* comm)
{
    auto& s = BarrierHostTest::Runtime();
    s.domain = domain;
    s.next = 1;
    s.memory.resize(3U * 1024U * 1024U, 0xa5);
    s.args.rank = rank;
    s.args.rankSize = world;
    s.args.peerMemBytes = s.memory.size();
    for (int i = 0; i < world; ++i) s.args.peerMems[i] = s.memory.data();
    *comm = &s;
    return 0;
}
inline int deepepEp32GetCommArgsHost(TileXRCommPtr, TileXR::CommArgs*& args)
{
    args = &BarrierHostTest::Runtime().args;
    return 0;
}
inline int deepepEp32GetCommArgsDev(TileXRCommPtr, GM_ADDR& args)
{
    args = reinterpret_cast<GM_ADDR>(&BarrierHostTest::Runtime().args);
    return 0;
}
inline int deepepEp32CommNextMagic(TileXRCommPtr, int64_t* value)
{
    *value = BarrierHostTest::Runtime().next++;
    return 0;
}
inline int deepepEp32CommDestroy(TileXRCommPtr)
{
    ++BarrierHostTest::Runtime().destroyed;
    return 0;
}
