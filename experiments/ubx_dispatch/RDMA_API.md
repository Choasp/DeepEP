# DeepEP 设备端 RDMA 接口

接口位于 [`rdma.hpp`](../../deep_ep/include/deep_ep/comm/rdma.hpp)，WQE 编码和队列计数位于
[`rdma_wire.hpp`](../../deep_ep/include/deep_ep/comm/rdma_wire.hpp)。kernel 自己构造和发布 WQE、
轮询 CQE、更新 completion 并执行 quiet；没有调用 SHMEM 对外提供的设备端 put、poll 或 quiet。
当前候选的实机验证状态见 [`VALIDATION.md`](VALIDATION.md#deepep-device-api-validation)。

## SHMEM 中三个入口的作用

参考源码固定为 CANN SHMEM `b41a8fa560b03ddfd9001052cd6002c6a28de809`，使用 HNS_1825 后端及
`ACLSHMEMI_HNS_1825_PI_ON_CHIP=1`。主要文件为：

- `src/device/gm2gm/engine/shmemi_device_rdma.h`：SQ、CQ、MR 的元数据结构。
- `src/device/gm2gm/engine/shmem_device_rdma.hpp`：QP 查询、put 和 quiet。
- `src/device/gm2gm/engine/rdma_backends/rdma_device_backend_hns_1825.hpp`：WQE、PI、doorbell 和 CQE。

`aclshmemi_rdma_sq_ctx` 描述已经创建好的 SQ，本身不创建 QP。`buf_addr` 指向 SQ，`depth` 是环容量，
`head_addr` 和 `tail_addr` 指向软件维护的 producer/completion。软件计数使用 host 字节序；
NIC 读取的 software doorbell record 使用大端字节序。`db_addr` 是硬件 doorbell 映射，
`db_sw_addr` 是软件记录。HNS_1825 的 WRITE 路径按 64 B SQ block 定位 WQE，不能直接把
控制面返回的 `wqe_size` 当成每条扩展 SGL WQE 的步长。

`aclshmemi_qp_info_fetch()` 从 instance 0 的设备元数据取出 QP-info 指针，随后按
`peer * qp_num + qp_idx` 查询该 peer 的 QP。SQ、CQ 和 MR 分开存放。新接口只引用这些结构定义
和元数据 accessor，自己实现发送及 completion，不包含 SHMEM 的整套设备端 RDMA 实现。

`aclshmemx_roce_put_nbi` 默认在 QP0 构造一个单 SGE WRITE；另有显式指定 QP 的变体。
HNS_1825 的单 SGE WQE 由 16 B control、32 B task 和 16 B SGE 组成，恰好占一个 64 B block。
发布前先把下一项置为 invalid，再写入当前项并更新 PI/doorbell。它可以为等待容量而轮询 CQ，
但返回时不保证所有已提交 WRITE 都完成。

SHMEM 把对称堆中的本地目标指针转换为远端地址：
`remote_mr.addr + (local_symmetric_pointer - local_heap_base)`，并从对应 MR 表读取 lkey/rkey。
引用 SHMEM 元数据的绑定方式要求输入确实来自该对称堆，不能用任意未注册的 `aclrtMalloc` 指针代替。

## 新接口及调用要求

函数和参数使用 `deep_ep::rdma` 命名空间及 snake_case 风格。

| 接口 | 行为 |
| --- | --- |
| `bind_queue(context, peer, qp_idx, ...)` | 查询 SHMEM 的 SQ/CQ/MR，校验对称堆范围并恢复状态。 |
| `bind_queue(context, queue, state_address)` | 绑定 Host 提供的统一 Queue 描述，支持当前原生 QP/MR。 |
| `post_send` | 发送一个连续本地片段，对应单 SGE WRITE。 |
| `post_send_sgl` | 把多个本地片段拼成一条远端连续 WRITE。 |
| `post_send_batch` | 发布已经编码好的 WQE 批次，仅批尾请求 completion；完成由 `poll_completion` / `quiet` 回收。 |
| `poll_completion` | 检查一个 CQE；尚未就绪时返回 `pending`，只推进已证明完成的边界。 |
| `quiet` | 在给定轮询预算内排空已提交批次。 |

同一物理 QP、state 和 pending FIFO 只允许一个 AIV 修改。SHMEM 的 QP0 留给 SDK 控制流量，
新接口独占 QP1 及以上的队列。即使 quiet 已完成，也不能再让 SHMEM 的发送函数操作这些队列：
加入 SGL 后，WR 序号与 SQ block 位置已经可能永久不同。

四个 SGE 的 WRITE 占两个 64 B SQ block，仍然只是一条 WR。接口分别保存 SQ block、WR 和 CQ 的位置。
每个 signaled 批尾对应一条 8 B pending 记录，保存该批次的 SQ/WR 结束位置。回收前检查 CQE 的
owner、opcode、QPN 和 WR counter；只有 error opcode `0x1e` 才把低字节当成 syndrome。
错误和超时会使队列保持失败状态，不会把尚未完成的 buffer 标为可复用。

发布顺序为：标记下一项 invalid，完成批次 body 的 UB→GM 搬运，最后发布首个 64 B block，
随后更新 PI/doorbell。跨物理 SQ 环末尾的 body 也遵守这一顺序。单 WR 的接口需要至少 512 B 的对齐 UB
scratch，预编码批次还需要额外的 WQE 空间。

持久化 GM state 必须按 64 B 对齐，两个 `bind_queue` 入口都会检查；它的序列化大小仍为 64 B。
Scalar 中的状态副本使用自然对齐，以免类型的对齐要求传播到整个调用栈。该布局已通过双卡 API 测试和 BS32/64/128 的完整 EP32 校验，结果见验证记录。
本地源数据、远端 MR 和队列资源必须保持有效，直到 quiet 成功且远端消费者停止使用。
远端消费仍由 dispatch 原有 epoch/flag 协议同步。

本地 GID index 是显式绑定参数。固定版本的 SHMEM SQ context 没有保存它，SDK 的 HNS_1825
发送实现把它写死为 1。测试机 node86 的 IPv4 RoCEv2 GID 是 1，node83 是 2；早期双卡测试在
node83 也使用 1 时 completion 超时，分别指定正确 index 后才双向通过。

## 实际适配的 dispatch

目标是 `experiments/ubx_dispatch` 的 standalone direct-launch 算子：两台服务器、每台 16 rank，
共 EP32，384 experts、TopK8、每 rank BS32/64/128、每卡 56 AIV。它保留双 payload landing group、
replicate4 路由交换、机内 MTE、本地发送及中转。这里没有适配 `ElasticBuffer` 的 Python
low-latency 入口，也没有改 combine。

输入仍是独立的 hidden、scales、weights 数组；输出仍是按本地 expert 排列的 4096 B record，
保留 payload 内嵌的 sourceRank/sourceToken/expertId/TopK slot，以及 13 个 expert prefix。
验证入口是 `tests/hardware/run_dispatch_node.py` 和 `ubx_dispatch_hardware_ep32`，不是
`tests/elastic/test_ep_low_latency.py --backend rdma`。

Host 沿用此前验证过的原生 QP/MR 创建及 IPC 映射。
[`rdma_binding.h`](include/ubx/rdma_binding.h) 把这些描述转换为新接口的 Queue；pending 环只使用
provider 已分配空间，例如在 8191 项中使用 4096 项，不扩张底层 buffer。

原生适配层在每次恢复时只读取一次 view/MR 快照，Host 在本次使用期间保持描述符不变。
发送核在 Vector 生成路由掩码期间恢复 QP 状态，随后才等待并打包规划结果。
原生绑定的 SQ/CQ 软件计数都指向本 AIV 独占的持久化 state，因此由调用方在 quiet 后统一 Save，
不在发布和回收时分别刷写每个计数。错误路径仍先保存失败状态再退出。
SQ 正文与 doorbell record 只通过 MTE3 写入，保留 S_MTE3 和 MTE3_S 依赖，完成后再通知 NIC；
不再对这些 MTE3 写入重复执行 Scalar cache 清理。Scalar 写入的 stop 字节仍清理并失效缓存，
NIC 写入的 CQE 在读取前仍失效缓存。这些优化只用于原生 dispatch 适配层，SHMEM 绑定使用的
通用 DeviceIo 仍逐项发布软件计数并保留原有缓存操作。

Payload 沿用原向量编码器，把 hidden/scales/weights/flag 四个片段编码为一条 WRITE，并保留
相邻 token 合包。新接口负责发布批次及验证批尾 CQE。Route QP 使用新封装的单片段发送和 quiet。
独立的 round-barrier kernel 在算子计时之外使用它自己的原生实现；其他 DeepEP 算子没有切换接口。

独立的双卡 API 测试另外使用真实 SHMEM QP 和对称堆 MR，检查单片段、四片段、completion 及跨
kernel launch 的计数恢复。无 NIC 的元数据/编码探针只检查局部执行，不代替这项通信测试或 EP32
输出正确性验证。Host 初始化和时钟校准不计入 dispatch 耗时；旧版本的性能不能代表本接口的性能。
