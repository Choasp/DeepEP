/* 功能：以256 B寄存器替身执行WQE及receiver planning使用的运算，由独立wire/route oracle核对。
 * 边界：仅验证整数、掩码和元素索引语义；不模拟寄存器分配、流水依赖或NPU性能。 */
#pragma once
#define __simd_callee__
#define __VEC_SCOPE__
#define __ubuf__
namespace AscendC {
enum class SpecialPurposeReg { AR };
namespace MicroAPI {
template <class T>
struct RegTensor {
    T lane[256U / sizeof(T)]{};
};
struct MaskReg {
    bool lane[256]{};
};
template <class T>
inline MaskReg CreateMask()
{
    MaskReg m;
    for (uint32_t i = 0; i < 256U / sizeof(T); ++i) m.lane[i] = true;
    return m;
}
template <class T>
inline void Duplicate(RegTensor<T>& out, T value)
{
    for (uint32_t i = 0; i < 256U / sizeof(T); ++i) out.lane[i] = value;
}
inline void Arange(RegTensor<int32_t>& out, int32_t first)
{
    for (uint32_t i = 0; i < 64U; ++i) out.lane[i] = first + int32_t(i);
}
inline void DataCopy(RegTensor<uint32_t>& out, const uint32_t* src)
{
    std::memcpy(out.lane, src, sizeof(out.lane));
}
inline void DataCopyGather(RegTensor<uint32_t>& out, const uint32_t* src, RegTensor<uint32_t>& index, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i)
        if (mask.lane[i]) out.lane[i] = src[index.lane[i]];
}
inline void DataCopyScatter(uint32_t* dst, RegTensor<uint32_t>& src, RegTensor<uint32_t>& index, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i)
        if (mask.lane[i]) dst[index.lane[i]] = src.lane[i];
}
#define UBX_REG_BINARY(name, expression)                                                                      \
    inline void name(RegTensor<uint32_t>& out, RegTensor<uint32_t>& a, RegTensor<uint32_t>& b, MaskReg& mask) \
    {                                                                                                         \
        for (uint32_t i = 0; i < 64U; ++i)                                                                    \
            if (mask.lane[i]) out.lane[i] = (expression);                                                     \
    }
UBX_REG_BINARY(Add, a.lane[i] + b.lane[i])
UBX_REG_BINARY(Sub, a.lane[i] - b.lane[i])
UBX_REG_BINARY(And, a.lane[i] & b.lane[i])
UBX_REG_BINARY(Or, a.lane[i] | b.lane[i])
#undef UBX_REG_BINARY
#define UBX_REG_SCALAR(name, type, expression)                                                \
    inline void name(RegTensor<uint32_t>& out, RegTensor<uint32_t>& a, type b, MaskReg& mask) \
    {                                                                                         \
        for (uint32_t i = 0; i < 64U; ++i)                                                    \
            if (mask.lane[i]) out.lane[i] = (expression);                                     \
    }
