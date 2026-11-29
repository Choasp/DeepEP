/*
 * 功能：验证发送规划、WQE 编码、UB context、整表 doorbell、尾 CQE、保存恢复和错误路径。
 * 调用关系：覆盖 Dispatch 发送入口和 RDMAWriteTasks，使用 TileXR write_stubs 替代设备 I/O。
 * 验证边界：不模拟真实 NIC、SGE 到达时序或 NPU 缓存一致性。
 * Purpose: Exercise Debug/Release WQE bytes, UB contexts, doorbells, final CQEs, checkpoints and errors.
 * Calls: Uses TileXR's CPU I/O fixture; this is not a device or NIC ordering test.
 */
#include "kernel_operator.h"
#include "../kernel/dispatch.cpp"
#include "sender_reference.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x)                                            \
    do {                                                    \
        if (!(x)) {                                         \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x); \
            std::abort();                                   \
        }                                                   \
    } while (0)
namespace W = TileXR::RdmaWire;
using Task = TileXR::RDMAWriteTask;
using Sge = TileXRRDMADeviceSge;
using Options = TileXR::RDMAWriteTaskOptions;

// 基于 TileXR tests/rdma/test_rdma_write_options.cpp 的 CPU 队列 fixture；CQ 快照由测试提供。
struct Queue {
    static constexpr uint32_t depth = 1024U;
    alignas(64) std::array<uint8_t, depth * 64U> sq;
    alignas(64) std::array<uint8_t, depth * 64U> cq{};
    alignas(64) TileXRRDMADeviceState state{};
    alignas(64) std::array<uint64_t, 128> pending{};
    alignas(8) std::array<uint64_t, 256> doorbell{};
    alignas(32) std::array<uint8_t, W::kWriteTaskScratchBytes + TileXR::RDMAWriteContextBytes(128U) + 32U> scratch;
    uint32_t sqDbr = 0U, cqDbr = 0U;
    TileXRRDMADeviceView view{};
    Queue()
    {
        sq.fill(0xCC);
        scratch.fill(0xA5);
        view.version = TILEXR_RDMA_DEVICE_VERSION;
        view.structBytes = sizeof(view);
        view.localAddress = 0x100000000ULL;
        view.remoteAddress = 0x200000000ULL;
        view.localBytes = view.remoteBytes = 1ULL << 31;
        view.localKey = 0x12345678U;
        view.remoteKey = 0x87654321U;
        auto& q = view.queue;
        q.sq = reinterpret_cast<uint64_t>(sq.data());
        q.cq = reinterpret_cast<uint64_t>(cq.data());
        q.state = reinterpret_cast<uint64_t>(&state);
        q.doorbell = reinterpret_cast<uint64_t>(doorbell.data());
        q.sqDbr = reinterpret_cast<uint64_t>(&sqDbr);
        q.cqDbr = reinterpret_cast<uint64_t>(&cqDbr);
        q.doorbellBytes = sizeof(doorbell);
        q.qpn = 7U;
        q.sqDepth = q.cqDepth = depth;
        q.sqEntryBytes = q.cqEntryBytes = 64U;
        q.maxSendSge = TILEXR_RDMA_DEVICE_MAX_SGE;
        q.maxSendWr = 128U;
        q.pendingBatches = reinterpret_cast<uint64_t>(pending.data());
        q.pendingCapacity = 128U;
        q.queueAbi = TILEXR_RDMA_QUEUE_ABI_UBNIC_V2;
        q.dbMode = TILEXR_RDMA_DB_HARD;
        q.sqDbValue = W::MakeSqDbValue(q.qpn, 1, 5, 0);
    }
    AscendC::LocalTensor<uint8_t> Ub()
    {
        return {scratch.data(), uint32_t(scratch.size() - 32U)};
    }
    AscendC::LocalTensor<uint8_t> Storage()
    {
        return Ub()[W::kWriteTaskScratchBytes];
    }
    void Log()
    {
        auto& log = RdmaWriteTest::ActivityLog();
        log = {};
        log.state = view.queue.state;
        log.pending = view.queue.pendingBatches;
        log.pendingBytes = uint32_t(pending.size() * 8U);
        log.view = reinterpret_cast<uint64_t>(&view);
        log.viewBytes = sizeof(view);
    }
    uint64_t Be(uint32_t offset, uint32_t bytes) const
    {
        uint64_t value = 0U;
        for (uint32_t i = 0U; i < bytes; ++i) {
            value = (value << 8) | sq.at(offset + i);
        }
        return value;
    }
    void Completion(uint32_t count, const TileXRRDMADeviceState* retained = nullptr)
    {
        const auto& current = retained == nullptr ? state : *retained;
        const uint64_t wr = current.reserved[0] == 0U ? current.cqConsumer : current.reserved[1];
        const uint32_t offset = uint32_t(current.cqConsumer + W::PendingBatchCount(current)) * 64U;
        cq.at(offset) = uint8_t(view.queue.qpn);
        cq.at(offset + 7U) = 0x24U;
        cq.at(offset + 30U) = uint8_t(wr + count - 1U);
        cq.at(offset + 31U) = uint8_t((wr + count - 1U) >> 8);
    }
};

static uint32_t Submit(Queue& q, const std::vector<Task>& tasks, const std::vector<Sge>& sges,
                       const Options& options = {})
{
    return TileXR::RDMAWriteTasks(&q.view, tasks.data(), uint32_t(tasks.size()), sges.data(), uint32_t(sges.size()),
                                  options, q.Ub());
}

