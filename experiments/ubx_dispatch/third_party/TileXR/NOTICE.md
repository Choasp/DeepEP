# TileXR 头文件来源

本目录的 `include/` 复制自 [TileXR](https://github.com/LingquLab/TileXR) 提交 `0797410beab1da40800611affc9c512cd42525ba` 的 `src/include/`，保留各文件原有版权和许可证声明。发布目录在以下三份头文件内维护局部扩展：

- `tilexr_rdma_device.h`：UB对齐字读取接口，以及调用方独占context的两阶段BeginRestore/FinishRestore；保留同步Restore接口和动态pending恢复；固定合法参数契约下删除QP/context重复校验，按固定批次计数恢复/保存pending，不再判别旧队列格式。
- `tilexr_rdma_wire.h`：CQ快照按字解码，兼容原字节型CPU模型；保留owner就绪与NIC错误，删除固定QP身份及序号审计。
- `tilexr_rdma_pipeline.h`：CQ consumer按字准备；删除等待路径的固定view版本/tag重复校验，保留背压、完成等待与错误状态。

仓库根目录的固定第三方依赖及其他阶段副本不受影响。

`tests/rdma/write_stubs/kernel_operator.h` 来自同一提交的同名测试文件，仅供 CPU 回归使用。

各文件适用的许可证以其原始声明为准。`LICENSE.profiling` 原样复制自同一版本的 `src/profiling/LICENSE`，对应 profiling 组件的 CANN Open Software License Agreement Version 2.0。部分其他头文件原始声明引用 Version 1.0；上游该提交根目录未附相应 LICENSE 文件。

## Native Host runtime sources

`runtime/` contains selected unchanged sources from TileXR
`0797410beab1da40800611affc9c512cd42525ba`: the RDMA provider/transport/config,
ibv_extend queue allocator, socket bootstrap, logging and Host status types.
The selected paths and SHA256 digests are recorded in `../../upstream.json`.
Original copyright and license notices remain in each source file. These sources
include Apache-2.0 components and files referring to CANN Open Software License
Agreement Version 1.0. The upstream revision does not carry that Version 1.0
license text at its repository root; the existing Version 2.0 profiling license
must not be interpreted as replacing those file-level terms.

The migrated operator comes from TileXR `8d22660c1e216a343ccab76f7b38221c47e6302a`,
`dispatch/dispatch-release`. Its kernel, helper algorithms and bundled device
headers are retained. The local Host facade, build integration and documentation
are adapted for DeepEP. No external `libtile-comm.so` is linked.
