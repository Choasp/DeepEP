/* 功能：在寄存器中生成 SGE 地址和 WQE 字段，跨整批 WQE 并行写回 UB。
 * 所有权：调用核独占输出；Scatter索引单位为uint32_t元素，所有有效lane写入不同位置。
 * 同步：调用方先完成UB初始化和元数据准备，全部寄存器存储结束后统一V_S，再发布SQ。 */
#ifndef UBX_REGISTER_WQE_H
#define UBX_REGISTER_WQE_H
namespace ubx {
namespace WqeReg {
namespace R = AscendC::MicroAPI;
using Vec = R::RegTensor<uint32_t>;
using Mask = R::MaskReg;

// 每列在寄存器中转换端序后直接写最终wire位置，不建立native字段临时表。
__simd_callee__ inline void Field(__ubuf__ uint32_t* out, Vec& bases, uint32_t word,
    Vec& value, Mask& active) {
    Vec left,right,bits,wire,indices;
    R::ShiftRights(right,value,int16_t(8),active);
    R::Duplicate(bits,0x00ff00ffU);
    R::And(right,right,bits,active);
    R::ShiftLefts(left,value,int16_t(8),active);
    R::Duplicate(bits,0xff00ff00U);
    R::And(left,left,bits,active);
    R::Or(wire,right,left,active);
    R::ShiftRights(right,wire,int16_t(16),active);
    R::ShiftLefts(left,wire,int16_t(16),active);
    R::Or(wire,right,left,active);
    R::Adds(indices,bases,word,active);
    R::DataCopyScatter(out,wire,indices,active);
}
__simd_callee__ inline void Constant(__ubuf__ uint32_t* out, Vec& bases, uint32_t word,
    uint32_t value, Mask& active) {
    Vec wire,indices;
    // 固定模板字段只广播最终端序值，不执行逐lane的端序运算。
    R::Duplicate(wire,(value>>24U)|((value>>8U)&0xff00U)|((value<<8U)&0xff0000U)|(value<<24U));
    R::Adds(indices,bases,word,active);
    R::DataCopyScatter(out,wire,indices,active);
}
// uint32_t偏移加64位基地址；低位溢出时递增高位，支持各模板独立跨4 GiB。
__simd_callee__ inline void Address(Vec& low,Vec& high,Vec& tokens,uint32_t stride,
    uint64_t address,Mask& active) {
    Vec delta,base,one,zero,increment;
    Mask carry;
    R::Muls(delta,tokens,stride,active);
    R::Duplicate(base,uint32_t(address));
    R::Add(low,base,delta,active);
    R::Compare<uint32_t,AscendC::CMPMODE::LT>(carry,low,base,active);
    R::Duplicate(one,1U);R::Duplicate(zero,0U);
    R::Select(increment,one,zero,carry);
    R::Adds(high,increment,uint32_t(address>>32U),active);
}
// 一个 lane 对应一条 WQE，每列写入同一种字段的 SGE。
__simd_callee__ inline void Sge(__ubuf__ uint32_t* out,Vec& bases,uint32_t part,
    Vec& low,Vec& high,Vec& bytes,uint32_t key,Mask& active) {
    Field(out,bases,part*4U,high,active);
    Field(out,bases,part*4U+1U,low,active);
    Field(out,bases,part*4U+2U,bytes,active);
    Constant(out,bases,part*4U+3U,key,active);
}
} // namespace WqeReg
} // namespace ubx
#endif
