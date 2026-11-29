/* 功能：验证大 epoch 的 deadline 逆变换、两级组合和冻结模型绑定；不需要 NPU。 */
#include "hardware/clock_model.h"
#include <cassert>
#include <cstdio>
#include <unistd.h>
namespace {
long double Correct(const clock_test::Model& m, uint64_t value)
{
    const long double delta =
        value >= m.anchor ? static_cast<long double>(value - m.anchor) : -static_cast<long double>(m.anchor - value);
    return static_cast<long double>(value) + m.offset + m.rate * delta;
}
}  // namespace
int main()
{
    clock_test::Model m;
    m.rank = 1;
    m.state = 2;
    m.anchor = uint64_t{1} << 58;
    m.frequency = 1000000000;
    m.span = 20000000000;
    m.samples = 4096;
    m.windowUs = 20000000;
    m.generation = 80;
    m.createdMs = clock_test::NowMs();
    for (const double offset : {-12345.75, -0.25, 0.0, 0.25, 12345.75})
        for (const double rate : {-1e-5, 0.0, 1e-5}) {
            m.offset = offset;
            m.rate = rate;
            const uint64_t target = m.anchor + 123456789;
            const auto deadline = clock_test::Deadline(m, target);
            assert(Correct(m, deadline) >= target && Correct(m, deadline - 1) < target);
            auto bridge = m;
            bridge.offset = -offset;
            bridge.rate = -rate;
            const auto composed = clock_test::Deadline(m, bridge, target);
            const auto intermediate = clock_test::Deadline(bridge, target);
            assert(Correct(m, composed) >= intermediate && Correct(bridge, intermediate) >= target);
        }
    m.rate = 0;
    m.offset = 0.25;
    assert(clock_test::Deadline(m, m.anchor) == m.anchor);
    const std::string path = "/tmp/ubx-clock-model-" + std::to_string(getpid());
    clock_test::Save(path, m);
    const auto loaded = clock_test::Load(path, 1, m.frequency);
    assert(loaded.anchor == m.anchor && loaded.offset == m.offset);
    bool rejected = false;
    try {
        clock_test::Load(path, 0, m.frequency);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);
    m.createdMs -= 300001;
    clock_test::Save(path, m);
    rejected = false;
    try {
        clock_test::Load(path, 1, m.frequency);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);
    std::remove(path.c_str());
    m.rate = 0.001;
    rejected = false;
    try {
        clock_test::Deadline(m, 0);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);
}
