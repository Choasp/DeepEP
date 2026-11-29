/* 功能：复用固定依赖的CPU搬运替身，仅补齐kernel入口所需的TPipe/TBuf/核号。
 * 统计 context 的 GM 元数据搬运；不模拟硬件事件、缓存或核间并发。
 * Purpose: Extend TileXR CPU tensor stubs with kernel entry, stride and metadata counters.
 * Calls: Stage4 kernel tests select this header; copies execute synchronously without a device model. */
#pragma once
#define TPipe RdmaStubTPipe
#define HardEvent RdmaStubHardEvent
#define GetTPipePtr GetRdmaStubTPipePtr
#define DataCopyPad RdmaStubDataCopyPad
#define GetSystemCycle RdmaStubGetSystemCycle
#include "../../third_party/TileXR/tests/rdma/write_stubs/kernel_operator.h"
#undef TPipe
#undef HardEvent
#undef GetTPipePtr
#undef DataCopyPad
#undef GetSystemCycle
#include <vector>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <functional>
#include <cassert>
#define __global__
using GM_ADDR = uint8_t*;
namespace Stage2KernelTest {
inline uint32_t& Core()
{
    static thread_local uint32_t core = 0U;
    return core;
}
// 记录真实入口申请的各块UB大小，验证总量及按BS切分，不模拟硬件分配器。
inline std::vector<uint32_t>& UbAllocations()
{
    static thread_local std::vector<uint32_t> sizes;
    return sizes;
}
// CPU测试在所有搬运处串行化memcpy，避免C++内存竞争；这不模拟NPU可见性。
inline std::mutex& CopyMutex()
{
    static std::mutex mutex;
    return mutex;
}
struct Barrier {
    std::mutex mutex;
    std::condition_variable changed;
    uint32_t cores = 0U, arrived = 0U, generation = 0U;
    void Wait()
    {
        if (!cores) return;
        std::unique_lock<std::mutex> lock(mutex);
        const auto g = generation;
        ++arrived;
        changed.notify_all();
        if (arrived == cores) {
            arrived = 0U;
            ++generation;
            changed.notify_all();
        } else if (!changed.wait_for(lock, std::chrono::seconds(30), [&] { return generation != g; }))
            std::abort();
    }
};
inline Barrier& CoreBarrier()
{
    static Barrier barrier;
    return barrier;
}
// QP/epoch回归按需开启：将一次MTE2搬运延迟到消费者等待，检验未提前消费/退出。
// 这是数据依赖替身，不模拟硬件延迟、cache或真正的并行。
inline bool& DeferNextMte2()
{
    static thread_local bool defer = false;
    return defer;
}
inline std::function<void()>& DeferredMte2()
{
    static thread_local std::function<void()> copy;
    return copy;
}
inline uint32_t& ScalarMte2Waits()
{
    static thread_local uint32_t count = 0U;
    return count;
}
// 路由同步回归在受锁保护的读取边界注入迟到Flag，检查实际读取地址与下发顺序。
inline std::function<void(uint64_t, uint32_t)>& ReadObserver()
{
    static std::function<void(uint64_t, uint32_t)> observer;
    return observer;
}

}  // namespace Stage2KernelTest
namespace AscendC {
// 补齐本阶段实际使用的多块步长搬运：GM步长单位B，UB块间步长单位32 B。
// 仅模拟字节布局和边界，不模拟异步、缓存或事件；上游固定依赖保持原样。
template <class T>
inline void DataCopyPad(const GlobalTensor<T>& dst, const LocalTensor<T>& src, const DataCopyExtParams& p)
{
    std::lock_guard<std::mutex> lock(Stage2KernelTest::CopyMutex());
    const uint64_t ubStep = ((p.blockLen + 31U) & ~31U) + uint64_t(p.srcStride) * 32U;
    const uint64_t gmStep = p.blockLen + uint64_t(p.dstStride);
    if (!p.blockCount || (p.blockCount - 1U) * ubStep + p.blockLen > uint64_t(src.GetSize()) * sizeof(T) ||
        (p.blockCount - 1U) * gmStep + p.blockLen > uint64_t(dst.GetSize()) * sizeof(T))
        std::abort();
    ++RdmaWriteTest::ActivityLog().publications;
    if (RdmaWriteTest::ActivityLog().Metadata(reinterpret_cast<uint64_t>(dst.GetPhyAddr()))) {
        ++RdmaWriteTest::ActivityLog().metadataWrites;
    }
    for (uint32_t b = 0; b < p.blockCount; ++b)
        std::memcpy(reinterpret_cast<uint8_t*>(dst.GetPhyAddr()) + b * gmStep,
                    reinterpret_cast<const void*>(src.GetPhyAddr() + b * ubStep), p.blockLen);
}
template <class T>
inline void DataCopyPad(const LocalTensor<T>& dst, const GlobalTensor<T>& src, const DataCopyExtParams& p,
                        const DataCopyPadExtParams<T>& pad)
{
    if (Stage2KernelTest::DeferNextMte2()) {
        Stage2KernelTest::DeferNextMte2() = false;
        if (Stage2KernelTest::DeferredMte2()) std::abort();
        Stage2KernelTest::DeferredMte2() = [=] { DataCopyPad(dst, src, p, pad); };
        return;
    }
    std::lock_guard<std::mutex> lock(Stage2KernelTest::CopyMutex());
    const uint32_t left = uint32_t(pad.left) * sizeof(T), right = uint32_t(pad.right) * sizeof(T);
    const uint64_t aligned = (p.blockLen + left + right + 31U) & ~uint64_t(31U);
    const uint64_t ubStep = aligned + uint64_t(p.dstStride) * 32U;
    const uint64_t gmStep = p.blockLen + uint64_t(p.srcStride);
    if (!p.blockCount || left > 32U || right > 32U ||
        (p.blockCount - 1U) * ubStep + aligned > uint64_t(dst.GetSize()) * sizeof(T) ||
        (p.blockCount - 1U) * gmStep + p.blockLen > uint64_t(src.GetSize()) * sizeof(T))
        std::abort();
    if (Stage2KernelTest::ReadObserver())
        Stage2KernelTest::ReadObserver()(reinterpret_cast<uint64_t>(src.GetPhyAddr()), p.blockLen);
    ++RdmaWriteTest::ActivityLog().reads;
    if (RdmaWriteTest::ActivityLog().Metadata(reinterpret_cast<uint64_t>(src.GetPhyAddr()))) {
        ++RdmaWriteTest::ActivityLog().metadataReads;
    }
    for (uint32_t b = 0; b < p.blockCount; ++b) {
        auto* target = reinterpret_cast<uint8_t*>(dst.GetPhyAddr() + b * ubStep);
        // 显式padding按元素填值；未指定值的对齐区域用毒值，避免CPU测试误依赖原UB内容。
        std::memset(target, 0xa7, aligned);
        if (pad.padding) {
            for (uint32_t i = 0; i < left; i += sizeof(T)) std::memcpy(target + i, &pad.value, sizeof(T));
            for (uint32_t i = left + p.blockLen; i < aligned; i += sizeof(T))
                std::memcpy(target + i, &pad.value, sizeof(T));
        }
        std::memcpy(target + left, reinterpret_cast<const uint8_t*>(src.GetPhyAddr()) + b * gmStep, p.blockLen);
    }
}
// 多块DataCopy的长度与块间间隔均以32 B为单位。
struct DataCopyParams {
    uint16_t blockCount, blockLen, srcGap, dstGap;
};
template <class T>
inline void DataCopy(const GlobalTensor<T>& dst, const LocalTensor<T>& src, const DataCopyParams& p)
{
    if (src.GetPhyAddr() % 32U) std::abort();
    DataCopyPad(dst, src,
                DataCopyExtParams{p.blockCount, uint32_t(p.blockLen) * 32U, p.srcGap, int64_t(p.dstGap) * 32U, 0U});
}
// planning跨步读计数/ready：GM和UB的gap都从32 B单位换算到既有字节布局替身。
template <class T>
inline void DataCopy(const LocalTensor<T>& dst, const GlobalTensor<T>& src, const DataCopyParams& p)
{
    if (dst.GetPhyAddr() % 32U || reinterpret_cast<uint64_t>(src.GetPhyAddr()) % 32U) std::abort();
    DataCopyPad(dst, src,
                DataCopyExtParams{p.blockCount, uint32_t(p.blockLen) * 32U, int64_t(p.srcGap) * 32U, p.dstGap, 0U},
                DataCopyPadExtParams<T>{false, 0U, 0U, 0U});
}
// 对齐DataCopy复用CPU搬运边界、计数和迟到Flag注入，不代表设备实现会调用DataCopyPad。
// count为元素数，校验UB地址及搬运长度32 B对齐；不模拟硬件流水或片段原子性。
template <class T>
inline void DataCopy(const GlobalTensor<T>& dst, const LocalTensor<T>& src, uint32_t n)
{
    if (src.GetPhyAddr() % 32U || (n * sizeof(T)) % 32U) std::abort();
    DataCopyPad(dst, src, DataCopyExtParams{1U, uint32_t(n * sizeof(T)), 0U, 0U, 0U});
}
template <class T>
inline void DataCopy(const LocalTensor<T>& dst, const GlobalTensor<T>& src, uint32_t n)
{
    if (dst.GetPhyAddr() % 32U || (n * sizeof(T)) % 32U) std::abort();
    DataCopyPad(dst, src, DataCopyExtParams{1U, uint32_t(n * sizeof(T)), 0U, 0U, 0U},
                DataCopyPadExtParams<T>{false, 0U, 0U, 0U});
}
// 补齐事件类型；通常为no-op，MTE2_S/MTE2_V可执行测试显式延迟的搬运，不模拟硬件流水。
enum class HardEvent { S_MTE3, MTE3_S, S_MTE2, MTE2_S, MTE3_MTE2, S_V, V_S, V_MTE2, MTE2_V, V_MTE3, MTE2_MTE3, MTE3_V };
template <HardEvent>
inline void SetFlag(int32_t)
{
}
template <HardEvent event>
inline void WaitFlag(int32_t)
{
    if (event == HardEvent::MTE2_S) ++Stage2KernelTest::ScalarMte2Waits();
    if (event == HardEvent::MTE2_S || event == HardEvent::MTE2_V) {
        auto copy = std::move(Stage2KernelTest::DeferredMte2());
        Stage2KernelTest::DeferredMte2() = {};
        if (copy) copy();
    }
}
// 仅模拟全启动核到达关系；不模拟硬件同步指令或GM缓存可见性。
template <bool>
inline void SyncAll()
{
    Stage2KernelTest::CoreBarrier().Wait();
}
enum class QuePosition { VECCALC };
template <QuePosition>
struct TBuf {
    std::vector<uint8_t> storage;
    void Reset(uint32_t bytes)
    {
        storage.resize(bytes + 32U);
    }
    template <class T>
    LocalTensor<T> Get()
    {
        const uintptr_t address = (reinterpret_cast<uintptr_t>(storage.data()) + 31U) & ~uintptr_t(31U);
        return {reinterpret_cast<T*>(address), uint32_t((storage.size() - 32U) / sizeof(T))};
    }
};
struct TPipe : RdmaStubTPipe {
    // 各同步方向最多8个独占编号；只检查分配生命周期，不模拟指令执行时序。
    static uint32_t& Allocated(HardEvent event)
    {
        static thread_local uint32_t allocated[13] = {};
        return allocated[uint32_t(event)];
    }
    int32_t FetchEventID(HardEvent event)
    {
        for (int32_t id = 0; id < 8; ++id)
            if (!(Allocated(event) & (1U << id))) return id;
        std::abort();
    }
    template <HardEvent event>
    int32_t AllocEventID()
    {
        const int32_t id = FetchEventID(event);
        Allocated(event) |= 1U << id;
        return id;
    }
    template <HardEvent event>
    void ReleaseEventID(int32_t id)
    {
        assert(id >= 0 && id < 8 && (Allocated(event) & (1U << id)));
        Allocated(event) &= ~(1U << id);
    }
    template <QuePosition P>
    void InitBuffer(TBuf<P>& buffer, uint32_t bytes)
    {
        Stage2KernelTest::UbAllocations().push_back(bytes);
        buffer.Reset(bytes);
    }
};
inline uint32_t GetBlockIdx()
{
    return Stage2KernelTest::Core();
}
// 仅供测试核内打点的字段和区间核验，不模拟真实时间或AIV时钟。
inline uint64_t GetSystemCycle()
{
    static thread_local uint64_t ticks = 0U;
    return ++ticks;
}
}  // namespace AscendC

inline AscendC::TPipe* GetTPipePtr()
{
    static thread_local AscendC::TPipe pipe;
    return &pipe;
}

#include "../vector_api_stub.h"
#include "../register_api_stub.h"
