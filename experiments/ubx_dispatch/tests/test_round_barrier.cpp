/* 功能：真实屏障kernel的多轮CPU执行，加任意rank偏斜/32 B分字到达状态机检查。
 * 随机调度模型沿用TileXR UniTest 9904d4fc的验证思路；不模拟跨卡缓存和MTE事件。 */
#include "../kernel/round_barrier.cpp"
#include "ubx/two_server_barrier_engine.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <random>
#include <thread>
#include <vector>
namespace {
void Kernel(uint32_t world)
{
    std::vector<TileXR::CommArgs> args(world);
    std::vector<std::vector<uint8_t>> memory(
        world, std::vector<uint8_t>(ubx::kBarrierSignalOffset + ubx::kBarrierSignalBytes));
    std::vector<std::atomic<uint32_t>> entered(world);
    for (auto& e : entered) e.store(0U);
    std::atomic<uint32_t> completed{0U};
    std::vector<std::thread> threads;
    for (uint32_t r = 0U; r < world; ++r) {
        args[r].rank = r;
        args[r].rankSize = world;
        for (uint32_t p = 0U; p < world; ++p) args[r].peerMems[p] = memory[p].data();
        threads.emplace_back([&, r] {
            // 最后一个rank延迟入场，其他rank不能仅凭部分到达就放行第一轮。
            if (r == world - 1U && world > 1U) {
                for (uint32_t p = 0U; p + 1U < world; ++p)
                    while (!entered[p].load()) std::this_thread::yield();
                assert(completed.load() == 0U);
            }
            for (uint32_t g = 1U; g <= 9U; ++g) {
                entered[r].store(g);
                if (g % 2U) {
                    alignas(32) std::array<uint64_t, 4> timing{};
                    ubx_dispatch_round_barrier_profile(reinterpret_cast<GM_ADDR>(&args[r]), g,
                                                       reinterpret_cast<uint64_t>(timing.data()));
                    assert(timing[0] <= timing[1] && timing[2] == g && timing[3] == r);
                } else
                    ubx_dispatch_round_barrier(reinterpret_cast<GM_ADDR>(&args[r]), g);
                for (auto& e : entered) assert(e.load() >= g);
                ++completed;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    assert(completed.load() == world * 9U);
}
void Model(uint32_t world, unsigned seed)
{
    struct Rank {
        uint32_t generation = 1U, stage = 0U, sent = 0U;
    };
    std::vector<Rank> ranks(world);
    std::vector<uint32_t> entered(world, 0U);
    using Slots = std::array<std::array<uint32_t, 4U>, ubx::kBarrierMaxStages>;
    std::vector<Slots> slots(world);
    uint32_t stages = 0U;
    for (uint32_t d = 1U; d < world; d *= 2U) ++stages;
    std::mt19937 random(seed);
    uint32_t finished = 0U;
    for (uint32_t step = 0U; step < world * 9U * 3000U && finished < world; ++step) {
        const uint32_t rank = random() % world;
        if (rank == world - 1U && step < world * 10U) continue;
        auto& r = ranks[rank];
        if (r.generation > 9U) continue;
        entered[rank] = r.generation;
        if (r.stage == stages) {
            assert(*std::min_element(entered.begin(), entered.end()) >= r.generation);
            if (++r.generation > 9U) ++finished;
            r.stage = r.sent = 0U;
        } else if (r.sent < 4U) {
            const uint32_t distance = 1U << r.stage, target = (rank + distance) % world;
            assert((target + world - distance) % world == rank);
            auto& word = slots[target][r.stage][r.sent++];
            assert(word <= r.generation);
            word = r.generation;
        } else {
            const auto& words = slots[rank][r.stage];
            if (*std::min_element(words.begin(), words.end()) >= r.generation) {
                ++r.stage;
                r.sent = 0U;
            }
        }
    }
    assert(finished == world);
}
// 共享真实三段控制顺序；每次只发布一个字，跨轮允许快rank覆盖旧generation。
void TwoServer(uint32_t localRanks)
{
    const uint32_t world = localRanks * 2U;
    struct Shared {
        std::atomic<uint64_t> local[32][2][ubx::kBarrierMaxStages][4], remote[2][4], entered[32];
        std::atomic<uint32_t> completed{0U};
        Shared()
        {
            for (auto& rank : local)
                for (auto& stage : rank)
                    for (auto& hop : stage)
                        for (auto& word : hop) word.store(0U);
            for (auto& rank : remote)
                for (auto& word : rank) word.store(0U);
            for (auto& word : entered) word.store(0U);
        }
    } shared;
    struct IO {
        Shared& shared;
        uint32_t rank, localRanks;
        void Wait(std::atomic<uint64_t>* words, uint64_t generation)
        {
            for (;;) {
                bool ready = true;
                for (uint32_t i = 0U; i < 4U; ++i) ready = ready && words[i].load() >= generation;
                if (ready) return;
                std::this_thread::yield();
            }
        }
        void Local(uint32_t stage, uint64_t generation)
        {
            // 按真实16卡dissemination路径逐字发布；两个阶段和每跳使用独立槽。
            for (uint32_t hop = 0U, distance = 1U; distance < localRanks; ++hop, distance *= 2U) {
                const uint32_t target = rank / localRanks * localRanks + (rank % localRanks + distance) % localRanks;
                for (uint32_t i = 0U; i < 4U; ++i) {
                    shared.local[target][stage][hop][i].store(generation);
                    std::this_thread::yield();
                }
                Wait(shared.local[rank][stage][hop], generation);
            }
        }
        uint32_t Exchange(uint64_t generation)
        {
            assert(rank % localRanks == 0U);
            for (uint32_t lane = 0U; lane < localRanks; ++lane)
                assert(shared.entered[rank + lane].load() >= generation);
            for (uint32_t i = 0U; i < 4U; ++i) {
                shared.remote[1U - rank / localRanks][i].store(generation);
                std::this_thread::yield();
            }
            Wait(shared.remote[rank / localRanks], generation);
            return 0U;
        }
    };
    std::vector<std::thread> threads;
    for (uint32_t rank = 0U; rank < world; ++rank)
        threads.emplace_back([&, rank] {
            if (rank == world - 1U) {
                for (uint32_t p = 0U; p + 1U < world; ++p)
                    while (!shared.entered[p].load()) std::this_thread::yield();
                assert(shared.completed.load() == 0U);
            }
            IO io{shared, rank, localRanks};
            for (uint64_t g = 1U; g <= 60U; ++g) {
                shared.entered[rank].store(g);
                assert(ubx::RunTwoServerBarrier(io, rank, g, localRanks) == 0U);
                for (uint32_t p = 0U; p < world; ++p) assert(shared.entered[p].load() >= g);
                ++shared.completed;
            }
        });
    for (auto& thread : threads) thread.join();
    assert(shared.completed.load() == world * 60U);
    struct Failed {
        uint32_t calls = 0U;
        void Local(uint32_t stage, uint64_t)
        {
            assert(stage == 0U);
            ++calls;
        }
        uint32_t Exchange(uint64_t)
        {
            return 7U;
        }
    } failed;
    assert(ubx::RunTwoServerBarrier(failed, 0U, 1U) == 7U && failed.calls == 1U);
}
}  // namespace
int main()
{
    Kernel(1U);
    Kernel(8U);
    TwoServer(2U);
    TwoServer(16U);
    for (uint32_t world = 1U; world <= 128U; ++world)
        for (unsigned seed : {1U, 17U, 123U}) Model(world, seed);
}