// 在每次敲门的当时检查SQ，而不是只检查全部提交结束后的最终镜像。
// 独立复用原标量编码器作为wire字节oracle，不复刻向量实现。
struct ScalarWire {
    std::vector<uint8_t> data;
    ScalarWire() : data(W::kPipelineSgeScratchBytes, 0xA5U) {}
    void SetWord(uint32_t offset, uint32_t value)
    {
        std::memcpy(data.data() + offset, &value, 4U);
    }
};
struct VisibilityIO : W::TaskQueueIO {
    Queue& queue;
    const std::vector<Task>& tasks;
    const std::vector<Sge>& sges;
    uint32_t posted = 0U, blocks = 0U;
    VisibilityIO(Queue& q, TileXR::RDMAWriteContext& context, const std::vector<Task>& t, const std::vector<Sge>& s)
        : TaskQueueIO(context, q.Ub()), queue(q), tasks(t), sges(s)
    {
    }
    uint32_t published = 0U;
    uint64_t stopAddress = 0U;
    void PublishAsync(uint64_t address, uint32_t offset, uint32_t bytes)
    {
        CHECK(published == 0U && offset == W::kStopOffset && bytes == 64U);
        ++published;
        // 延迟读取stop源UB，直到Vector完成且正文开始发布，检查编码没有覆盖仍在途的stop。
        stopAddress = address;
    }
    void Publish(uint64_t address, uint32_t offset, uint32_t bytes)
    {
        if (offset == W::kStopOffset) {
            CHECK(published == 0U && bytes == 64U);
        }
        // 发布正文时入口仍未可见；首BB commit前整表正文已完成，stop已安装。
        if (offset == W::kPipelineWqeOffset + 64U) {
            CHECK(published == 1U);
            CHECK(address == queue.view.queue.sq + 64U);
            CHECK(queue.sq.at(0U) == 0xCCU);
            CHECK(stopAddress != 0U);
            TaskQueueIO::PublishAsync(stopAddress, W::kStopOffset, 64U);
            stopAddress = 0U;
        }
        if (offset == W::kPipelineWqeOffset) {
            CHECK(published == 1U || published == 2U);
            CHECK(address == queue.view.queue.sq && bytes == 64U);
            CHECK(queue.sq.at(0U) == 0xCCU);
            CHECK(stopAddress == 0U);
        }
        ++published;
        TaskQueueIO::Publish(address, offset, bytes);
    }
    void Ring(uint64_t address, uint64_t value)
    {
        CHECK(stopAddress == 0U);
        const uint32_t end = uint32_t(tasks.size());
        for (; posted < end; ++posted) {
            const auto& task = tasks[posted];
            const uint32_t base = blocks * 64U;
            CHECK(queue.sq.at(base) == 0x40U);
            CHECK(queue.Be(base + 32U, 8U) == queue.view.remoteAddress + task.remoteOffset);
            CHECK(bool(queue.Be(base + 16U, 4U) & (1U << 29)) == (posted + 1U == tasks.size()));
            for (uint32_t i = 0U; i < task.numSge; ++i) {
                const auto& sge = sges[task.firstSge + i];
                CHECK(queue.Be(base + 48U + i * 16U, 8U) == queue.view.localAddress + sge.localOffset);
                CHECK(queue.Be(base + 56U + i * 16U, 4U) == sge.bytes);
            }
            blocks += W::WqeBlocks(task.numSge);
        }
        CHECK(queue.sq.at(blocks * 64U) == 0xFFU);
        CHECK(address == W::SqDbAddress(queue.view.queue, blocks));
        CHECK(value == W::SqDbValue(queue.view.queue.sqDbValue, blocks));
        if (queue.view.queue.dbMode == TILEXR_RDMA_DB_SOFT) {
            CHECK(queue.sqDbr == W::BigEndianWord(blocks));
        }
        QueueIO::Ring(address, value);
    }
};

