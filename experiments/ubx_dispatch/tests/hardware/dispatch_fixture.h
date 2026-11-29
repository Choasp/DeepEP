/* 功能：生成 EP32 实机用例的离散源数据、128 B 步长的 scales 和逐行输出参考。 */
#pragma once
#include "ubx/receiver_plan.h"
#include "ubx/route_sync.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace fixture {
inline void require(bool value, const std::string& message)
{
    if (!value) throw std::runtime_error(message);
}
struct Memory {
    ubx::SourceLayout layout{};
    uint64_t bytes = 0U;
};
inline std::vector<uint8_t> initial(const Memory& memory)
{
    return std::vector<uint8_t>(memory.bytes, 0xa5U);
}
inline uint8_t pattern(uint32_t rank, uint32_t round, uint32_t token, uint32_t byte)
{
    uint32_t value =
        0x9e3779b9U * (rank + 1U) ^ 0x85ebca6bU * (round + 1U) ^ 0xc2b2ae35U * (token + 1U) ^ (byte * 0x27d4eb2dU);
    value ^= value >> 15U;
    value *= 0x85ebca6bU;
    value ^= value >> 13U;
    return uint8_t(value);
}
// 所有轮次源数据预置于独立区间，成功完成前不覆盖MR；Flag模板只在初始化时清零。
inline void fill(std::vector<uint8_t>& image, const Memory& memory, uint32_t rank, uint32_t bs, uint32_t round)
{
    for (uint32_t token = 0U; token < bs; ++token) {
        for (uint32_t i = 0U; i < 3584U; ++i)
            image.at(memory.layout.hidden + token * 3584U + i) = pattern(rank, round, token, i);
        const uint64_t scales = memory.layout.scales + uint64_t(token) * ubx::kPaddedScaleBytes;
        for (uint32_t i = 0U; i < ubx::kScaleBytes; ++i) {
            image.at(scales + i) = pattern(rank, round, token, i + ubx::kHiddenBytes);
        }
        std::fill_n(image.data() + scales + ubx::kScaleBytes, ubx::kScalePaddingBytes, uint8_t(0));
        for (uint32_t slot = 0U; slot < 8U; ++slot) {
            const float weight = float(1U + rank + round * 3U + token * 8U + slot) / 1024.0F;
            std::memcpy(image.data() + memory.layout.weights + token * 32U + slot * 4U, &weight, 4U);
        }
    }
    std::memset(image.data() + memory.layout.epochFlags, 0, ubx::kActiveSenderCores * 32U);
}
}  // namespace fixture
namespace dispatch_fixture {
// 两server保持16卡逻辑编号；完整模式只扩大实际参与集合，不改变算子拓扑。
inline std::vector<uint32_t> ActiveRanks(uint32_t localRanks)
{
    fixture::require(localRanks == 2U || localRanks == 16U, "unsupported local rank count");
    std::vector<uint32_t> active;
    for (uint32_t server = 0U; server < 2U; ++server)
        for (uint32_t lane = 0U; lane < localRanks; ++lane) active.push_back(server * 16U + lane);
    return active;
}
inline std::vector<uint32_t> ReadRoutes(const std::string& path, uint32_t bs, uint32_t localRanks = 2U)
{
    const auto active = ActiveRanks(localRanks);
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const uint64_t bytes = uint64_t(ubx::kRanks) * bs * 8U * 4U;
    fixture::require(bool(input) && input.tellg() == std::streamoff(bytes), "route fixture size");
    input.seekg(0);
    std::vector<uint32_t> result(bytes / 4U);
    input.read(reinterpret_cast<char*>(result.data()), bytes);
    fixture::require(bool(input), "route fixture read");
    // 2×2保持逻辑EP，不将未参与rank别名到四张卡；每个有效目的及同卡位relay均存在。
    for (uint32_t source = 0U; source < ubx::kRanks; ++source)
        for (uint32_t token = 0U; token < bs; ++token)
            for (uint32_t slot = 0U; slot < 8U; ++slot) {
                const uint32_t expert = result[(source * bs + token) * 8U + slot];
                if (expert == UINT32_MAX) continue;
                fixture::require(std::find(active.begin(), active.end(), source) != active.end(),
                                 "inactive source route");
                const uint32_t destination = expert / ubx::kExpertsPerRank;
                fixture::require(expert < 384U && std::find(active.begin(), active.end(), destination) != active.end(),
                                 "inactive destination route");
                const uint32_t relay = destination / 16U * 16U + source % 16U;
                fixture::require(std::find(active.begin(), active.end(), relay) != active.end(),
                                 "inactive relay route");
            }
    return result;
}
struct Reference {
    std::array<uint32_t, ubx::kExpertsPerRank> counts{};
    std::array<uint32_t, ubx::kRanks> segmentRows{};

