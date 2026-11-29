// Copyright (c) 2026, Lu Lu
// Metadata-only diagnostic: synthetic Native-format queue storage, no QP or MR registration.
#include "ubx/rdma_view_probe.h"
#include "tilexr_rdma_device_types.h"
#include <acl/acl.h>
#include <runtime/rt.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Check(int status, const char* operation)
{
    if (status) throw std::runtime_error(std::string(operation) + ": " + std::to_string(status));
}
void* Allocate(size_t bytes)
{
    void* address = nullptr;
    Check(aclrtMalloc(&address, bytes, ACL_MEM_MALLOC_HUGE_FIRST), "allocate probe storage");
    Check(aclrtMemset(address, bytes, 0, bytes), "clear probe storage");
    return address;
}
uint64_t Address(const void* pointer)
{
    return reinterpret_cast<uint64_t>(pointer);
}
bool Matches(const ubx::RdmaViewSnapshot& observed, uint32_t stage, const TileXRRDMADeviceView& source)
{
    return observed.stamp == ubx::kRdmaViewStamp + stage && observed.stage == stage &&
           observed.local_address == source.localAddress && observed.local_bytes == source.localBytes &&
           observed.remote_address == source.remoteAddress && observed.remote_bytes == source.remoteBytes &&
           observed.local_key == source.localKey && observed.remote_key == source.remoteKey &&
           observed.qpn == source.queue.qpn && observed.state_address == source.queue.state;
}
bool MatchesWire(const ubx::RdmaViewProbeResult& observed, const TileXRRDMADeviceView& source, uint64_t flagOffset)
{
    // The first remote hit in the deterministic routes is token 1; token 2
    // also hits ranks 16..23, so the first packet contains those two tokens.
    const auto word = [&](uint32_t index) {
        const uint32_t value = observed.wire[index];
        return (value >> 24) | ((value >> 8) & 0xff00U) | ((value << 8) & 0xff0000U) | (value << 24);
    };
    const auto address = [&](uint32_t index) { return (uint64_t(word(index)) << 32) | word(index + 1); };
    const std::array<uint64_t, 4> offsets{{3584, 114816, 118816, flagOffset}};
    const std::array<uint32_t, 4> lengths{{7168, 256, 64, 32}};
    if (word(5) != 7520 || address(8) != source.remoteAddress + 131072 + 3776 || word(10) != source.remoteKey ||
        word(11) != (source.localKey & 0xffffff00U))
        return false;
    for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t index = 12 + i * 4;
        if (address(index) != source.localAddress + offsets[i] || word(index + 2) != lengths[i] ||
            word(index + 3) != (source.localKey | (i == 3 ? 0x80000000U : 0U)))
            return false;
    }
    return true;
}