UBX_REG_SCALAR(Adds, uint32_t, a.lane[i] + b)
UBX_REG_SCALAR(Muls, uint32_t, a.lane[i] * b)
UBX_REG_SCALAR(ShiftLefts, int16_t, a.lane[i] << b)
UBX_REG_SCALAR(ShiftRights, int16_t, a.lane[i] >> b)
#undef UBX_REG_SCALAR
inline void And(MaskReg& out, MaskReg& a, MaskReg& b, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i) out.lane[i] = mask.lane[i] && a.lane[i] && b.lane[i];
}
template <class T, CMPMODE mode>
inline bool CompareValue(T a, T b)
{
    return mode == CMPMODE::LT ? a < b : mode == CMPMODE::GE ? a >= b : mode == CMPMODE::NE ? a != b : a == b;
}
template <class T, CMPMODE mode>
inline void Compare(MaskReg& out, RegTensor<T>& a, RegTensor<T>& b, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i) out.lane[i] = mask.lane[i] && CompareValue<T, mode>(a.lane[i], b.lane[i]);
}
template <class T, CMPMODE mode>
inline void Compares(MaskReg& out, RegTensor<T>& a, T b, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i) out.lane[i] = mask.lane[i] && CompareValue<T, mode>(a.lane[i], b);
}
inline void Select(RegTensor<uint32_t>& out, RegTensor<uint32_t>& a, RegTensor<uint32_t>& b, MaskReg& mask)
{
    for (uint32_t i = 0; i < 64U; ++i) out.lane[i] = mask.lane[i] ? a.lane[i] : b.lane[i];
}
// 仅补齐planning实际调用的寄存器语义；histogram范围、压紧顺序与整数scan由独立receiver oracle验收。
template <class T>
inline MaskReg UpdateMask(uint32_t& remaining)
{
    MaskReg m;
    const uint32_t n = remaining < 256U / sizeof(T) ? remaining : 256U / sizeof(T);
    for (uint32_t i = 0; i < n; ++i) m.lane[i] = true;
    remaining -= n;
    return m;
}
inline void DataCopy(uint32_t* dst, RegTensor<uint32_t>& src, MaskReg& m)
{
    for (uint32_t i = 0; i < 64U; ++i)
        if (m.lane[i]) dst[i] = src.lane[i];
}
inline void Gather(RegTensor<uint32_t>& dst, RegTensor<uint32_t>& src, RegTensor<uint32_t>& index)
{
    RegTensor<uint32_t> result;
    for (uint32_t i = 0; i < 64U; ++i) {
        assert(index.lane[i] < 64U);
        result.lane[i] = src.lane[index.lane[i]];
    }
    dst = result;
}
inline void ReduceSum(RegTensor<uint32_t>& dst, RegTensor<uint32_t>& src, MaskReg& m)
{
    uint32_t sum = 0U;
    for (uint32_t i = 0; i < 64U; ++i)
        if (m.lane[i]) sum += src.lane[i];
    dst.lane[0] = sum;
}
inline void Duplicate(RegTensor<uint32_t>& dst, RegTensor<uint32_t>& src, MaskReg& m)
{
    const auto value = src.lane[0];
    for (uint32_t i = 0; i < 64U; ++i)
        if (m.lane[i]) dst.lane[i] = value;
}
template <class D, class S>
inline void Pack(RegTensor<D>& dst, RegTensor<S>& src)
{
    for (uint32_t i = 0; i < 256U / sizeof(S); ++i) dst.lane[i] = static_cast<D>(src.lane[i]);
}
template <class D, class S>
inline void UnPack(RegTensor<D>& dst, RegTensor<S>& src)
{
    for (uint32_t i = 0; i < 256U / sizeof(D); ++i) dst.lane[i] = src.lane[i];
}
enum class HistogramsBinType { BIN0 };
enum class HistogramsType { FREQUENCY };
template <class S, class D, HistogramsBinType, HistogramsType>
inline void Histograms(RegTensor<D>& dst, RegTensor<S>& src, MaskReg& m)
{
    for (uint32_t i = 0; i < 256U / sizeof(S); ++i)
        if (m.lane[i] && src.lane[i] < 128U) ++dst.lane[src.lane[i]];
}
enum class GatherMaskMode { STORE_REG };
inline uint32_t& SqueezeCount()
{
    static thread_local uint32_t count = 0U;
    return count;
}
template <SpecialPurposeReg>
inline void ClearSpr()
{
    SqueezeCount() = 0U;
}
struct UnalignRegForStore {};
template <class T, GatherMaskMode>
inline void Squeeze(RegTensor<T>& dst, RegTensor<T>& src, MaskReg& m)
{
    uint32_t count = 0U;
    for (uint32_t i = 0; i < 256U / sizeof(T); ++i)
        if (m.lane[i]) dst.lane[count++] = src.lane[i];
    SqueezeCount() = count;
}
inline void StoreUnAlign(uint32_t*& dst, RegTensor<uint32_t>& src, UnalignRegForStore&)
{
    const uint32_t n = SqueezeCount();
    std::memcpy(dst, src.lane, n * 4U);
    dst += n;
}
inline void StoreUnAlignPost(uint32_t*&, UnalignRegForStore&) {}
}  // namespace MicroAPI
}  // namespace AscendC