static void MixedTasks()
{
    // 五/十 SGE 混合、离散源地址、不等间隔目标地址，以及奇数列表和整表单次doorbell。
    for (uint32_t mode : {TILEXR_RDMA_DB_HARD, TILEXR_RDMA_DB_SOFT}) {
        // 额外覆盖单SGE单BB：没有正文搬出，stop必须先同步完成。
        for (const auto& scenario : {std::pair<uint32_t, bool>{1U, true},
                                     {1U, false},
                                     {2U, false},
                                     {3U, false},
                                     {5U, false},
                                     {22U, false},
                                     {64U, false}}) {
            const uint32_t count = scenario.first;
            const bool singleBlock = scenario.second;
            Queue q;
            q.view.queue.dbMode = mode;
            q.view.localAddress = 0x1234FFFFF000ULL;
            q.view.remoteAddress = 0x6789FFFFE000ULL;
            std::vector<Task> tasks;
            std::vector<Sge> sges;
            for (uint32_t t = 0U; t < count; ++t) {
                const uint32_t n =
                    singleBlock ? 1U : (count == 22U ? (t % 2U == 0U ? 1U : 16U) : (t % 2U == 0U ? 5U : 10U));
                tasks.push_back({uint64_t(t * t + 7U) * 8192U, uint32_t(sges.size()), n});
                for (uint32_t i = 0U; i < n; ++i) {
                    const uint32_t lengths[5] = {3584U, 112U, 16U, 32U, 32U};
                    sges.push_back({uint64_t(64U - t) * 65536U + i * 4096U, lengths[i % 5U], 0U});
                }
            }
            Options options;
            q.Completion(count);
            q.Log();
            TileXR::RDMAWriteContext context(q.Storage());
            CHECK(context.Restore(&q.view) == 0U);
            const auto metadata = RdmaWriteTest::ActivityLog();
            VisibilityIO io(q, context, tasks, sges);
            W::NullTaskTrace trace;
            CHECK(W::PutWriteTasks(q.view, tasks.data(), count, sges.data(), uint32_t(sges.size()), options, io,
                                   trace) == 0U);
            CHECK(io.posted == count);
            CHECK(io.published == (mode == TILEXR_RDMA_DB_SOFT ? 4U : 3U) - (singleBlock ? 1U : 0U));
            ScalarWire oracle;
            uint32_t oracleBlocks = 0U;
            for (uint32_t t = 0U; t < count; ++t) {
                struct Shifted {
                    ScalarWire& io;
                    uint32_t delta;
                    void SetWord(uint32_t offset, uint32_t value)
                    {
                        io.SetWord(offset + delta, value);
                    }
                } shifted{oracle, oracleBlocks * 64U};
                const auto& task = tasks[t];
                uint32_t total = 0U;
                for (uint32_t i = 0U; i < task.numSge; ++i) total += sges[task.firstSge + i].bytes;
                W::EncodePipelineSgeWrite(shifted, 0U, q.view, oracleBlocks, t, sges.data() + task.firstSge,
                                          task.numSge, 0U, task.remoteOffset, total, t + 1U == count);
                oracleBlocks += W::WqeBlocks(task.numSge);
            }
            CHECK(std::memcmp(q.sq.data(), oracle.data.data() + W::kPipelineWqeOffset, oracleBlocks * 64U) == 0);
            CHECK(RdmaWriteTest::ActivityLog().rings == 1U);
            CHECK(RdmaWriteTest::ActivityLog().reads == metadata.reads);
            CHECK(q.state.completed == 0U && q.state.cqConsumer == 0U);
            uint32_t blocks = 0U;
            for (uint32_t t = 0U; t < count; ++t) {
                const uint32_t base = blocks * 64U;
                CHECK(q.Be(base + 32U, 8U) == q.view.remoteAddress + tasks[t].remoteOffset);
                uint32_t expectedBytes = 0U;
                for (uint32_t i = 0U; i < tasks[t].numSge; ++i) expectedBytes += sges[tasks[t].firstSge + i].bytes;
                CHECK(q.Be(base + 20U, 4U) == expectedBytes);
                CHECK(bool(q.Be(base + 16U, 4U) & (1U << 29)) == (t + 1U == count));
                CHECK(q.sq.at(base) == 0x40U);
                CHECK(((q.Be(base + 2U, 2U) >> 12) & 3U) == (t & 3U));
                for (uint32_t i = 0U; i < tasks[t].numSge; ++i) {
                    const auto& sge = sges[tasks[t].firstSge + i];
                    CHECK(q.Be(base + 48U + i * 16U, 8U) == q.view.localAddress + sge.localOffset);
                    CHECK(q.Be(base + 56U + i * 16U, 4U) == sge.bytes);
                }
                blocks += W::WqeBlocks(tasks[t].numSge);
            }
            CHECK(context.State().producer == blocks && q.sq.at(blocks * 64U) == 0xFFU);
            CHECK(TileXR::RDMAWait(&q.view, q.Ub(), context, 3U) == 0U);
            CHECK(context.State().completed == blocks && context.State().cqConsumer == 1U);
            const auto after = RdmaWriteTest::ActivityLog();
            CHECK(after.reads == metadata.reads + 1U);
            CHECK(after.metadataReads == metadata.metadataReads && after.metadataWrites == metadata.metadataWrites);
            CHECK(after.viewInvalidations == metadata.viewInvalidations);
            CHECK(q.state.producer == 0U && q.pending[0] == 0U);
            CHECK(context.Save() == 0U && q.state.completed == blocks);
            if (mode == TILEXR_RDMA_DB_SOFT) {
                CHECK(q.sqDbr == W::BigEndianWord(blocks));
            }
            for (uint32_t i = uint32_t(q.scratch.size() - 32U); i < q.scratch.size(); ++i) {
                CHECK(q.scratch.at(i) == 0xA5U);
            }
        }
    }
}

