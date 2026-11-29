/* CPU 仅模拟所用向量 API 的数值语义，不模拟指令、缓存一致性或核内事件时序。 */
#ifndef UBX_VECTOR_API_STUB_H
#define UBX_VECTOR_API_STUB_H
#include "kernel_operator.h"
#include <algorithm>
#include <type_traits>
constexpr int PIPE_V = 1;
namespace AscendC {
enum class CMPMODE { GE, LT, NE, EQ };
enum class RoundMode { CAST_NONE };
enum class SELMODE { VSEL_CMPMASK_SPR, VSEL_TENSOR_SCALAR_MODE, VSEL_TENSOR_TENSOR_MODE };
struct GatherMaskParams {
    uint16_t src0BlockStride, repeatTimes, src0RepeatStride, src1RepeatStride;
};
template <typename T>
inline void Duplicate(const LocalTensor<T>& dst, T value, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) dst.SetValue(i, value);
}
template <typename T>
inline void CreateVecIndex(const LocalTensor<T>& dst, T first, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i) dst.SetValue(i, T(first + T(i)));
}
template <typename T, typename U>
inline void Cast(const LocalTensor<T>& dst, const LocalTensor<U>& src, RoundMode, uint32_t n)
{
    static_assert(std::is_same<T, uint32_t>::value && std::is_same<U, uint8_t>::value, "uint8 to uint32");
    for (uint32_t i = 0; i < n; ++i) dst.SetValue(i, T(src.GetValue(i)));
}
template <typename T>
inline void Compare(const LocalTensor<uint8_t>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, CMPMODE mode,
                    uint32_t n)
{
    // 仅模拟此次路由路径使用的前n元素比较；保留count和地址对齐约束。
    if ((n * sizeof(T)) % 256U || (dst.GetPhyAddr() | a.GetPhyAddr() | b.GetPhyAddr()) % 32U) std::abort();
    for (uint32_t byte = 0U; byte < n / 8U; ++byte) {
        uint8_t bits = 0U;
        for (uint32_t k = 0U; k < 8U; ++k) {
            const T x = a.GetValue(byte * 8U + k), y = b.GetValue(byte * 8U + k);
            const bool hit = mode == CMPMODE::GE   ? x >= y
                             : mode == CMPMODE::LT ? x < y
                             : mode == CMPMODE::NE ? x != y
                                                   : x == y;
            if (hit) bits |= uint8_t(1U << k);
        }
        dst.SetValue(byte, bits);
    }
}
template <typename T>
inline void Compares(const LocalTensor<uint8_t>& dst, const LocalTensor<T>& src, T scalar, CMPMODE mode, uint32_t n)
{
    if ((n * sizeof(T)) % 256U) std::abort();
    for (uint32_t b = 0; b < n / 8; ++b) {
        uint8_t bits = 0;
        for (uint32_t k = 0; k < 8; ++k) {
            const T v = src.GetValue(b * 8 + k);
            const bool hit = mode == CMPMODE::GE   ? v >= scalar
                             : mode == CMPMODE::LT ? v < scalar
                             : mode == CMPMODE::NE ? v != scalar
                                                   : v == scalar;
            if (hit) bits |= uint8_t(1U << k);
        }
        dst.SetValue(b, bits);
    }
}
template <typename T>
inline void And(const LocalTensor<T>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, int32_t n)
{
    static_assert(std::is_same<T, uint16_t>::value, "b16 masks");
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(a.GetValue(i) & b.GetValue(i)));
}
template <typename T>
inline void Or(const LocalTensor<T>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, int32_t n)
{
    static_assert(std::is_same<T, uint16_t>::value, "b16 masks");
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(a.GetValue(i) | b.GetValue(i)));
}
template <typename T>
inline void Scatter(const LocalTensor<T>& dst, const LocalTensor<T>& src, const LocalTensor<uint32_t>& offsets,
                    uint32_t base, uint32_t n)
{
    if ((dst.GetPhyAddr() | src.GetPhyAddr() | offsets.GetPhyAddr()) % 32U) std::abort();
    for (uint32_t i = 0; i < n; ++i) {
        const auto byte = base + offsets.GetValue(i);
        if (byte % sizeof(T)) std::abort();
        dst.SetValue(byte / sizeof(T), src.GetValue(i));
    }
}
template <typename T>
inline void Adds(const LocalTensor<T>& dst, const LocalTensor<T>& src, T scalar, int32_t n)
{
    static_assert(!std::is_same<T, uint32_t>::value, "CANN 9.2 dav_3510 Adds excludes uint32");
    using U = typename std::make_unsigned<T>::type;
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(U(src.GetValue(i)) + U(scalar)));
}
template <typename T>
inline void Maxs(const LocalTensor<T>& dst, const LocalTensor<T>& src, T scalar, int32_t n)
{
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, std::max(src.GetValue(i), scalar));
}
template <typename T>
inline void Max(const LocalTensor<T>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, int32_t n)
{
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, std::max(a.GetValue(i), b.GetValue(i)));
}
template <typename T>
inline void Add(const LocalTensor<T>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, int32_t n)
{
    static_assert(std::is_same<T, int32_t>::value, "integer popcount sums");
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(a.GetValue(i) + b.GetValue(i)));
}
template <typename T>
inline void Sub(const LocalTensor<T>& dst, const LocalTensor<T>& a, const LocalTensor<T>& b, int32_t n)
{
    // 设备整数减法按位宽回绕；高位epoch比较不能在CPU替身触发有符号溢出。
    using U = typename std::make_unsigned<T>::type;
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(U(a.GetValue(i)) - U(b.GetValue(i))));
}
template <typename T>
inline void ShiftLeft(const LocalTensor<T>& dst, const LocalTensor<T>& src, T bits, int32_t n)
{
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(src.GetValue(i) << bits));
}
template <typename T>
inline void ShiftRight(const LocalTensor<T>& dst, const LocalTensor<T>& src, T bits, int32_t n)
{
    for (int32_t i = 0; i < n; ++i) dst.SetValue(i, T(src.GetValue(i) >> bits));
}
template <typename T>
inline void Gather(const LocalTensor<T>& dst, const LocalTensor<T>& src, const LocalTensor<uint32_t>& offsets,
                   uint32_t base, uint32_t n)
{
    if (dst.GetPhyAddr() == src.GetPhyAddr() || (dst.GetPhyAddr() | src.GetPhyAddr() | offsets.GetPhyAddr()) % 32U)
        std::abort();
    for (uint32_t i = 0; i < n; ++i) {
        const auto byte = base + offsets.GetValue(i);
        if (byte % sizeof(T)) std::abort();
        dst.SetValue(i, src.GetValue(byte / sizeof(T)));
    }
}
template <typename T, typename U>
inline void Select(const LocalTensor<T>& dst, const LocalTensor<U>& mask, const LocalTensor<T>& src, T scalar,
                   SELMODE mode, uint32_t n)
{
    if (mode != SELMODE::VSEL_TENSOR_SCALAR_MODE) std::abort();
    const auto bits = mask.template ReinterpretCast<uint8_t>();
    for (uint32_t i = 0; i < n; ++i)
        dst.SetValue(i, (bits.GetValue(i / 8) & (1U << (i % 8))) ? src.GetValue(i) : scalar);
}
template <typename T, typename U>
inline void Select(const LocalTensor<T>& dst, const LocalTensor<U>& mask, const LocalTensor<T>& a,
                   const LocalTensor<T>& b, SELMODE mode, uint32_t n)
{
    if (mode != SELMODE::VSEL_CMPMASK_SPR && mode != SELMODE::VSEL_TENSOR_TENSOR_MODE) std::abort();
    const auto bits = mask.template ReinterpretCast<uint8_t>();
    // 模式0每次迭代复用同一段掩码；模式2连续读取各迭代的选择位，与设备语义一致。
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t bit = mode == SELMODE::VSEL_CMPMASK_SPR ? i % (256U / sizeof(T)) : i;
        dst.SetValue(i, (bits.GetValue(bit / 8) & (1U << (bit % 8))) ? a.GetValue(i) : b.GetValue(i));
    }
}
template <typename T, typename U>
inline void GatherMask(const LocalTensor<T>& dst, const LocalTensor<T>& src, const LocalTensor<U>& mask, bool reduce,
                       uint32_t n, const GatherMaskParams& p, uint64_t& kept)
{
    if (!reduce || p.repeatTimes != 1 || p.src0BlockStride != 1 || p.src0RepeatStride != 8 || p.src1RepeatStride != 0)
        std::abort();
    const auto bits = mask.template ReinterpretCast<uint8_t>();
    kept = 0;
    for (uint32_t i = 0; i < n; ++i)
        if (bits.GetValue(i / 8) & (1U << (i % 8))) dst.SetValue(uint32_t(kept++), src.GetValue(i));
}
}  // namespace AscendC
#endif
