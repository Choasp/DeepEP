/* 功能：将实机worker的独立逐行参考与已发布的EP32 golden身份文件交叉核验。 */
#include "hardware/dispatch_fixture.h"
#include <cassert>
#include <iostream>

int main(int argc, char** argv)
{
    assert(argc >= 2 && argc <= 4);
    const uint32_t localRanks = argc >= 3 ? std::stoul(argv[2]) : 2U;
    const uint32_t selectedBs = argc == 4 ? std::stoul(argv[3]) : 0U;
    assert(argc != 4 || selectedBs == 32U || selectedBs == 64U || selectedBs == 128U);
    static_assert(ubx::kRanks == 32U && ubx::kExpertsPerRank == 12U, "EP32 fixture");
    for (uint32_t bs : {32U, 64U, 128U}) {
        // 可只交叉核验指定BS，均衡性能用例仅提供BS32。
        if (selectedBs != 0U && bs != selectedBs) continue;
        const std::string directory = std::string(argv[1]) + "/bs" + std::to_string(bs);
        const auto routes = dispatch_fixture::ReadRoutes(directory + "/expert_ids.bin", bs, localRanks);
        std::ifstream golden(directory + "/expected_rows.bin", std::ios::binary);
        assert(golden);
        for (uint32_t rank : dispatch_fixture::ActiveRanks(localRanks)) {
            const auto reference = dispatch_fixture::Expected(rank, bs, 0U, routes, localRanks);
            assert(dispatch_fixture::SameOutput(reference.output.data(), reference));
            if (bs == 32U && rank == 0U) {
                // 区间内换序合法；重复、payload损坏以及跨接收核区间换序仍必须被拒绝。
                auto reordered = reference.output;
                const uint32_t bytes = ubx::kReceiverRowBytes;
                assert(dispatch_fixture::OutputIdentity(reordered.data())[1] % 16U ==
                       dispatch_fixture::OutputIdentity(reordered.data() + bytes)[1] % 16U);
                std::swap_ranges(reordered.begin(), reordered.begin() + bytes, reordered.begin() + bytes);
                assert(dispatch_fixture::SameOutput(reordered.data(), reference));
                reordered[3696U] ^= 1U;
                reordered[3760U] ^= 1U;
                reordered[4095U] ^= 1U;
                assert(dispatch_fixture::SameOutput(reordered.data(), reference));
                reordered[3712U + 7U * 4U] ^= 1U;
                assert(!dispatch_fixture::SameOutput(reordered.data(), reference));
                reordered[3712U + 7U * 4U] ^= 1U;
                reordered[0] ^= 1U;
                assert(!dispatch_fixture::SameOutput(reordered.data(), reference));
                reordered = reference.output;
                std::copy_n(reordered.data(), bytes, reordered.data() + bytes);
                assert(!dispatch_fixture::SameOutput(reordered.data(), reference));
                reordered = reference.output;
                size_t other = bytes;
                while (other < reordered.size() &&
                       dispatch_fixture::OutputIdentity(reordered.data() + other)[1] % 16U == 0U)
                    other += bytes;
                assert(other < reordered.size());
                std::swap_ranges(reordered.begin(), reordered.begin() + bytes, reordered.begin() + other);
                assert(!dispatch_fixture::SameOutput(reordered.data(), reference));
            }
            // 将独立oracle装入带空洞的32段，检查描述符、空段、未使用区及身份归属。
            const uint32_t capacity =
                *std::max_element(reference.segmentRows.begin(), reference.segmentRows.end()) + 1U;
            std::vector<uint8_t> segmented(uint64_t(ubx::kRanks) * capacity * ubx::kReceiverRowBytes, 0xa5U);
            std::array<ubx::OutputSegment, ubx::kRanks> descriptors{};
            std::array<uint32_t, ubx::kRanks> written{};
            const uint64_t base = reinterpret_cast<uint64_t>(segmented.data());
            for (uint32_t c = 0U; c < ubx::kRanks; ++c) {
                descriptors[c].begin = base + uint64_t(c) * capacity * ubx::kReceiverRowBytes;
                descriptors[c].end = descriptors[c].begin + uint64_t(reference.segmentRows[c]) * ubx::kReceiverRowBytes;
            }
            for (size_t offset = 0U; offset < reference.output.size(); offset += ubx::kReceiverRowBytes) {
                const auto* row = reference.output.data() + offset;
                const uint32_t c = dispatch_fixture::OutputIdentity(row)[1];
                std::memcpy(segmented.data() + (uint64_t(c) * capacity + written[c]++) * ubx::kReceiverRowBytes, row,
                            ubx::kReceiverRowBytes);
            }
            assert(dispatch_fixture::SameSegments(segmented.data(), descriptors, base, capacity, reference));
            auto bad = descriptors;
            bad[15].end += ubx::kReceiverRowBytes;
            assert(!dispatch_fixture::SameSegments(segmented.data(), bad, base, capacity, reference));
            bad = descriptors;
            bad[1].begin = descriptors[0].begin;
            assert(!dispatch_fixture::SameSegments(segmented.data(), bad, base, capacity, reference));
            segmented[capacity * ubx::kReceiverRowBytes - 1U] ^= 1U;
            assert(!dispatch_fixture::SameSegments(segmented.data(), descriptors, base, capacity, reference));
            std::vector<std::array<uint32_t, 4>> actualIdentities, expectedIdentities;
            for (uint32_t expert = 0U; expert < 12U; ++expert) {
                assert(reference.counts[expert] > 0U);
                for (uint32_t row = 0U; row < reference.counts[expert]; ++row) {
                    std::array<uint32_t, 4> identity{};
                    golden.read(reinterpret_cast<char*>(identity.data()), 16U);
                    assert(golden && identity[0] == expert);
                    expectedIdentities.push_back(identity);
                }
            }
            for (size_t row = 0U; row < reference.output.size() / ubx::kReceiverRowBytes; ++row) {
                const auto* token = reference.output.data() + row * ubx::kReceiverRowBytes;
                auto identity = dispatch_fixture::OutputIdentity(token);
                identity[0] -= rank * 12U;
                actualIdentities.push_back(identity);
            }
            std::sort(actualIdentities.begin(), actualIdentities.end());
            std::sort(expectedIdentities.begin(), expectedIdentities.end());
            assert(actualIdentities == expectedIdentities);
            const auto last = dispatch_fixture::Expected(rank, bs, 59U, routes, localRanks);
            assert(last.counts == reference.counts);
            assert(last.output != reference.output);
        }
        assert(golden.peek() == std::char_traits<char>::eof());
        const auto memory = dispatch_fixture::Memory(bs, 60U);
        auto image = fixture::initial(memory);
        for (uint32_t r : {0U, 59U}) {
            const auto part = dispatch_fixture::RoundMemory(memory, bs, r);
            fixture::fill(image, part, 0U, bs, r);
            assert(image.at(part.layout.hidden) == fixture::pattern(0U, r, 0U, 0U));
            assert(image.at(part.layout.scales) == fixture::pattern(0U, r, 0U, 3584U));
        }
        assert(memory.layout.remoteRelay + ubx::kServers * bs * ubx::kRelaySlotBytes <= memory.bytes);
    }
    std::cout << "EP32 hardware fixture PASS\n";
}