int Run(uint32_t device, uint32_t mode, const char* path, uint32_t cores)
{
    Check(aclInit(nullptr), "aclInit");
    Check(aclrtSetDevice(device), "set device");
    aclrtStream stream = nullptr;
    Check(aclrtCreateStream(&stream), "create stream");
    void* storage = Allocate(1024 * 1024);
    void* viewMemory = Allocate(cores * sizeof(TileXRRDMADeviceView));
    void* queueMemory = Allocate(cores * 4096);
    void* routeMemory = Allocate(32 * 8 * sizeof(uint32_t));
    void* output = Allocate(cores * sizeof(ubx::RdmaViewProbeResult));
    void* arguments = Allocate(sizeof(ubx::RdmaViewProbeArgs));
    const uint64_t base = Address(storage);
    TileXRRDMADeviceView source{};
    source.version = TILEXR_RDMA_DEVICE_VERSION;
    source.structBytes = sizeof(source);
    source.localAddress = base + 16384;
    source.localBytes = 262144;
    source.remoteAddress = base + 524288;
    source.remoteBytes = 262144;
    source.localKey = 0x123400;
    source.remoteKey = 0x567800;
    auto& queue = source.queue;
    queue.doorbellBytes = 2048;
    queue.sqDepth = queue.cqDepth = 8;
    queue.sqEntryBytes = queue.cqEntryBytes = 64;
    queue.maxSendSge = 4;
    queue.maxSendWr = 7;
    queue.pendingCapacity = 8;
    queue.queueAbi = TILEXR_RDMA_QUEUE_ABI_UBNIC_V2;
    queue.dbMode = TILEXR_RDMA_DB_HARD;
    std::vector<TileXRRDMADeviceView> sources(cores, source);
    for (uint32_t core = 0; core < cores; ++core) {
        auto& q = sources[core].queue;
        const uint64_t address = Address(queueMemory) + uint64_t(core) * 4096;
        q.sq = address;
        q.cq = address + 512;
        q.state = address + 1024;
        q.pendingBatches = address + 1088;
        q.sqDbr = address + 1152;
        q.cqDbr = address + 1216;
        q.doorbell = address + 2048;
        q.qpn = 37 + core;
        q.sqDbValue = uint64_t(q.qpn) | (1ULL << 20) | (21ULL << 27) | (4ULL << 50) | (1ULL << 53);
    }
    std::array<uint32_t, 32 * 8> routes{};
    for (size_t i = 0; i < routes.size(); ++i) routes[i] = uint32_t((i * 13) % 384);
    const size_t viewBytes = sources.size() * sizeof(source);
    Check(aclrtMemcpy(viewMemory, viewBytes, sources.data(), viewBytes, ACL_MEMCPY_HOST_TO_DEVICE), "copy views");
    Check(aclrtMemcpy(routeMemory, sizeof(routes), routes.data(), sizeof(routes), ACL_MEMCPY_HOST_TO_DEVICE),
          "copy routes");
    ubx::RdmaViewProbeArgs args{Address(viewMemory), Address(routeMemory), Address(output), mode, cores};
    Check(aclrtMemcpy(arguments, sizeof(args), &args, sizeof(args), ACL_MEMCPY_HOST_TO_DEVICE), "copy arguments");

    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || file.tellg() < 64) throw std::runtime_error("Cannot read metadata probe ELF");
    std::vector<uint8_t> image(size_t(file.tellg()));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(image.data()), image.size());
    if (!file || std::memcmp(image.data(), "\177ELF", 4)) throw std::runtime_error("Invalid metadata probe ELF");
    rtDevBinary_t descriptor{};
    descriptor.magic = 0x41415246U;
    descriptor.data = image.data();
    descriptor.length = image.size();
    void* binary = nullptr;
    uint64_t signature = 0;
    Check(rtDevBinaryRegister(&descriptor, &binary), "register metadata ELF");
    Check(rtFunctionRegister(binary, &signature, "deepep_rdma_view_probe", "deepep_rdma_view_probe", 0),
          "register metadata entry");
    uint64_t argumentAddress = Address(arguments);
    rtArgsEx_t runtimeArgs{};
    runtimeArgs.args = &argumentAddress;
    runtimeArgs.argsSize = sizeof(argumentAddress);
    rtTaskCfgInfo_t task{};
    Check(rtKernelLaunchWithFlagV2(&signature, cores, &runtimeArgs, nullptr, stream, 0, &task),
          "launch metadata probe");
    const int kernelStatus = aclrtSynchronizeStreamWithTimeout(stream, 30000);
    std::vector<ubx::RdmaViewProbeResult> observed(cores);
    const size_t outputBytes = observed.size() * sizeof(observed[0]);
    const int copyStatus = aclrtMemcpy(observed.data(), outputBytes, output, outputBytes, ACL_MEMCPY_DEVICE_TO_HOST);
    std::vector<std::array<uint32_t, 8>> epochs(cores);
    int epochCopyStatus = 0;
    if (mode == 4) {
        const size_t bytes = epochs.size() * sizeof(epochs[0]);
        epochCopyStatus = aclrtMemcpy(epochs.data(), bytes, reinterpret_cast<void*>(source.localAddress + 119808),
                                      bytes, ACL_MEMCPY_DEVICE_TO_HOST);
    }
    std::array<bool, ubx::kRdmaViewSnapshots> stages;
    stages.fill(true);
    uint32_t completed = ubx::kRdmaViewSnapshots, badCores = 0;
    int firstBad = -1;
    bool wireMatches = true;
    bool epochMatches = true;
    for (uint32_t core = 0; core < cores; ++core) {
        const auto& record = observed[core];
        completed = std::min(completed, record.completed);
        bool coreMatches = !copyStatus && record.completed == ubx::kRdmaViewSnapshots;
        for (uint32_t i = 0; i < ubx::kRdmaViewSnapshots; ++i) {
            const bool match = !copyStatus && Matches(record.snapshots[i], i, sources[core]);
            stages[i] = stages[i] && match;
            coreMatches = coreMatches && match;
        }
        const bool wire = mode < 3 || MatchesWire(record, sources[core], 119808 + (mode == 4 ? core * 32 : 0));
        wireMatches = wireMatches && wire;
        const bool epoch = mode != 4 || (!epochCopyStatus && std::all_of(epochs[core].begin(), epochs[core].end(),
                                                                         [](uint32_t value) { return value == 1; }));
        epochMatches = epochMatches && epoch;
        if (!coreMatches || !wire || !epoch) {
            ++badCores;
            if (firstBad < 0) firstBad = int(core);
        }
    }
    std::cout << "{\"metadata_only\":true,\"mode\":" << mode << ",\"cores\":" << cores
              << ",\"kernel_status\":" << kernelStatus << ",\"copy_status\":" << copyStatus
              << ",\"completed\":" << completed << ",\"bad_cores\":" << badCores << ",\"first_bad_core\":" << firstBad
              << ",\"matches\":[";
    for (uint32_t i = 0; i < ubx::kRdmaViewSnapshots; ++i) {
        if (i) std::cout << ',';
        std::cout << (stages[i] ? "true" : "false");
    }
    std::cout << ']';
    if (mode >= 3) std::cout << ",\"wire_matches\":" << (wireMatches ? "true" : "false");
    if (mode == 4) std::cout << ",\"epoch_matches\":" << (epochMatches ? "true" : "false");
    std::cout << '}' << std::endl;
    // Failed-kernel evidence has already been emitted. Release this process's
    // resources through the normal runtime path; no physical-device reset.
    rtDevBinaryUnRegister(binary);
    aclrtFree(arguments);
    aclrtFree(output);
    aclrtFree(routeMemory);
    aclrtFree(viewMemory);
    aclrtFree(queueMemory);
    aclrtFree(storage);
    aclrtDestroyStream(stream);
    aclFinalize();
    return kernelStatus || copyStatus || epochCopyStatus || badCores || !wireMatches || !epochMatches ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 4 && argc != 5)
            throw std::runtime_error("Usage: deepep_rdma_view_hardware DEVICE MODE ELF [CORES]");
        const auto device = uint32_t(std::stoul(argv[1])), mode = uint32_t(std::stoul(argv[2]));
        const auto cores = argc == 5 ? uint32_t(std::stoul(argv[4])) : 1U;
        if (device > 15 || mode > 4 || !cores || cores > 56)
            throw std::runtime_error("Invalid metadata probe device/mode/cores");
        return Run(device, mode, argv[3], cores);
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
