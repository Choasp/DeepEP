// Copyright (c) 2026, Lu Lu
// Metadata-only diagnostic: synthetic Native-format queue storage, no QP or MR registration.
#include "ubx/rdma_view_probe.h"
#include "tilexr_rdma_device_types.h"
#include <acl/acl.h>
#include <runtime/rt.h>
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

int Run(uint32_t device, uint32_t mode, const char* path)
{
    Check(aclInit(nullptr), "aclInit");
    Check(aclrtSetDevice(device), "set device");
    aclrtStream stream = nullptr;
    Check(aclrtCreateStream(&stream), "create stream");
    void* storage = Allocate(16384);
    void* viewMemory = Allocate(sizeof(TileXRRDMADeviceView));
    void* routeMemory = Allocate(32 * 8 * sizeof(uint32_t));
    void* output = Allocate(sizeof(ubx::RdmaViewProbeResult));
    void* arguments = Allocate(sizeof(ubx::RdmaViewProbeArgs));
    const uint64_t base = Address(storage);
    TileXRRDMADeviceView source{};
    source.version = TILEXR_RDMA_DEVICE_VERSION;
    source.structBytes = sizeof(source);
    source.localAddress = base;
    source.localBytes = 4096;
    source.remoteAddress = base + 4096;
    source.remoteBytes = 4096;
    source.localKey = 0x123400;
    source.remoteKey = 0x567800;
    auto& queue = source.queue;
    queue.sq = base + 8192;
    queue.cq = base + 8704;
    queue.state = base + 10240;
    queue.pendingBatches = base + 10304;
    queue.sqDbr = base + 11264;
    queue.cqDbr = base + 11328;
    queue.doorbell = base + 11456;
    queue.doorbellBytes = 2048;
    queue.sqDepth = queue.cqDepth = 8;
    queue.sqEntryBytes = queue.cqEntryBytes = 64;
    queue.qpn = 37;
    queue.maxSendSge = 4;
    queue.maxSendWr = 7;
    queue.pendingCapacity = 8;
    queue.queueAbi = TILEXR_RDMA_QUEUE_ABI_UBNIC_V2;
    queue.dbMode = TILEXR_RDMA_DB_HARD;
    queue.sqDbValue = uint64_t(queue.qpn) | (1ULL << 20) | (21ULL << 27) | (4ULL << 50) | (1ULL << 53);
    std::array<uint32_t, 32 * 8> routes{};
    for (size_t i = 0; i < routes.size(); ++i) routes[i] = uint32_t((i * 13) % 384);
    Check(aclrtMemcpy(viewMemory, sizeof(source), &source, sizeof(source), ACL_MEMCPY_HOST_TO_DEVICE), "copy view");
    Check(aclrtMemcpy(routeMemory, sizeof(routes), routes.data(), sizeof(routes), ACL_MEMCPY_HOST_TO_DEVICE),
          "copy routes");
    ubx::RdmaViewProbeArgs args{Address(viewMemory), Address(routeMemory), Address(output), mode, 0};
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
    Check(rtKernelLaunchWithFlagV2(&signature, 1, &runtimeArgs, nullptr, stream, 0, &task), "launch metadata probe");
    const int kernelStatus = aclrtSynchronizeStreamWithTimeout(stream, 30000);
    ubx::RdmaViewProbeResult observed{};
    const int copyStatus =
        aclrtMemcpy(&observed, sizeof(observed), output, sizeof(observed), ACL_MEMCPY_DEVICE_TO_HOST);
    std::cout << "{\"metadata_only\":true,\"mode\":" << mode << ",\"kernel_status\":" << kernelStatus
              << ",\"copy_status\":" << copyStatus << ",\"completed\":" << observed.completed << ",\"matches\":[";
    bool matches = observed.completed == ubx::kRdmaViewSnapshots;
    for (uint32_t i = 0; i < ubx::kRdmaViewSnapshots; ++i) {
        const bool match = !copyStatus && Matches(observed.snapshots[i], i, source);
        matches = matches && match;
        if (i) std::cout << ',';
        std::cout << (match ? "true" : "false");
    }
    std::cout << "]}" << std::endl;
    // Failed-kernel evidence has already been emitted. Release this process's
    // resources through the normal runtime path; no physical-device reset.
    rtDevBinaryUnRegister(binary);
    aclrtFree(arguments);
    aclrtFree(output);
    aclrtFree(routeMemory);
    aclrtFree(viewMemory);
    aclrtFree(storage);
    aclrtDestroyStream(stream);
    aclFinalize();
    return kernelStatus || copyStatus || !matches ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 4) throw std::runtime_error("Usage: deepep_rdma_view_hardware DEVICE MODE ELF");
        const auto device = uint32_t(std::stoul(argv[1])), mode = uint32_t(std::stoul(argv[2]));
        if (device > 15 || mode > 2) throw std::runtime_error("Invalid metadata probe device/mode");
        return Run(device, mode, argv[3]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
