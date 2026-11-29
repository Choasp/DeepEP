/* 功能：测试侧读写冻结的两级时钟模型，换算 rank0 目标和本地 deadline；不进入 Dispatch ABI。 */
#pragma once
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <stdexcept>
#include <string>
#include <chrono>

namespace clock_test {
constexpr const char* kTileXRRevision = "3c7195b5fc8bc1584fcb05f891bc32d07e359dff";
struct Model {
    uint64_t anchor = 0, frequency = 0, span = 0, windowUs = 0, createdMs = 0;
    uint32_t state = 0, samples = 0, generation = 0;
    int rank = -1;
    double offset = 0, rate = 0;
};
inline uint64_t NowMs()
{
    return uint64_t(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count());
}
inline void Validate(const Model& m)
{
    if (m.state != 2 || !m.frequency || m.frequency % 1000 || m.samples < 4 || !m.generation ||
        m.windowUs != 20000000 || static_cast<long double>(m.span) < m.frequency * 20.0L || !std::isfinite(m.offset) ||
        !std::isfinite(m.rate) || std::fabs(m.rate) >= 0.001 || m.rank < 0)
        throw std::runtime_error("clock drift model is not READY or has invalid coefficients");
}
inline void Save(const std::string& path, const Model& m)
{
    Validate(m);
    std::ofstream out(path);
    out << std::setprecision(17) << "ubx-clock-v1 " << kTileXRRevision << ' ' << m.rank << ' ' << m.state << ' '
        << m.anchor << ' ' << m.offset << ' ' << m.rate << ' ' << m.frequency << ' ' << m.span << ' ' << m.samples
        << ' ' << m.windowUs << ' ' << m.generation << ' ' << m.createdMs << '\n';
    if (!out) throw std::runtime_error("cannot save clock model");
}
inline Model Load(const std::string& path, int rank, uint64_t frequency)
{
    Model m;
    std::string schema, revision, trailing;
    std::ifstream in(path);
    in >> schema >> revision >> m.rank >> m.state >> m.anchor >> m.offset >> m.rate >> m.frequency >> m.span >>
        m.samples >> m.windowUs >> m.generation >> m.createdMs;
    if (!in || schema != "ubx-clock-v1" || revision != kTileXRRevision || (in >> trailing) || m.rank != rank ||
        m.frequency != frequency || m.createdMs > NowMs() || NowMs() - m.createdMs > 300000)
        throw std::runtime_error("clock model binding/age mismatch: " + path);
    Validate(m);
    return m;
}
// 与 TileXR ClockSleepDeadline 一致：保留大整数 epoch，只对小的校正量取 ceil。
inline uint64_t Deadline(const Model& m, uint64_t reference)
{
    Validate(m);
    const long double delta = reference >= m.anchor ? static_cast<long double>(reference - m.anchor)
                                                    : -static_cast<long double>(m.anchor - reference);
    const long double correction = std::ceil((-static_cast<long double>(m.offset) - m.rate * delta) / (1.0L + m.rate));
    if (!std::isfinite(correction) || std::fabs(correction) >= std::ldexp(1.0L, 64))
        throw std::runtime_error("clock deadline correction overflow");
    const uint64_t magnitude = static_cast<uint64_t>(std::fabs(correction));
    if ((correction < 0 && magnitude > reference) || (correction >= 0 && magnitude > UINT64_MAX - reference))
        throw std::runtime_error("clock deadline overflow");
    return correction < 0 ? reference - magnitude : reference + magnitude;
}
inline uint64_t Deadline(const Model& local, const Model& bridge, uint64_t reference)
{
    return Deadline(local, Deadline(bridge, reference));
}
inline void WriteJson(std::ostream& out, const Model& m)
{
    out << std::setprecision(17) << "{\"rank\":" << m.rank << ",\"state\":" << m.state << ",\"anchor\":" << m.anchor
        << ",\"offset\":" << m.offset << ",\"rate\":" << m.rate << ",\"frequency\":" << m.frequency
        << ",\"span\":" << m.span << ",\"samples\":" << m.samples << ",\"window_us\":" << m.windowUs
        << ",\"generation\":" << m.generation << ",\"created_ms\":" << m.createdMs << '}';
}
}  // namespace clock_test