static void InvalidListDoesNotPost()
{
    // 非法任务位于列表末尾时也必须在第一次发布前被发现。
    for (uint32_t kind = 0U; kind < 11U; ++kind) {
#if !TILEXR_RDMA_DEBUG
        if (kind <= 6U || kind == 9U) {
            continue;
        }  // Release 的调用方保证参数和 MR 范围合法。
#endif
        Queue q;
        std::vector<Task> tasks{{0U, 0U, 1U}, {64U, 1U, 1U}};
        std::vector<Sge> sges{{0U, 8U, 0U}, {128U, 8U, 0U}};
        Options options;
        if (kind == 0U) {
            tasks.back().firstSge = UINT32_MAX;
        }
        if (kind == 1U) {
            tasks.back().numSge = 0U;
        }
        if (kind == 2U) {
            tasks.back().numSge = 17U;
        }
        if (kind == 3U) {
            sges.back().localOffset = UINT64_MAX;
        }
        if (kind == 4U) {
            sges.back().bytes = 0U;
        }
        if (kind == 5U) {
            sges.back().reserved = 1U;
        }
        if (kind == 6U) {
            tasks.back().remoteOffset = UINT64_MAX;
        }
        if (kind == 7U) {
            options.maxInFlight = 0U;
        }
        if (kind == 8U) {
            options.maxInFlight = 1U;
        }
        if (kind == 9U) {
            options.maxPolls = 0U;
        }
        if (kind == 10U) {
            tasks.resize(65U, tasks[0]);
        }
        const auto before = q.state;
        q.Log();
        CHECK(Submit(q, tasks, sges, options) == TILEXR_RDMA_DEVICE_INVALID);
        CHECK(std::memcmp(&q.state, &before, sizeof(before)) == 0);
        CHECK(RdmaWriteTest::ActivityLog().rings == 0U &&
              RdmaWriteTest::ActivityLog().publications == RdmaWriteTest::ActivityLog().metadataWrites);
        CHECK(q.sq.at(0U) == 0xCCU);
    }
    Queue q;
    RdmaWriteTest::ActivityLog() = {};
    CHECK(TileXR::RDMAWriteTasks(&q.view, nullptr, 0U, nullptr, 0U, {}, q.Ub()) == 0U);
    CHECK(RdmaWriteTest::ActivityLog().rings == 0U && q.state.producer == 0U);
#if TILEXR_RDMA_DEBUG
    CHECK(TileXR::RDMAWriteTasks(&q.view, nullptr, 1U, nullptr, 0U, {}, q.Ub()) == TILEXR_RDMA_DEVICE_INVALID);
#endif
}

static void RepeatedCallsAndErrors()
{
    Queue q;
    std::vector<Task> tasks{{0U, 0U, 1U}, {128U, 1U, 4U}, {64U, 0U, 1U}};
    std::vector<Sge> sges(5U, Sge{8U, 8U, 0U});
    q.view.queue.pendingCapacity = 2U;
    // 调用方逐轮显式回收 CQ，再复用 pending FIFO；新旧接口共用状态。
    for (uint32_t round = 0U; round < 3U; ++round) {
        q.Completion(3U);
        CHECK(Submit(q, tasks, sges) == 0U);
        CHECK(TileXR::RDMAWait(&q.view, q.Ub(), 3U) == 0U);
    }
    CHECK(q.state.cqConsumer == 3U && q.state.completed == q.state.producer);
    q.Completion(1U);
    TileXR::RDMAWriteOptions old;
    CHECK(TileXR::RDMAWrite(&q.view, 0U, 0U, 8U, old, q.Ub()) == 0U);
    CHECK(TileXR::RDMAWait(&q.view, q.Ub(), 3U) == 0U && q.state.cqConsumer == 4U);

    // 超时保留 pending 并沿用 poisoned 状态，不能将未完成的数据误认为可以复用。
    Queue timeout;
    timeout.cq.fill(0xFFU);
    CHECK(Submit(timeout, tasks, sges) == 0U);
    CHECK(TileXR::RDMAWait(&timeout.view, timeout.Ub(), 2U) == TILEXR_RDMA_DEVICE_TIMEOUT);
    CHECK(timeout.state.completed == 0U && W::PendingBatchCount(timeout.state) == 1U);
}

// 实际 context API 经三项 FIFO 回绕、在途 checkpoint 和重新恢复后继续消费。
// Restore/Save 是唯一允许访问 GM metadata 的边界；两种编译路径都必须满足。
static void RetainedContextRoundtrip()
{
    Queue q;
    q.view.queue.pendingCapacity = 3U;
    q.Log();
    TileXR::RDMAWriteContext context(q.Storage());
    CHECK(context.Restore(&q.view) == 0U);
    const auto initial = RdmaWriteTest::ActivityLog();
    const Task tasks[] = {{0U, 0U, 1U}, {128U, 0U, 1U}};
    const Sge sges[] = {{8U, 8U, 0U}};
    for (uint32_t i = 0U; i < 4U; ++i) {
        const auto state = context.State();
        q.Completion(2U, &state);
        CHECK(TileXR::RDMAWriteTasks(&q.view, tasks, 2U, sges, 1U, {}, q.Ub(), context) == 0U);
        // 第四批复用 FIFO 槽前，调用方显式完成前三批；提交本身不消费 CQ。
        if (i == 2U) {
            CHECK(TileXR::RDMAWait(&q.view, q.Ub(), context, 3U) == 0U);
        }
    }
    CHECK(context.State().cqConsumer == 3U && W::PendingBatchCount(context.State()) == 1U);
    CHECK(context.State().reserved[3] == 2U && q.state.producer == 0U);
    const auto posted = RdmaWriteTest::ActivityLog();
    CHECK(posted.metadataReads == initial.metadataReads && posted.metadataWrites == initial.metadataWrites);
    CHECK(posted.viewInvalidations == initial.viewInvalidations);
    CHECK(posted.rings == 4U && posted.reads == initial.reads + 3U);
    CHECK(context.Save() == 0U && q.state.producer == 8U && q.pending[0] != 0U);

    alignas(32) std::array<uint8_t, TileXR::RDMAWriteContextBytes(128U)> next{};
    TileXR::RDMAWriteContext restored({next.data(), uint32_t(next.size())});
    CHECK(restored.Restore(&q.view) == 0U);
    const auto checkpoint = RdmaWriteTest::ActivityLog();
    // 标准 WRITE 和 task API 共用 V3 FIFO，不能各自维护一套进度。
    const auto state = restored.State();
    q.Completion(1U, &state);
    CHECK(TileXR::RDMAWrite(&q.view, 16U, 64U, 8U, {}, q.Ub(), restored) == 0U);
    CHECK(TileXR::RDMAWait(&q.view, q.Ub(), restored, 3U) == 0U);
    CHECK(restored.State().cqConsumer == 5U && restored.State().completed == 9U);
    CHECK(q.state.cqConsumer == 3U);
    const auto waited = RdmaWriteTest::ActivityLog();
    CHECK(waited.metadataReads == checkpoint.metadataReads && waited.metadataWrites == checkpoint.metadataWrites);
    CHECK(waited.viewInvalidations == checkpoint.viewInvalidations);
    CHECK(restored.Save() == 0U && q.state.completed == 9U && W::PendingBatchCount(q.state) == 0U);
}