    std::vector<uint8_t> output;
};
inline Reference Expected(uint32_t rank, uint32_t bs, uint32_t round, const std::vector<uint32_t>& routes,
                          uint32_t localRanks = 2U)
{
    const auto active = ActiveRanks(localRanks);
    Reference result;
    // 独立枚举核/expert/server/token/slot；不复用设备的计数或尾位置计算。
    for (uint32_t core = 0U; core < 16U; ++core)
        for (uint32_t expert = 0U; expert < ubx::kExpertsPerRank; ++expert)
            for (uint32_t server = 0U; server < 2U; ++server) {
                const uint32_t source = server * 16U + core;
                if (std::find(active.begin(), active.end(), source) == active.end()) continue;
                for (uint32_t token = 0U; token < bs; ++token)
                    for (uint32_t slot = 0U; slot < 8U; ++slot) {
                        if (routes[(source * bs + token) * 8U + slot] != rank * ubx::kExpertsPerRank + expert) continue;
                        const size_t offset = result.output.size();
                        result.output.resize(offset + ubx::kReceiverRowBytes, 0U);
                        for (uint32_t byte = 0U; byte < 3696U; ++byte)
                            result.output[offset + byte] = fixture::pattern(source, round, token, byte);
                        // 权重仍为完整八项；padding值只作参考占位，校验不读取这些字节。
                        for (uint32_t k = 0U; k < 8U; ++k) {
                            const float weight = float(1U + source + round * 3U + token * 8U + k) / 1024.0F;
                            std::memcpy(result.output.data() + offset + 3712U + k * 4U, &weight, 4U);
                        }
                        const std::array<uint32_t, 4> identity{
                            {rank * ubx::kExpertsPerRank + expert, source, token, slot}};
                        std::memcpy(result.output.data() + offset + ubx::kReceiverIdentityOffset, identity.data(), 16U);
                        ++result.counts[expert];
                        ++result.segmentRows[source];
                    }
            }
    return result;
}
// 每核区间仍固定，区间内允许按到达批次重排；逐身份匹配有效字段并拒绝重复/遗漏。
inline std::array<uint32_t, 4> OutputIdentity(const uint8_t* row)
{
    std::array<uint32_t, 4> identity{};
    std::memcpy(identity.data(), row + ubx::kReceiverIdentityOffset, 16U);
    return identity;
}
// 仅比较hidden/scales、全部weights和身份；两段天然padding允许保留任意内容。
inline bool SameFields(const uint8_t* actual, const uint8_t* expected)
{
    return std::memcmp(actual, expected, 3696U) == 0 && std::memcmp(actual + 3712U, expected + 3712U, 32U) == 0 &&
           std::memcmp(actual + ubx::kReceiverIdentityOffset, expected + ubx::kReceiverIdentityOffset,
                       ubx::kReceiverIdentityBytes) == 0;
}
// 逐片核对机内路由正文和八个epoch字；末片只比较有效正文。
inline bool SameLocalRouteCopy(const uint32_t* copy, const uint32_t* expected, uint32_t bs, uint32_t epoch)
{
    const uint32_t count = ubx::LocalRouteFragmentCount(bs);
    for (uint32_t fragment = 0U; fragment < count; ++fragment) {
        const uint32_t words =
            (fragment + 1U == count ? ubx::LocalRouteTailBytes(bs) : ubx::kLocalRouteFragmentDataBytes) / 4U;
        const auto* fragmentData = copy + fragment * ubx::kLocalRouteFragmentBytes / 4U;
        const auto* source = expected + fragment * ubx::kLocalRouteFragmentDataBytes / 4U;
        if (!std::equal(source, source + words, fragmentData)) return false;
        const auto* flags = fragmentData + ubx::kLocalRouteFragmentDataBytes / 4U;
        if (!std::all_of(flags, flags + 8U, [epoch](uint32_t value) { return value == epoch; })) return false;
    }
    return true;
}
inline bool SameOutput(const uint8_t* actual, const Reference& expected)
{
    std::map<std::array<uint32_t, 4>, const uint8_t*> remaining;
    for (size_t offset = 0U; offset < expected.output.size(); offset += ubx::kReceiverRowBytes) {
        const auto* row = expected.output.data() + offset;
        if (!remaining.emplace(OutputIdentity(row), row).second) return false;
    }
    for (size_t offset = 0U; offset < expected.output.size(); offset += ubx::kReceiverRowBytes) {
        const auto key = OutputIdentity(actual + offset);
        if (key[1] % 16U != OutputIdentity(expected.output.data() + offset)[1] % 16U) return false;
        const auto found = remaining.find(key);
        if (found == remaining.end() || !SameFields(actual + offset, found->second)) return false;
        remaining.erase(found);
    }
    return remaining.empty();
}
// 描述符必须完全位于本核预留段；逐身份比对有效行，并检查所有未使用空间保持哨兵。
inline bool SameSegments(const uint8_t* actual, const std::array<ubx::OutputSegment, ubx::kRanks>& segments,
                         uint64_t base, uint32_t capacityRows, const Reference& expected)
{
    std::map<std::array<uint32_t, 4>, const uint8_t*> remaining;
    for (size_t offset = 0U; offset < expected.output.size(); offset += ubx::kReceiverRowBytes) {
        const auto* row = expected.output.data() + offset;
        if (!remaining.emplace(OutputIdentity(row), row).second) return false;
    }
    for (uint32_t core = 0U; core < ubx::kRanks; ++core) {
        const auto& segment = segments[core];
        const uint64_t begin = base + uint64_t(core) * capacityRows * ubx::kReceiverRowBytes;
        const uint64_t expectedBytes = uint64_t(expected.segmentRows[core]) * ubx::kReceiverRowBytes;
        if (expected.segmentRows[core] > capacityRows || segment.begin != begin ||
            segment.end != begin + expectedBytes || segment.reserved[0] || segment.reserved[1])
            return false;
        const auto* data = actual + uint64_t(core) * capacityRows * ubx::kReceiverRowBytes;
        for (uint32_t row = 0U; row < expected.segmentRows[core]; ++row) {
            const auto* record = data + uint64_t(row) * ubx::kReceiverRowBytes;
            const auto identity = OutputIdentity(record);
            const auto found = remaining.find(identity);
            if (identity[1] != core || found == remaining.end() || !SameFields(record, found->second)) return false;
            remaining.erase(found);
        }
        if (!std::all_of(data + expectedBytes, data + uint64_t(capacityRows) * ubx::kReceiverRowBytes,
                         [](uint8_t byte) { return byte == 0xa5U; }))
            return false;
    }
    return remaining.empty();
}
// 独立参考输出已包含身份和payload；以完整排序键核对密排布局、前缀及末尾哨兵。
inline bool SameDenseOutput(const uint8_t* actual,
                            const std::array<ubx::DispatchOutputSegment, ubx::kDispatchOutputSegments>& segments,
                            uint64_t base, uint32_t capacityRows, uint32_t rank, const Reference& expected)
{
    std::vector<const uint8_t*> ordered;
    for (size_t offset = 0U; offset < expected.output.size(); offset += ubx::kReceiverRowBytes)
        ordered.push_back(expected.output.data() + offset);
    std::sort(ordered.begin(), ordered.end(),
              [](const uint8_t* left, const uint8_t* right) { return OutputIdentity(left) < OutputIdentity(right); });
    const auto& descriptor = segments.front();
    if (ordered.size() > capacityRows || descriptor.begin != base ||
        descriptor.end != base + ordered.size() * ubx::kReceiverRowBytes ||
        !std::all_of(std::begin(descriptor.reserved), std::end(descriptor.reserved),
                     [](uint32_t value) { return value == 0U; }))
        return false;
    size_t row = 0U;
    for (uint32_t expert = 0U; expert < ubx::kExpertsPerRank; ++expert) {
        if (descriptor.expertPrefix[expert] != row) return false;
        const uint32_t expertId = rank * ubx::kExpertsPerRank + expert;
        while (row < ordered.size() && OutputIdentity(ordered[row])[0] == expertId) {
            if (!SameFields(actual + row * ubx::kReceiverRowBytes, ordered[row])) return false;
            ++row;
        }
    }
    return row == ordered.size() && descriptor.expertPrefix[ubx::kExpertsPerRank] == row &&
           std::all_of(actual + row * ubx::kReceiverRowBytes, actual + uint64_t(capacityRows) * ubx::kReceiverRowBytes,
                       [](uint8_t byte) { return byte == 0xa5U; });
}
inline fixture::Memory Memory(uint32_t bs, uint32_t rounds)
{
    fixture::Memory memory;
    uint64_t offset = 256U;
    const auto field = [&](uint64_t bytes) {
        const uint64_t start = offset;
        offset = (offset + bytes + 511U) & ~uint64_t(511U);
        return start;
    };
    memory.layout.hidden = field(uint64_t(rounds) * bs * 3584U);
    memory.layout.scales = field(uint64_t(rounds) * bs * ubx::kPaddedScaleBytes);
    memory.layout.weights = field(uint64_t(rounds) * bs * 32U);
    memory.layout.epochFlags = field(ubx::kActiveSenderCores * 32U);
    memory.layout.remoteRelay = field(ubx::kServers * bs * ubx::kRelaySlotBytes);
    memory.bytes = offset + 256U;
    return memory;
}
inline fixture::Memory RoundMemory(fixture::Memory memory, uint32_t bs, uint32_t round)
{
    memory.layout.hidden += uint64_t(round) * bs * 3584U;
    memory.layout.scales += uint64_t(round) * bs * ubx::kPaddedScaleBytes;
    memory.layout.weights += uint64_t(round) * bs * 32U;
    return memory;
}
}  // namespace dispatch_fixture
