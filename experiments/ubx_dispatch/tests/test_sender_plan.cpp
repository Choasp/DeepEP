/*
 * 功能：验证全 rank 路由去重、原始相邻合包、分核和实际3776 B紧凑槽位重建。
 * 调用关系：使用独立标量参考验证合包及槽位；不能代替 NPU 的发布同步验证。
 * Purpose: Verify routing, original adjacency, QP ownership and reconstructed token slots.
 */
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

struct Reader {
    const uint32_t* data;
    uint32_t operator()(uint32_t index) const
    {
        return data[index];
    }
};
static void RoutesAndTopology()
{
    for (uint32_t rank = 0U; rank < ubx::kRanks; ++rank) {
        for (uint32_t bs : {32U, 64U, 128U}) {
            std::vector<uint32_t> routes(bs * 8U, UINT32_MAX);
            for (uint32_t group = 0U; group < ubx::kRemoteGroups; ++group) {
                const uint32_t server = ubx::RemoteServer(rank, group);
                CHECK(server != rank / 16U);
                for (uint32_t t = 0U; t < bs; ++t) {
                    if (t % 4U < 2U || t + 1U == bs) {
                        routes[t * 8U] = server * (16U * ubx::kExpertsPerRank);
                        routes[t * 8U + 1U] = server * (16U * ubx::kExpertsPerRank) + (16U * ubx::kExpertsPerRank - 1U);
                    }
                }
                ubx::SendTask tasks[128];
                uint32_t count = 0U;
                CHECK(sender_reference::GenerateTasks(bs, server * 16U, 16U, Reader{routes.data()}, tasks, count) ==
                      0U);
                std::vector<uint32_t> seen(bs, 0U);
                for (uint32_t i = 0U; i < count; ++i) {
                    for (uint32_t j = 0U; j < tasks[i].token_count; ++j) {
                        ++seen.at(tasks[i].first_source_token + j);
                    }
                }
                for (uint32_t t = 0U; t < bs; ++t) {
                    CHECK(seen[t] == uint32_t(t % 4U < 2U || t + 1U == bs));
                }
            }
        }
    }
    std::array<uint32_t, 256> empty;
    empty.fill(UINT32_MAX);
    ubx::SendTask tasks[32];
    uint32_t count = 9U;
    CHECK(sender_reference::GenerateTasks(32U, 16U, 16U, Reader{empty.data()}, tasks, count) == 0U && count == 0U);
    empty[255] = 384U;
    CHECK(sender_reference::GenerateTasks(32U, 16U, 16U, Reader{empty.data()}, tasks, count) ==
          TILEXR_RDMA_DEVICE_INVALID);
}

// 每条任务只能归一个 QP，连续命中时每个大组的 8 核均获得任务。
static void Ownership()
{
    for (uint32_t bs : {32U, 64U, 128U}) {
        std::vector<uint32_t> routes(bs * 8U, 16U * ubx::kExpertsPerRank);
        ubx::SendTask tasks[128];
        uint32_t count = 0U;
        CHECK(sender_reference::GenerateTasks(bs, 16U, 8U, Reader{routes.data()}, tasks, count) == 0U);
        std::vector<uint32_t> seen(count, 0U);
        for (uint32_t owner = 0; owner < ubx::kPayloadGroupSenders; ++owner) {
            const auto range = ubx::OwnedTasks(count, owner);
            CHECK(range.count > 0U);
            for (uint32_t i = range.first; i < range.first + range.count; ++i) ++seen.at(i);
        }
        for (auto n : seen) CHECK(n == 1U);
    }
}
static void GatherSlots()
{
    // 源 hidden/scales/weight 分开存储；按生产 SGE 地址模拟 gather，核对字段顺序、scales padding 和包尾 Flag。
    ubx::SenderConfig config{};
    config.rank = 17U;
    config.bs = 32U;
    config.layout = {0U, 32U * 3584U, 32U * (3584U + 128U), 32U * (3584U + 128U + 32U), 0U, 4096U};
    std::vector<uint8_t> source(config.layout.epochFlags + 32U, 0U);
    for (uint32_t t = 0U; t < config.bs; ++t) {
        std::memset(source.data() + config.layout.hidden + t * 3584U, int(t + 1U), 3584U);
        std::memset(source.data() + config.layout.scales + t * 128U, int(t + 65U), 112U);
        std::memset(source.data() + config.layout.weights + t * 32U, int(t + 129U), 32U);
    }
    std::memset(source.data() + config.layout.epochFlags, 0xff, 32U);
    for (uint32_t first : {0U, 7U, 30U})
        for (uint32_t packed : {1U, 2U}) {
            TileXRRDMADeviceSge sges[40];
            uint64_t remote = 0U;
            CHECK(sender_reference::BuildTaskSges(config, {first, packed}, sges, remote) == 4U);
            CHECK(remote == 4096U + (32U + first) * 3776U);
            std::vector<uint8_t> gathered;
            for (uint32_t i = 0U; i < 4U; ++i) {
                const auto& sge = sges[i];
                CHECK(sge.localOffset + sge.bytes <= source.size());
                gathered.insert(gathered.end(), source.begin() + sge.localOffset,
                                source.begin() + sge.localOffset + sge.bytes);
            }
            CHECK(gathered.size() == packed * 3744U + 32U);
            for (uint32_t i = 0U; i < packed; ++i) {
                const uint32_t token = first + i;
                for (uint32_t j = 0U; j < 3584U; ++j) CHECK(gathered[i * 3584U + j] == uint8_t(token + 1U));
                for (uint32_t j = 0U; j < 128U; ++j)
                    CHECK(gathered[packed * 3584U + i * 128U + j] == (j < 112U ? uint8_t(token + 65U) : 0U));
                for (uint32_t j = 0U; j < 32U; ++j)
                    CHECK(gathered[packed * 3712U + i * 32U + j] == uint8_t(token + 129U));
            }
            for (uint32_t j = 0U; j < 32U; ++j) CHECK(gathered[packed * 3744U + j] == 0xffU);
        }
    TileXRRDMADeviceSge invalid[40];
    uint64_t remote = 99U;
    for (const ubx::SendTask task : {ubx::SendTask{0U, 0U}, {0U, 3U}, {31U, 2U}, {32U, 1U}})
        CHECK(sender_reference::BuildTaskSges(config, task, invalid, remote) == 0U);
}
int main()
{
    RoutesAndTopology();
    Ownership();
    GatherSlots();
    std::puts("sender plan: CPU checks passed");
}
