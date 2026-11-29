#ifndef UBX_TEST_SENDER_REFERENCE_H
#define UBX_TEST_SENDER_REFERENCE_H
#include "ubx/sender_plan.h"

namespace sender_reference {
using ubx::kExpertsPerRank;
using ubx::kFlagBytes;
using ubx::kHiddenBytes;
using ubx::kMaxBs;
using ubx::kPaddedScaleBytes;
using ubx::kRanks;
using ubx::kRanksPerServer;
using ubx::kRelaySlotBytes;
using ubx::kServers;
using ubx::kTopK;
using ubx::kWeightBytes;
using ubx::SenderConfig;
using ubx::SendTask;

// 仅用于CPU独立参考，生产路径使用vector_sender_plan.h的本核向量规划。
// 沿 TopK 比较并做 any：同 token 命中目标大组多个专家时仅保留一次。
template <typename RouteReader>
inline uint32_t GenerateTasks(uint32_t bs, uint32_t firstRank, uint32_t rankCount, const RouteReader& routes,
                              SendTask* tasks, uint32_t& count)
{
    bool selected[kMaxBs];
    count = 0U;
    if (bs > kMaxBs || firstRank >= kRanks || rankCount > kRanks - firstRank) {
        return TILEXR_RDMA_DEVICE_INVALID;
    }
    for (uint32_t token = 0U; token < bs; ++token) {
        bool hit = false;
        for (uint32_t k = 0U; k < kTopK; ++k) {
            const uint32_t expert = routes(token * kTopK + k);
            if (expert == UINT32_MAX) {
                continue;
            }
            if (expert >= kServers * kRanksPerServer * kExpertsPerRank) {
                return TILEXR_RDMA_DEVICE_INVALID;
            }
            const uint32_t rank = expert / kExpertsPerRank;
            hit = hit || (rank >= firstRank && rank < firstRank + rankCount);
        }
        selected[token] = hit;
    }
    // 只合并原始编号相邻且均被选中的两个 token，保持原始槽位寻址。
    for (uint32_t token = 0U; token < bs;) {
        if (!selected[token]) {
            ++token;
            continue;
        }
        const uint32_t packed = token + 1U < bs && selected[token + 1U] ? 2U : 1U;
        tasks[count++] = {token, packed};
        token += packed;
    }
    return TILEXR_RDMA_DEVICE_SUCCESS;
}

// 第一跳直接gather原始数组，不在源GM或UB打包；仅包尾Flag标记整份逻辑包可消费。
inline uint32_t BuildTaskSges(const SenderConfig& config, const SendTask& task, TileXRRDMADeviceSge* output,
                              uint64_t& remoteOffset)
{
    if (task.token_count < 1U || task.token_count > 2U || task.first_source_token >= config.bs ||
        task.token_count > config.bs - task.first_source_token) {
        return 0U;
    }
    const auto& layout = config.layout;
    const uint64_t first = task.first_source_token;
    output[0] = {layout.hidden + first * kHiddenBytes, task.token_count * kHiddenBytes, 0U};
    output[1] = {layout.scales + first * kPaddedScaleBytes, task.token_count * kPaddedScaleBytes, 0U};
    output[2] = {layout.weights + first * kWeightBytes, task.token_count * kWeightBytes, 0U};
    output[3] = {layout.epochFlags, kFlagBytes, 0U};
    remoteOffset = layout.remoteRelay +
                   (uint64_t(config.rank / kRanksPerServer) * config.bs + task.first_source_token) * kRelaySlotBytes;
    return 4U;
}

// 每个单/双token逻辑包对应一条WQE；整核列表一次doorbell，只有末WQE请求CQE。
template <class WriteTask>
inline uint32_t BuildTaskWrites(const SenderConfig& config, const SendTask& task, WriteTask* writes,
                                TileXRRDMADeviceSge* sges, uint32_t firstSge)
{
    uint64_t remote = 0U;
    const uint32_t count = BuildTaskSges(config, task, sges, remote);
    if (count == 0U) {
        return 0U;
    }
    writes[0] = {remote, firstSge, count};
    return 1U;
}
}  // namespace sender_reference
#endif
