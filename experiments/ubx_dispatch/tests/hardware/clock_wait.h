/* 功能：测试 worker 注册独立 clock/sleep_at binary；同一 stream 等待，生命周期由 worker 持有。 */
#pragma once
#include "clock_model.h"
#include <acl/acl.h>
#include <runtime/kernel.h>
#include <iterator>
#include <vector>

namespace clock_test {
class Wait {
    void* registration_ = nullptr;
    void* probe_ = nullptr;
    uint8_t probeSignature_ = 0, sleepSignature_ = 0;
    std::vector<uint8_t> bytes_;
    static void Check(int rc, const char* text)
    {
        if (rc) throw std::runtime_error(std::string(text) + ": " + std::to_string(rc));
    }
    template <class Args>
    void Launch(void* signature, Args& args, aclrtStream stream)
    {
        rtArgsEx_t arguments{};
        arguments.args = &args;
        arguments.argsSize = sizeof(args);
        rtTaskCfgInfo_t config{};
        config.schemMode = 1;
        Check(rtKernelLaunchWithFlagV2(signature, 1, &arguments, nullptr, static_cast<rtStream_t>(stream), 0, &config),
              "clock kernel launch");
    }

public:
    explicit Wait(const std::string& path)
    {
        std::ifstream input(path, std::ios::binary);
        bytes_.assign(std::istreambuf_iterator<char>(input), {});
        if (bytes_.size() < 64 || bytes_.size() > 16 * 1024 * 1024) throw std::runtime_error("invalid sleep_at binary");
        rtDevBinary_t binary{};
        binary.magic = 0x41415246;
        binary.data = bytes_.data();
        binary.length = uint32_t(bytes_.size());
        Check(rtDevBinaryRegister(&binary, &registration_), "register clock binary");
        Check(rtFunctionRegister(registration_, &probeSignature_, "ubx_clock_probe", "ubx_clock_probe", 0),
              "register clock probe");
        Check(rtFunctionRegister(registration_, &sleepSignature_, "TileXRClockSleepAt", "TileXRClockSleepAt", 0),
              "register native sleep_at");
        Check(aclrtMalloc(&probe_, 32, ACL_MEM_MALLOC_HUGE_FIRST), "allocate clock probe");
    }
    uint64_t Read(aclrtStream stream)
    {
        struct Args {
            void* result;
        } args{probe_};
        Launch(&probeSignature_, args, stream);
        Check(aclrtSynchronizeStream(stream), "complete clock probe");
        uint64_t now = 0;
        Check(aclrtMemcpy(&now, sizeof(now), probe_, sizeof(now), ACL_MEMCPY_DEVICE_TO_HOST), "read clock probe");
        if (!now) throw std::runtime_error("empty clock probe");
        return now;
    }
    void Sleep(uint64_t localDeadline, aclrtStream stream)
    {
        struct Args {
            uint64_t deadline;
        } args{localDeadline};
        Launch(&sleepSignature_, args, stream);
    }
    // 只在所有提交完成后显式调用；异常退出时不提前释放仍可能在途的 buffer/binary。
    void Close()
    {
        Check(aclrtFree(probe_), "free clock probe");
        probe_ = nullptr;
        Check(rtDevBinaryUnRegister(registration_), "unregister clock binary");
        registration_ = nullptr;
    }
};
}  // namespace clock_test
