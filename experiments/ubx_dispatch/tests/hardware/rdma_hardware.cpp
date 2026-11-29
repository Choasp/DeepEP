// Copyright (c) 2026, Lu Lu
#include "ubx/rdma_probe.h"
#include "acl/acl.h"
#include "runtime/rt.h"
#include "host/init/shmem_host_init.h"
#include "host/mem/shmem_host_heap.h"
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

// The pinned SDK exports its Host bootstrap barrier. The API probe must not
// depend on SDK device RDMA/barrier kernels to establish whether our sends work.
int32_t aclshmemi_control_barrier_all();

namespace {
void check(int status, const char* operation)
{
    if (status) throw std::runtime_error(std::string(operation) + " status=" + std::to_string(status));
}
void barrier()
{
    check(aclshmemi_control_barrier_all(), "Host bootstrap barrier");
}
uint8_t pattern(uint32_t rank, uint32_t offset)
{
    return uint8_t((rank * 13 + offset * 7) % 251);
}

struct Kernel {
    std::vector<uint8_t> image;
    void* binary = nullptr;
    uint64_t signature = 0;
    explicit Kernel(const char* path)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file || file.tellg() < 64) throw std::runtime_error("Cannot read probe ELF");
        image.resize(size_t(file.tellg()));
        file.seekg(0);
        file.read(reinterpret_cast<char*>(image.data()), image.size());
        if (!file || std::memcmp(image.data(), "\177ELF", 4)) throw std::runtime_error("Invalid probe ELF");
        rtDevBinary_t descriptor{};
        descriptor.magic = 0x41415246U;
        descriptor.data = image.data();
        descriptor.length = image.size();
        check(rtDevBinaryRegister(&descriptor, &binary), "register probe ELF");
        check(rtFunctionRegister(binary, &signature, "deepep_rdma_probe", "deepep_rdma_probe", 0),
              "register probe entry");
    }
    void launch(void* arguments, aclrtStream stream)
    {
        uint64_t address = reinterpret_cast<uint64_t>(arguments);
        rtArgsEx_t args{};
        args.args = &address;
        args.argsSize = sizeof(address);
        rtTaskCfgInfo_t task{};
        check(rtKernelLaunchWithFlagV2(&signature, 1, &args, nullptr, stream, 0, &task), "launch probe");
        check(aclrtSynchronizeStreamWithTimeout(stream, 60000), "probe completion");
    }
    void close()
    {
        check(rtDevBinaryUnRegister(binary), "unregister probe ELF");
    }
};

