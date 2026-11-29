"""验证共同目标控制面和两级模型下的跨 rank 时间统计。"""

import concurrent.futures
import unittest
from decimal import Decimal

from control_plane import Gate
from clock_results import corrected_entry, schedule_targets


class ClockTargetTests(unittest.TestCase):
    def test_one_future_tick_for_all_ranks(self):
        gate = Gate("clock", nodes=32)

        def arrive(node):
            return gate.arrive(
                dict(
                    run_id="clock",
                    sequence=0,
                    node=node,
                    phase="clock_target",
                    cycle=123456789 if node == 0 else 0,
                    frequency=1000000000,
                )
            )

        with concurrent.futures.ThreadPoolExecutor(max_workers=32) as pool:
            targets = list(pool.map(arrive, range(32)))
        self.assertEqual(set(targets), {"624000000"})

    def test_non_root_cannot_supply_reference(self):
        gate = Gate("clock", nodes=2)
        with self.assertRaisesRegex(ValueError, "reference clock"):
            gate.arrive(dict(run_id="clock", sequence=0, node=1, phase="clock_target", cycle=123, frequency=1000000000))

    def test_ordinary_gate_keeps_ok_response(self):
        gate = Gate("clock", nodes=1)
        self.assertEqual(gate.arrive(dict(run_id="clock", sequence=0, node=0, phase="initialized")), "OK")

    def test_composed_entry_keeps_large_epoch_and_fraction(self):
        epoch = 1 << 58
        models = dict(local=dict(anchor=epoch, offset=0.25, rate=0), bridge=dict(anchor=epoch, offset=-0.125, rate=0))
        self.assertEqual(corrected_entry(models, epoch), Decimal(epoch) + Decimal(".125"))


class ClockScheduleTests(unittest.TestCase):
    def setUp(self):
        # 首轮预热耗时超过2秒时，后续预热和正式批次使用新目标；正式轮间隔不变。
        self.targets = [1000000000 + r * 3000000000 for r in range(11)]
        self.targets += [self.targets[-1] + r * 1000000 for r in range(1, 30)]
        self.models = dict(
            schema="ubx-clock-alignment-v2", period_cycles=1000000, first_target=self.targets[0], targets=self.targets
        )

    def test_long_warmup_does_not_expire_formal_targets(self):
        self.assertEqual(schedule_targets(self.models), self.targets)

    def test_formal_cadence_cannot_be_relaxed(self):
        self.targets[11:] = [t + 1000000 for t in self.targets[11:]]
        with self.assertRaises(AssertionError):
            schedule_targets(self.models)

    def test_warmup_targets_cannot_go_backwards(self):
        self.targets[2] = self.targets[1]
        with self.assertRaises(AssertionError):
            schedule_targets(self.models)

    def test_previous_batch_schema_remains_readable(self):
        models = dict(schema="ubx-clock-alignment-v1", first_target=1000000000, period_cycles=1000000)
        self.assertEqual(schedule_targets(models)[-1], 1039000000)


if __name__ == "__main__":
    unittest.main()