// 等待动态state后保留回绕pending及sticky error；调用方遵守Begin/Finish/Save次序。
static void PrefetchedContextRoundtrip()
{
    Queue q;
    q.Log();
    q.state.producer = 41U;
    q.state.completed = 37U;
    q.state.cqConsumer = 127U;
    q.state.error = TILEXR_RDMA_DEVICE_TIMEOUT;
    q.state.reserved[0] = W::kPipelineStateTag;
    q.state.reserved[2] = 129U;
    q.state.reserved[3] = 4U;
    q.pending[127] = 2U;
    q.pending[0] = 2U;
    TileXR::RDMAWriteContext context(q.Storage());
    Stage2KernelTest::DeferNextMte2() = true;
    CHECK(context.BeginRestore(&q.view) == 0U && !context.Loaded());
    CHECK(bool(Stage2KernelTest::DeferredMte2()));
    CHECK(RdmaWriteTest::ActivityLog().metadataWrites == 0U);
    CHECK(context.FinishRestore() == 0U && context.Loaded());
    CHECK(!Stage2KernelTest::DeferredMte2());
    const auto state = context.State();
    CHECK(std::memcmp(&state, &q.state, sizeof(state)) == 0);
    CHECK(context.Pending(q.view.queue.pendingBatches + 127U * 8U) == 2U);
    CHECK(context.Pending(q.view.queue.pendingBatches) == 2U);
    CHECK(context.Save() == 0U && q.state.error == TILEXR_RDMA_DEVICE_TIMEOUT);
}

// 提交不按累计 WR 数等待 CQ；显式 Wait 超时后保留 pending，并可 Save/Restore 错误状态。
static void ContextExplicitWaitFailure()
{
    Queue q;
    q.Log();
    q.cq.fill(0xFFU);
    TileXR::RDMAWriteContext context(q.Storage());
    CHECK(context.Restore(&q.view) == 0U);
    const Task task{0U, 0U, 1U};
    const Sge sge{8U, 8U, 0U};
    Options options;
    options.maxInFlight = 1U;
    options.maxPolls = 2U;
    const auto initial = RdmaWriteTest::ActivityLog();
    CHECK(TileXR::RDMAWriteTasks(&q.view, &task, 1U, &sge, 1U, options, q.Ub(), context) == 0U);
    CHECK(TileXR::RDMAWriteTasks(&q.view, &task, 1U, &sge, 1U, options, q.Ub(), context) == 0U);
    CHECK(RdmaWriteTest::ActivityLog().reads == initial.reads);
    CHECK(TileXR::RDMAWait(&q.view, q.Ub(), context, options.maxPolls) == TILEXR_RDMA_DEVICE_TIMEOUT);
    CHECK(context.State().completed == 0U && W::PendingBatchCount(context.State()) == 2U);
    CHECK(RdmaWriteTest::ActivityLog().rings == 2U && q.state.error == 0U);
    CHECK(context.Save() == 0U && q.state.error == TILEXR_RDMA_DEVICE_TIMEOUT);
    TileXR::RDMAWriteContext restored(q.Storage());
    CHECK(restored.Restore(&q.view) == 0U);
    CHECK(TileXR::RDMAWait(&q.view, q.Ub(), restored, options.maxPolls) == TILEXR_RDMA_DEVICE_POISONED);
}

// 对照现有 trace 导出器的固定事件编号，防止迁移上游 observer 后诊断入口漏记 CQ 回收。
struct EventTrace {
    std::vector<uint32_t> events;
    template <class Event>
    void Mark(Event event, uint32_t = 0U, uint32_t = 0U, uint32_t = 0U)
    {
        events.push_back(uint32_t(event));
    }
};

// 直接执行发送者的Restore→提交→等待→Save，核对正常进度和既有诊断事件顺序。
static void SenderWaitAndSave()
{
    const Task task{0U, 0U, 1U};
    const Sge sge{8U, 8U, 0U};
    Queue q;
    q.Log();
    q.Completion(1U);
    alignas(32) std::array<uint8_t, kWorkspaceBytes> workspace{};
    const AscendC::LocalTensor<uint8_t> ub{workspace.data(), uint32_t(workspace.size())};
    EventTrace detail;
    CHECK(SubmitAndWait(&q.view, &task, 1U, &sge, 1U, ub, detail) == 0U);
    const std::vector<uint32_t> events{34, 100, 103, 104, 105, 106, 107, 108, 109, 35, 38, 110, 111, 113, 112, 39};
    std::vector<uint32_t> parent;
    for (auto event : detail.events)
        if (event < 1200U) parent.push_back(event);
    CHECK(parent == events);
    CHECK(RdmaWriteTest::ActivityLog().metadataReads == 1U);
    CHECK(RdmaWriteTest::ActivityLog().metadataWrites == 1U);
    CHECK(q.state.producer == 1U && q.state.completed == 1U);
    CHECK(q.state.cqConsumer == 1U && W::PendingBatchCount(q.state) == 0U);
}