void run(uint32_t rank, uint32_t device, uint32_t gid_index, const char* endpoint, const char* elf)
{
    check(aclInit(nullptr), "aclInit");
    check(aclrtSetDevice(device), "aclrtSetDevice");
    aclrtStream stream = nullptr;
    check(aclrtCreateStream(&stream), "create stream");
    aclshmemx_init_attr_t attr{};
    aclshmemx_uniqueid_t uid{};
    uid.version = ACLSHMEM_UNIQUEID_VERSION;
    uid.my_pe = rank;
    uid.n_pes = 2;
    attr.my_pe = rank;
    attr.n_pes = 2;
    attr.local_mem_size = 64ULL * 1024 * 1024;
    if (std::strlen(endpoint) >= sizeof(attr.ip_port)) throw std::runtime_error("Endpoint too long");
    std::strcpy(attr.ip_port, endpoint);
    attr.comm_args = &uid;
    attr.option_attr.data_op_engine_type = ACLSHMEM_DATA_OP_ROCE;
    attr.option_attr.shm_init_timeout = 120;
    attr.option_attr.shm_create_timeout = 120;
    attr.option_attr.control_operation_timeout = 120;
    check(aclshmemx_set_qp_num(ACLSHMEM_DATA_OP_ROCE, 3), "set QP count");
    std::cerr << "shmem_init_begin rank=" << rank << std::endl;
    check(aclshmemx_init_attr(ACLSHMEMX_INIT_WITH_DEFAULT, &attr), "SHMEM init");
    std::cerr << "shmem_init_pass rank=" << rank << std::endl;
    auto* region = static_cast<uint8_t*>(aclshmem_align(64, ubx::kRdmaProbeRegionBytes));
    if (!region) throw std::runtime_error("Symmetric allocation failed");
    void *state = nullptr, *pending = nullptr, *result = nullptr, *arguments = nullptr;
    check(aclrtMalloc(&state, 64, ACL_MEM_MALLOC_HUGE_FIRST), "allocate state");
    check(aclrtMalloc(&pending, 64 * 8, ACL_MEM_MALLOC_HUGE_FIRST), "allocate pending");
    check(aclrtMalloc(&result, sizeof(ubx::RdmaProbeResult), ACL_MEM_MALLOC_HUGE_FIRST), "allocate result");
    check(aclrtMalloc(&arguments, sizeof(ubx::RdmaProbeArgs), ACL_MEM_MALLOC_HUGE_FIRST), "allocate args");
    Kernel kernel(elf);
    for (uint32_t count : {1U, 4U}) {
        std::vector<uint8_t> data(ubx::kRdmaProbeRegionBytes, 0);
        for (uint32_t i = 0; i < ubx::kRdmaProbeTargetOffset; ++i) data[i] = pattern(rank, i);
        check(aclrtMemcpy(region, data.size(), data.data(), data.size(), ACL_MEMCPY_HOST_TO_DEVICE),
              "initialize region");
        check(aclrtMemset(state, 64, 0, 64), "initialize queue state");
        barrier();
        ubx::RdmaProbeResult observed{};
        for (uint32_t first = 0; first < 32; first += 8) {
            ubx::RdmaProbeArgs args{reinterpret_cast<uint64_t>(region),
                                    reinterpret_cast<uint64_t>(state),
                                    reinterpret_cast<uint64_t>(pending),
                                    reinterpret_cast<uint64_t>(result),
                                    1U - rank,
                                    count == 1 ? 1U : 2U,
                                    count,
                                    first,
                                    8,
                                    gid_index};
            check(aclrtMemcpy(arguments, sizeof(args), &args, sizeof(args), ACL_MEMCPY_HOST_TO_DEVICE), "copy args");
            kernel.launch(arguments, stream);
            check(aclrtMemcpy(&observed, sizeof(observed), result, sizeof(observed), ACL_MEMCPY_DEVICE_TO_HOST),
                  "read probe result");
            std::cerr << "probe rank=" << rank << " sges=" << count << " first=" << first
                      << " status=" << observed.status << " syndrome=" << observed.state.syndrome << std::endl;
            if (observed.status) throw std::runtime_error("Device RDMA API failed");
        }
        barrier();
        check(aclrtMemcpy(data.data(), data.size(), region, data.size(), ACL_MEMCPY_DEVICE_TO_HOST),
              "read received region");
        for (uint32_t packet = 0; packet < 32; ++packet) {
            uint32_t output = ubx::kRdmaProbeTargetOffset + packet * ubx::kRdmaProbeTransferBytes;
            for (uint32_t j = 0; j < count; ++j) {
                const uint32_t offset =
                    packet * ubx::kRdmaProbeSourceStride + (count == 1 ? 0 : ubx::kRdmaProbeSgeOffsets[j]);
                const uint32_t bytes = count == 1 ? ubx::kRdmaProbeTransferBytes : ubx::kRdmaProbeSgeBytes[j];
                for (uint32_t i = 0; i < bytes; ++i)
                    if (data[output++] != pattern(1U - rank, offset + i))
                        throw std::runtime_error("Received payload differs");
            }
        }
        const auto& s = observed.state;
        const uint32_t blocks = 32 * deep_ep::rdma::wqe_blocks(count);
        if (s.sq_head != blocks || s.sq_completed != blocks || s.wr_head != 32 || s.wr_completed != 32 ||
            s.cq_head != 32 || s.cq_completed != 32)
            throw std::runtime_error("SQ/WR/CQ counters differ");
        std::cout << "{\"rank\":" << rank << ",\"sges\":" << count << ",\"writes\":32,\"sq_blocks\":" << blocks
                  << ",\"qpn\":" << observed.qpn << ",\"passed\":true}" << std::endl;
    }
    barrier();
    kernel.close();
    check(aclrtFree(arguments), "free args");
    check(aclrtFree(result), "free result");
    check(aclrtFree(pending), "free pending");
    check(aclrtFree(state), "free state");
    aclshmem_free(region);
    check(aclshmem_finalize(), "SHMEM finalize");
    check(aclrtDestroyStream(stream), "destroy stream");
    check(aclFinalize(), "aclFinalize");
}
}  // namespace

int main(int argc, char** argv)
{
    try {
        if (argc != 6)
            throw std::runtime_error("Usage: deepep_rdma_hardware RANK DEVICE GID_INDEX tcp://IP:PORT PROBE_ELF");
        const auto rank = uint32_t(std::stoul(argv[1])), device = uint32_t(std::stoul(argv[2]));
        const auto gid_index = uint32_t(std::stoul(argv[3]));
        if (rank > 1 || device > 15 || gid_index > 127) throw std::runtime_error("Invalid rank/device/GID");
        run(rank, device, gid_index, argv[4], argv[5]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
