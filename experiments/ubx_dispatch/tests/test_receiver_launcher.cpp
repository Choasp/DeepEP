/* 功能：真实Host库的16/56核注册符号、ABI及直接launch封装检查。 */
#include "runtime/rt.h"
#include "ubx/dispatch_launch.h"
#include "ubx/dispatch_profile.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <unistd.h>
int main()
{
    char path[] = "/tmp/ubx-stage4-launch-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    std::array<char, 64> elf{};
    elf[0] = 127;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    assert(write(fd, elf.data(), elf.size()) == ssize_t(elf.size()));
    assert(close(fd) == 0);
    for (uint32_t mode = 0U; mode < 2U; ++mode) {
        void* handle = nullptr;
        assert((mode ? ubxDispatchCreate(path, &handle) : ubxReceiverCreate(path, &handle)) == 0 && handle);
        assert(HostTest::State().symbol == (mode ? "ubx_dispatch" : "ubx_dispatch_receiver"));
        const auto launch = mode ? ubxDispatchLaunch : ubxReceiverLaunch;
        assert(launch(handle, 0x1230U, reinterpret_cast<void*>(0x1000U)) == 0);
        assert(HostTest::State().cores == (mode ? 56U : ubx::kReceiverCores) && HostTest::State().arguments == 0x1230U);
        assert(launch(handle, 0x1231U, reinterpret_cast<void*>(0x1000U)) == -1);
        assert((mode ? ubxDispatchDestroy(handle) : ubxReceiverDestroy(handle)) == 0);
    }
    // 固定EP32布局由独立公式核验；输入大小仅为本rank路由，保留所有受支持BS。
    for (uint32_t bs : {32U, 64U, 128U}) {
        ubx::DispatchLayout layout{};
        assert(ubxDispatchGetLayout(bs, &layout) == 0);
        assert(layout.epSize == 32U && layout.servers == 2U && layout.ranksPerServer == 16U &&
               layout.expertsPerRank == 12U);
        assert(layout.remoteGroups == 1U && layout.sendersPerGroup == 16U);
        assert(layout.routeBytes == uint64_t(bs) * 32U);
        assert(layout.relayBytes == uint64_t(2U) * bs * 3776U);
        assert(layout.recvBytes == uint64_t(384U) * bs * 4096U);
        assert(layout.outputSegmentsBytes == sizeof(ubx::DispatchOutputSegment) &&
               layout.segmentCapacityRows == 32U * bs * 8U);
        assert(layout.receiverRecordBytes == 16U && layout.outputSegmentBytes == sizeof(ubx::DispatchOutputSegment));
        assert(layout.planBytes == ubx::kDispatchPlanBytes);
        assert(layout.maxOutputRows == uint64_t(32U) * bs * 8U);
        assert(layout.outputBytes == layout.maxOutputRows * ubx::kReceiverRowBytes);
        assert(layout.localRouteCopyBytes == ubx::LocalRouteCopyBytes(bs));
    }
    // 所有创建入口直接注册统一符号，不再选择拓扑或追加设备符号后缀。
    for (uint32_t mode = 0; mode < 4U; ++mode) {
        void* handle = nullptr;
        const auto create = mode == 0   ? ubxDispatchCreate
                            : mode == 1 ? ubxDispatchProfileCreate
                            : mode == 2 ? ubxDispatchFlagAuditCreate
                                        : ubxReceiverCreate;
        assert(create(path, &handle) == 0 && handle);
        const std::string symbol = mode == 0   ? "ubx_dispatch"
                                   : mode == 1 ? "ubx_dispatch_profile"
                                   : mode == 2 ? "ubx_dispatch_flag_audit"
                                               : "ubx_dispatch_receiver";
        assert(HostTest::State().symbol == symbol);
        assert(ubxDispatchLaunch(handle, 0x1230U, reinterpret_cast<void*>(0x1000U)) == 0);
        assert(HostTest::State().cores == (mode == 3U ? 16U : 56U));
        assert(ubxDispatchDestroy(handle) == 0);
    }
    ubx::DispatchLayout layout{};
    assert(ubxDispatchGetLayout(0U, &layout) == -1);
    assert(ubxDispatchGetLayout(256U, &layout) == -1);
    assert(ubxDispatchGetLayout(32U, nullptr) == -1);
    assert(unlink(path) == 0);
}
