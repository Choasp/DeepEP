/* 功能：仅核对直接启动Host的注册符号、参数封装和blockDim，不模拟CANN runtime。 */
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <map>
using rtStream_t = void*;
struct rtDevBinary_t {
    uint32_t magic;
    const void* data;
    uint64_t length;
};
struct rtArgsEx_t {
    void* args;
    uint32_t argsSize;
};
struct rtTaskCfgInfo_t {};
namespace HostTest {
struct Launch {
    std::string symbol;
    uint32_t cores;
    uint64_t arguments, generation;
    void* stream;
    uint64_t timing = 0U;
};
struct Record {
    std::string symbol;
    uint32_t cores = 0U;
    uint64_t arguments = 0U;
    std::map<void*, std::string> symbols;
    std::vector<Launch> launches;
    int failLaunch = 0;
};
inline Record& State()
{
    static Record state;
    return state;
}
}  // namespace HostTest
inline int rtDevBinaryRegister(const rtDevBinary_t*, void** binary)
{
    *binary = reinterpret_cast<void*>(0x1000U);
    return 0;
}
inline int rtDevBinaryUnRegister(void*)
{
    return 0;
}
inline int rtFunctionRegister(void*, void* signature, const char* symbol, const char*, uint32_t)
{
    HostTest::State().symbol = symbol;
    HostTest::State().symbols[signature] = symbol;
    return 0;
}
inline int rtKernelLaunchWithFlagV2(void* signature, uint32_t cores, const rtArgsEx_t* args, void*, rtStream_t stream,
                                    uint32_t, rtTaskCfgInfo_t*)
{
    if (args->argsSize != 8U && args->argsSize != 16U && args->argsSize != 24U) return -1;
    auto& state = HostTest::State();
    if (state.failLaunch) return state.failLaunch;
    uint64_t words[3] = {};
    std::memcpy(words, args->args, args->argsSize);
    state.cores = cores;
    state.arguments = words[0];
    state.launches.push_back({state.symbols.at(signature), cores, words[0], words[1], stream, words[2]});
    return 0;
}