// 打点处只延迟一次state读取，不延迟先前路由读取；PlanEnd前必须已完成收尾。
struct PrefetchTrace {
    bool armed = false, sawFinish = false;
    template <class Event>
    void Mark(Event marker, uint32_t = 0U, uint32_t = 0U, uint32_t = 0U)
    {
        const uint32_t event = uint32_t(marker);
        if (event == ubx::profile::QpPrefetchBegin) {
            Stage2KernelTest::DeferNextMte2() = true;
            armed = true;
        }
        if (event == ubx::profile::QpPrefetchEnd) CHECK(bool(Stage2KernelTest::DeferredMte2()));
        if (event == ubx::profile::QpRestoreFinishBegin) {
            CHECK(bool(Stage2KernelTest::DeferredMte2()));
            sawFinish = true;
        }
        if (event == ubx::profile::PlanEnd) CHECK(!Stage2KernelTest::DeferredMte2());
    }
};

// 合法空任务与有效发送均须完成已下发的state预取，空任务不敲门。
static void SenderPrefetchExitPaths()
{
    for (bool active : {false, true}) {
        Queue q;
        q.Log();
        std::array<uint32_t, 32U * ubx::kTopK> routes;
        routes.fill(UINT32_MAX);
        if (active) routes[0] = 16U * ubx::kExpertsPerRank;
        alignas(32) std::array<uint8_t, kWorkspaceBytes> workspace{};
        ubx::SenderLaunchArgs args{};
        args.config = {0U, 32U, {0U, 4096U, 8192U, 12288U, 12352U, 0U}};
        args.expertIds = reinterpret_cast<uint64_t>(routes.data());
        args.qpViews = reinterpret_cast<uint64_t>(&q.view);
        PrefetchTrace trace;
        bool received = false;
        const auto receive = [&]() {
            CHECK(RdmaWriteTest::ActivityLog().rings == uint32_t(active) && q.state.cqConsumer == 0U);
            received = true;
            if (active) q.Completion(1U);
            return 0U;
        };
        CHECK(Send(args, 0U, {workspace.data(), uint32_t(workspace.size())}, trace, nullptr, receive) == 0U);
        CHECK(received);
        CHECK(trace.armed && trace.sawFinish && !Stage2KernelTest::DeferredMte2());
        CHECK(RdmaWriteTest::ActivityLog().rings == uint32_t(active));
        if (active)
            CHECK(q.state.producer == 2U && q.state.completed == 2U);
        else
            CHECK(RdmaWriteTest::ActivityLog().metadataWrites == 0U);
    }
}

// 检查两个落点各自收到的 token 及包长，验证未命中的 QP 不提交 WQE。
static void RankGroupPayload(uint32_t bs, uint32_t rank)
{
    const uint32_t remoteRank = ubx::RemoteServer(rank, 0U) * ubx::kRanksPerServer;
    const uint32_t upper = (remoteRank + ubx::kPayloadGroupRanks) * ubx::kExpertsPerRank;
    const uint32_t lower = remoteRank * ubx::kExpertsPerRank;
    std::vector<uint32_t> routes(bs * ubx::kTopK, UINT32_MAX);
    routes[0] = upper - 1U;
    routes[1] = upper;
    routes[ubx::kTopK] = lower;
    routes[ubx::kTopK + 1U] = lower + 1U;
    routes[2U * ubx::kTopK] = upper;
    routes[3U * ubx::kTopK] = rank * ubx::kExpertsPerRank;
    routes[(bs - 1U) * ubx::kTopK] = lower;
    routes[bs * ubx::kTopK - 1U] = upper;
    const ubx::SendTask expected[][3] = {{{0U, 2U}, {bs - 1U, 1U}, {}}, {{0U, 1U}, {2U, 1U}, {bs - 1U, 1U}}};
    const uint32_t sourceSlot = rank / ubx::kRanksPerServer * bs;
    std::array<TileXRRDMADeviceView, ubx::kActiveSenderCores> views{};
    for (uint32_t core = 0U; core < views.size(); ++core) {
        const uint32_t group = core / ubx::kPayloadGroupSenders;
        const uint32_t owner = core % ubx::kPayloadGroupSenders;
        const ubx::SendTask packet = owner < 3U ? expected[group][owner] : ubx::SendTask{};
        Queue queue;
        queue.Log();
        queue.view.remoteAddress += uint64_t(group) * 0x100000000ULL;
        views[core] = queue.view;
        alignas(32) std::array<uint8_t, kWorkspaceBytes> workspace{};
        ubx::SenderLaunchArgs args{};
        args.config = {rank, bs, {0U, 4096U, 8192U, 12288U, 12352U, 0U}};
        args.expertIds = reinterpret_cast<uint64_t>(routes.data());
        args.qpViews = reinterpret_cast<uint64_t>(views.data());
        ubx::NoSenderProfile trace;
        const auto receive = [&]() {
            CHECK(RdmaWriteTest::ActivityLog().rings == uint32_t(packet.token_count != 0U));
            if (packet.token_count != 0U) queue.Completion(1U);
            return 0U;
        };
        CHECK(Send(args, core, {workspace.data(), uint32_t(workspace.size())}, trace, nullptr, receive) == 0U);
        const uint32_t blocks = 2U * uint32_t(packet.token_count != 0U);
        CHECK(queue.state.producer == blocks && queue.state.completed == blocks);
        if (packet.token_count != 0U) {
            CHECK(queue.Be(20U, 4U) == packet.token_count * 3744U + 32U);
            CHECK(queue.Be(32U, 8U) ==
                  queue.view.remoteAddress + (sourceSlot + packet.first_source_token) * ubx::kRelaySlotBytes);
        }
    }
}

