#pragma once
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

// 测试控制面只在批次边界汇合；token走机内MTE或跨机RDMA，逐轮屏障走device。
class Control {
    int fd_ = -1;

public:
    Control(const std::string& host, const std::string& port)
    {
        addrinfo hints{}, *addresses = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (getaddrinfo(host.c_str(), port.c_str(), &hints, &addresses))
            throw std::runtime_error("cannot resolve coordinator");
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        do {
            fd_ = socket(addresses->ai_family, addresses->ai_socktype, addresses->ai_protocol);
            timeval timeout{120, 0};  // 32个worker准备独立输出与逐轮参考，允许最慢rank完成初始化。
            setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            if (connect(fd_, addresses->ai_addr, addresses->ai_addrlen) == 0) break;
            close(fd_);
            fd_ = -1;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        } while (std::chrono::steady_clock::now() < deadline);
        freeaddrinfo(addresses);
        if (fd_ < 0) throw std::runtime_error("coordinator connection timed out");
    }
    ~Control()
    {
        if (fd_ >= 0) close(fd_);
    }
    std::string request(const std::string& json)
    {
        const auto line = json + "\n";
        size_t pos = 0;
        while (pos < line.size()) {
            auto n = send(fd_, line.data() + pos, line.size() - pos, MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("control send failed");
            pos += size_t(n);
        }
        std::string response;
        char ch;
        while (response.size() < 4096) {
            auto n = recv(fd_, &ch, 1, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n != 1) throw std::runtime_error("coordinator disconnected or timed out");
            if (ch == '\n') break;
            response += ch;
        }
        return response;
    }
    void exchange(const std::string& json)
    {
        const auto response = request(json);
        if (response != "OK") throw std::runtime_error("coordinator: " + response);
    }
    uint64_t clockTarget(const std::string& run, uint32_t node, uint32_t sequence, uint64_t cycle, uint64_t frequency)
    {
        const auto response = request("{\"run_id\":\"" + run + "\",\"node\":" + std::to_string(node) +
                                      ",\"sequence\":" + std::to_string(sequence) +
                                      ",\"phase\":\"clock_target\",\"cycle\":" + std::to_string(cycle) +
                                      ",\"frequency\":" + std::to_string(frequency) + "}");
        size_t used = 0;
        const auto target = std::stoull(response, &used);
        if (used != response.size() || target == 0) throw std::runtime_error("invalid common clock target");
        return target;
    }
};
