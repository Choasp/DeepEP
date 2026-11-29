# EP32 测试用例

固定32 rank、两台 server、每台16卡，384专家、每 rank 12专家、TopK=8，包含 BS32/64/128。默认 seed 为20261109，可独立重新生成并逐字节校验：

```bash
python3 testcase/generate_cases.py
python3 tests/test_case_data.py
```

| 目录 | 实际参与 rank | 每 rank 专家数 |
|---|---|---:|
| `ep32-2x2` | server0 的0/1、server1 的16/17 | 12 |
| `ep32-full` | 两个 server 的全部32 rank | 12 |
| `ep32-full-balanced`（仅BS32） | 两个 server 的全部32 rank | 12 |

均衡用例用于检查接收负载不均是否造成拖尾，生成命令为 `python3 testcase/generate_cases.py --balanced`。每个rank接收256条专家token记录、每个接收核处理16条（两个源rank各8条），每rank本地/跨server各128条。每个token路由到8个不同rank，其中本地/跨server各4个；每rank的12个专家各21或22条记录。总记录数8192，与原完整随机用例相同。设备仍只输入本rank路由。

实机控制器通过 `--case-dir testcase/ep32-full-balanced --bs 32` 选择该用例。比较不同实现时必须使用同一份路由和相同打点设置。均衡记录数不保证数据同时到达；应同时检查接收核完成时间分散度和末核关键路径，不能仅凭整体均值判断拖尾原因。

2×2仅限制参与集合，保留逻辑rank号。CPU路由参考按 `[32,BS,8]` 保存；未参与源的路由填 `UINT32_MAX`，参与源只路由到参与目的rank的专家。每源token覆盖0至8个本server命中，TopK槽位打乱，其余命中发向另一server；专家8–11参与抽样。完整用例从全部384专家无放回选8个。

`rank_bindings` 记录server与卡位映射。部署时保持逻辑同卡位跨server中转关系，不能把未参与rank的地址别名到已有卡。

每组 `manifest.json` 记录seed、参与rank、专家直方图、文件尺寸和SHA256。每档BS包含：

- `expert_ids.bin`：小端uint32全局路由参考，仅用于CPU oracle和证据。设备输入必须截取本rank的 `BS×8` 段，偏移为 `rank×BS×8×4` 字节、长度为 `BS×8×4` 字节；不得整表上传为算子输入。
- `expected.json`：各参与接收rank的专家counts、prefix、总输出行数和参考行文件区间。
- `expected_rows.bin`：每行16 B，四个小端uint32为 `(local_expert,source_rank,source_token,route_slot)`，按接收rank、专家、源rank、token、槽位排序。各rank区间由 `expected.json` 给出；payload与权重由测试程序按源token构造。

例如在仓库外生成完整用例：

```bash
python3 testcase/generate_cases.py --mode full --output /tmp/dispatch-cases
```

生成和CPU校验不会启动NPU。[实机验证入口](../tests/hardware/README.md)提供2×2及完整16×2模式；完整模式使用 `--local-ranks 16`。每rank使用12条独占业务QP及1条独立路由QP，设备同步路由。实机默认只测BS32；BS64/128须另行要求。常规批次10轮预热、50轮正式测量，trace仅导出最后正式轮round59。