// 固定格式生产编码与独立标量 wire oracle 逐字节比较，覆盖单包、双包、地址进位及 SQ 顺序。
static void CompactPackets()
{
    for (uint32_t bs : {32U, 64U, 128U})
        for (uint32_t pattern = 0; pattern < 3U; ++pattern)
            for (uint32_t rank : {0U, 16U, ubx::kRanks - 1U})
                for (uint32_t group = 0; group < ubx::kPayloadRankGroups; ++group) {
                    std::vector<uint32_t> routes(bs * 8U, UINT32_MAX);
                    const uint32_t firstRank =
                        ubx::RemoteServer(rank, 0U) * ubx::kRanksPerServer + group * ubx::kPayloadGroupRanks;
                    const uint32_t expert = firstRank * ubx::kExpertsPerRank;
                    for (uint32_t t = 0; t < bs; ++t)
                        if (pattern == 0U || (pattern == 1U ? t % 2U == 0U : t % 7U < 4U)) routes[t * 8U] = expert;
                    struct Routes {
                        const std::vector<uint32_t>& v;
                        uint32_t operator()(uint32_t i) const
                        {
                            return v[i];
                        }
                    } reader{routes};
                    ubx::SendTask packets[ubx::kMaxTasks];
                    uint32_t packetCount = 0;
                    CHECK(sender_reference::GenerateTasks(bs, firstRank, ubx::kPayloadGroupRanks, reader, packets,
                                                          packetCount) == 0U);
                    alignas(32) std::array<uint32_t, ubx::kMaxTasks * 2U> fields{};
                    alignas(32) std::array<uint8_t, ubx::kVectorPlanBytes> scratch{};
                    const AscendC::LocalTensor<uint32_t> records{fields.data(), uint32_t(fields.size())};
                    const AscendC::LocalTensor<uint8_t> plan{scratch.data(), uint32_t(scratch.size())};
                    ubx::CompareRouteMasks(bs, firstRank, ubx::kPayloadGroupRanks,
                                           {routes.data(), uint32_t(routes.size())}, plan);
                    uint32_t count = 0U;
                    ubx::PackFullMasks(bs, plan, records, count);
                    CHECK(count == packetCount);
                    for (uint32_t i = 0; i < packetCount; ++i) {
                        CHECK(fields[i * 2U] == packets[i].first_source_token);
                        CHECK(fields[i * 2U + 1U] == packets[i].token_count);
                    }
                    for (uint32_t owner = 0; owner < ubx::kPayloadGroupSenders; ++owner)
                        for (uint32_t mode : {TILEXR_RDMA_DB_HARD, TILEXR_RDMA_DB_SOFT}) {
                            const auto range = ubx::OwnedTasks(packetCount, owner);
                            Queue q;
                            q.Log();
                            q.view.queue.dbMode = mode;
                            q.view.localAddress = 0x1234FFFFF000ULL;
                            q.view.remoteAddress = 0x5678FFFFF000ULL;
                            q.view.localBytes = q.view.remoteBytes = 1ULL << 36U;
                            ubx::SenderConfig config{
                                rank, bs, {0x100U, 0x100001020ULL, 0x3000U, 0x200004000ULL, 0x5000U, 0x7000U}};
                            std::vector<Task> tasks;
                            std::vector<Sge> sges;
                            for (uint32_t i = 0; i < range.count; ++i) {
                                Task task{};
                                Sge packetSges[8];
                                const auto& packet = packets[range.first + i];
                                CHECK(sender_reference::BuildTaskWrites(config, packet, &task, packetSges,
                                                                        uint32_t(sges.size())) == 1U);
                                tasks.push_back(task);
                                sges.insert(sges.end(), packetSges, packetSges + task.numSge);
                            }
                            TileXR::RDMAWriteContext context(q.Storage());
                            CHECK(context.Restore(&q.view) == 0U);
                            VisibilityIO io(q, context, tasks, sges);
                            W::NullTaskTrace trace;
                            ubx::CompactWqeBatch batch(config, records, range, q.Ub());
                            CHECK(batch.Post(q.view, io, trace) == 0U);
                            ScalarWire oracle;
                            uint32_t block = 0;
                            for (uint32_t t = 0; t < tasks.size(); ++t) {
                                uint32_t bytes = 0;
                                for (uint32_t j = 0; j < tasks[t].numSge; ++j)
                                    bytes += sges[tasks[t].firstSge + j].bytes;
                                W::EncodePipelineSgeWrite(oracle, 0U, q.view, block, t, sges.data() + tasks[t].firstSge,
                                                          tasks[t].numSge, 0U, tasks[t].remoteOffset, bytes,
                                                          t + 1U == tasks.size());
                                CHECK(std::memcmp(q.sq.data() + block * 64U, oracle.data.data() + W::kPipelineWqeOffset,
                                                  W::WqeBlocks(tasks[t].numSge) * 64U) == 0);
                                block += W::WqeBlocks(tasks[t].numSge);
                            }
                            CHECK(RdmaWriteTest::ActivityLog().rings == uint32_t(range.count != 0U));
                            CHECK(context.State().producer == block);
                        }
                }
}

