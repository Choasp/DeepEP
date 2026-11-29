/* 功能：真实Host封装连续提交、私有域初始化边界和失败后停止提交；不代替跨卡测试。 */
#include "ubx/round_barrier.h"
#include "ubx/dispatch_launch.h"
#include "ubx/dispatch_profile.h"
#include "runtime/rt.h"
#include "ep32_transport.h"
#include <array>
#include <cassert>
#include <unistd.h>
int main()
{
    char path[] = "/tmp/ubx-round-launch-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    std::array<char, 64> elf{};
    elf[0] = 127;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    assert(write(fd, elf.data(), elf.size()) == ssize_t(elf.size()));
    assert(close(fd) == 0);
    void* dispatch = nullptr;
    void* barrier = nullptr;
    auto* stream = reinterpret_cast<void*>(0x1230U);
    // 同一个ELF可在launch前选择首尾或完整打点入口，不需要重新编译。
    assert(ubxDispatchCoreTotalCreate(path, &dispatch) == 0);
    assert(ubxDispatchLaunch(dispatch, 0x2000U, stream) == 0);
    assert(HostTest::State().launches.back().symbol == "ubx_dispatch_core_total");
    assert(HostTest::State().launches.back().cores == 56U);
    assert(ubxDispatchDestroy(dispatch) == 0);
    assert(ubxDispatchProfileCreate(path, &dispatch) == 0);
    assert(ubxDispatchLaunch(dispatch, 0x2000U, stream) == 0);
    assert(HostTest::State().launches.back().symbol == "ubx_dispatch_profile");
    assert(ubxDispatchDestroy(dispatch) == 0);
    HostTest::State().launches.clear();
    assert(ubxDispatchCreate(path, &dispatch) == 0);
    assert(ubxRoundBarrierCreate(path, 0, 32, 0, stream, &barrier) == -1 && !barrier);
    assert(ubxRoundBarrierCreate(path, 0, 32, 1, stream, &barrier) == 0 && barrier);
    auto& runtime = BarrierHostTest::Runtime();
    assert(runtime.domain == 1 && runtime.memsets == 1);
    for (uint32_t i = 0U; i < ubx::kBarrierSignalBytes; ++i)
        assert(runtime.memory[ubx::kBarrierSignalOffset + i] == 0U);
    assert(runtime.memory[ubx::kBarrierSignalOffset - 1U] == 0xa5 &&
           runtime.memory[ubx::kBarrierSignalOffset + ubx::kBarrierSignalBytes] == 0xa5);
    // 实际调用方在这里执行一次全rank准备汇合；后续轮次不执行Host同步或清零。
    for (uint32_t round = 1U; round <= 9U; ++round) assert(ubxDispatchRoundLaunch(dispatch, barrier, 0x2000U) == 0);
    const auto& log = HostTest::State().launches;
    assert(log.size() == 18U && runtime.memsets == 1);
    for (uint32_t i = 0U; i < 9U; ++i) {
        const auto& d = log[i * 2U];
        const auto& b = log[i * 2U + 1U];
        assert(d.symbol == "ubx_dispatch" && d.cores == 56U && d.arguments == 0x2000U);
        assert(b.symbol == "ubx_dispatch_round_barrier" && b.cores == 1U && b.generation == i + 1U);
        assert(b.arguments == reinterpret_cast<uint64_t>(&runtime.args) && b.stream == stream && d.stream == stream);
    }
    // 下一代异常不能再次启动Dispatch；失败handle不允许继续推进轮次。
    runtime.next = 100;
    assert(ubxDispatchRoundLaunch(dispatch, barrier, 0x2000U) == -2);
    const size_t stopped = log.size();
    assert(stopped == 19U);
    assert(ubxDispatchRoundLaunch(dispatch, barrier, 0x2000U) == -1 && log.size() == stopped);
    assert(ubxRoundBarrierDestroy(barrier) == 0 && runtime.destroyed == 1);
    assert(ubxDispatchDestroy(dispatch) == 0);
    assert(ubxRoundBarrierProfileCreate(path, 0, 4, 3, stream, &barrier) == 0);
    const size_t before = log.size();
    assert(ubxDispatchRoundLaunch(dispatch, barrier, 0x2000U) == -1 && log.size() == before);
    assert(ubxRoundBarrierProfileLaunch(barrier, 0x4001U) == -1 && runtime.next == 1);
    assert(ubxRoundBarrierProfileLaunch(barrier, 0x4000U) == 0);
    assert(log.back().symbol == "ubx_dispatch_round_barrier_profile" && log.back().cores == 1U &&
           log.back().generation == 1U && log.back().timing == 0x4000U);
    assert(ubxRoundBarrierDestroy(barrier) == 0);
    const auto clears = runtime.memsets, destroys = runtime.destroyed;
    assert(ubxTwoServerBarrierProfileCreate(path, 0x8000U, stream, &barrier) == 0);
    for (uint32_t round = 1U; round <= 60U; ++round) {
        assert(ubxRoundBarrierProfileLaunch(barrier, 0x4000U + round * 32U) == 0);
        assert(log.back().symbol == "ubx_dispatch_two_server_barrier" && log.back().cores == 1U &&
               log.back().arguments == 0x8000U && log.back().generation == round &&
               log.back().timing == 0x4000U + round * 32U);
    }
    assert(ubxRoundBarrierDestroy(barrier) == 0 && runtime.memsets == clears && runtime.destroyed == destroys);
    assert(ubxTwoServerBarrierCreate(path, 0x8000U, stream, &barrier) == 0);
    assert(ubxRoundBarrierLaunch(barrier) == 0 && log.back().generation == 1U && log.back().timing == 0U);
    assert(ubxRoundBarrierDestroy(barrier) == 0);
    assert(unlink(path) == 0);
}