// 实际固定格式提交/等待/Save覆盖全零初态及非零续写，并跨过LE16序号边界。
static void CompactWaitAndSave()
{
    for (uint32_t resumed = 0; resumed < 2U; ++resumed) {
        Queue q;
        q.Log();
        const uint32_t initialSq = resumed ? 37U : 0U;
        const uint64_t initialWr = resumed ? 65535U : 0U;
        q.state.producer = q.state.completed = initialSq;
        if (resumed) {
            q.state.reserved[0] = W::kPipelineStateTag;
            q.state.reserved[1] = initialWr;
            q.state.cqConsumer = q.state.reserved[2] = 7U;
        }
        alignas(32) std::array<uint8_t, kWorkspaceBytes> workspace{};
        AscendC::LocalTensor<uint8_t> ub{workspace.data(), uint32_t(workspace.size())};
        const auto records = ub[kTaskOffset].ReinterpretCast<uint32_t>();
        records.SetValue(0, 0);
        records.SetValue(1, 2);
        records.SetValue(2, 2);
        records.SetValue(3, 1);
        ubx::SenderConfig config{0U, 32U, {0U, 8192U, 16384U, 24576U, 24640U, 65536U}};
        ubx::CompactWqeBatch batch(config, records, {0U, 2U}, ub[kRdmaOffset]);
        ubx::NoSenderProfile trace;
        for (uint32_t round = 0; round < 2U; ++round) {
            q.Completion(2U);
            CHECK(SubmitAndWaitBatch(&q.view, batch, ub, trace) == 0U);
            CHECK(q.state.error == 0U && W::PendingBatchCount(q.state) == 0U);
            CHECK(q.state.completed == initialSq + (round + 1U) * 4U && q.state.producer == q.state.completed);
            CHECK(q.state.reserved[1] == initialWr + (round + 1U) * 2U && q.state.reserved[3] == 0U);
            CHECK(q.state.cqConsumer == (resumed ? 7U : 0U) + round + 1U);
            CHECK(q.cqDbr == W::BigEndianWord(uint32_t(q.state.cqConsumer)));
            for (uint32_t i = 0; i < 2U; ++i) {
                const ubx::SendTask packet{i * 2U, 2U - i};
                Task task{};
                Sge sges[8];
                CHECK(sender_reference::BuildTaskWrites(config, packet, &task, sges, 0U) == 1U);
                ScalarWire oracle;
                const uint32_t block = initialSq + round * 4U + i * 2U;
                W::EncodePipelineSgeWrite(oracle, 0U, q.view, block, initialWr + round * 2U + i, sges, task.numSge, 0U,
                                          task.remoteOffset, packet.token_count * 3744U + 32U, i == 1U);
                CHECK(std::memcmp(q.sq.data() + block * 64U, oracle.data.data() + W::kPipelineWqeOffset,
                                  W::WqeBlocks(task.numSge) * 64U) == 0);
            }
        }
    }
}

// pending和成功CQE仅读取两个头字；NIC错误才读取syndrome，不审计固定QP身份。
static void CqWordDecode()
{
    struct Snapshot {
        std::array<uint8_t, 64> data{};
        mutable uint32_t words = 0U;
        uint32_t GetWord(uint32_t offset) const
        {
            CHECK(offset >= W::kCqeOffset && offset < W::kCqeOffset + 64U && offset % 4U == 0U);
            uint32_t value;
            std::memcpy(&value, data.data() + offset - W::kCqeOffset, 4U);
            ++words;
            return value;
        }
    } b;
    Queue q;
    const uint64_t sequence = 0x12345U;
    auto decode = [&]() {
        b.words = 0;
        return W::DecodeCqe(b, q.view.queue, 0U, sequence);
    };
    b.data[7] = 0xF8U;
    CHECK(decode().status == W::kPending && b.words == 2U);
    b.data[7] = 0x24U;
    b.data[3] = 0x80U;
    CHECK(decode().status == W::kPending && b.words == 2U);
    b.data[3] = 0;
    b.data[0] = 7;
    b.data[30] = 0x45;
    b.data[31] = 0x23;
    CHECK(decode().status == 0U && b.words == 2U);
    b.data[7] = 0xF0U;
    b.data[28] = 37;
    auto result = decode();
    CHECK(result.status == TILEXR_RDMA_DEVICE_CQE_ERROR && result.syndrome == 37U && b.words == 3U);
}

int main()
{
    PrefetchedContextRoundtrip();
    SenderPrefetchExitPaths();
    for (uint32_t bs : {32U, 64U, 128U}) {
        for (uint32_t rank : {0U, 8U, 16U, 24U}) RankGroupPayload(bs, rank);
    }
    CompactPackets();
    CompactWaitAndSave();
    CqWordDecode();
    MixedTasks();
    InvalidListDoesNotPost();
    RepeatedCallsAndErrors();
    RetainedContextRoundtrip();
    ContextExplicitWaitFailure();
    SenderWaitAndSave();
    std::puts("RDMA task API: CPU checks passed (not a hardware validation)");
}
