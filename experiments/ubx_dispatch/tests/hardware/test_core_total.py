"""首尾模式验收：复用replicate4正确性回执，拒绝细节混入，统计排除预热并兼容时钟归档。"""

import json
from pathlib import Path
import tempfile
import unittest

import test_dispatch_trace
from clock_results import analyze, prepare_host
from run_dispatch_node import verify_rank


class CoreTotalTests(unittest.TestCase):
    def fixture(self, path):
        # 与当前controller共用生产模式的4路路由回执；历史full trace样例保持原版本。
        case, expected, rows = test_dispatch_trace.ProductionTimingTest().fixture(path, measured=30)
        for row in rows:
            row.update(
                profile_mode="core-total",
                stage_details_enabled=False,
                kernel_profile_enabled=True,
                kernel_symbol="ubx_dispatch_core_total",
                clock_aligned=False,
                tick_hz=1000000000,
            )
            duration = 900000 if row["warmup"] else 50000 + row["round"] - 10
            row["cores"] = [
                dict(
                    core=c,
                    profile=dict(
                        start=1000000 * (row["round"] + 1) + c,
                        end=1000000 * (row["round"] + 1) + c + duration + c,
                        status=0,
                        active=1,
                    ),
                )
                for c in range(56)
            ]
        self.write_rows(path, rows)
        return case, expected, rows

    @staticmethod
    def write_rows(path, rows):
        (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))

    @staticmethod
    def verify(path, case, expected, no_stats=False):
        return verify_rank(
            path,
            0,
            32,
            "a" * 40,
            case,
            expected,
            list(range(32)),
            measured=30,
            no_stats=no_stats,
            profile_mode="core-total",
        )

    def test_only_endpoints_exported_and_warmups_excluded(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            case, expected, rows = self.fixture(path)
            result = self.verify(path, case, expected)
            self.assertEqual(result["summary"]["samples"], 30 * 56)
            self.assertAlmostEqual(result["summary"]["mean_us"], 50.042)
            self.assertEqual(result["summary"]["min_us"], 50.0)
            self.assertEqual(result["summary"]["max_us"], 50.084)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(len(trace["traceEvents"]), 56)
            self.assertEqual({e["name"] for e in trace["traceEvents"]}, {"core_total"})
            self.assertEqual({e["args"]["round"] for e in trace["traceEvents"]}, {39})
            self.assertFalse(trace["metadata"]["stage_details_enabled"])
            compact = json.loads((path / "core-total-records.json").read_text())
            self.assertEqual(compact[39]["cores"][0]["start"], rows[39]["cores"][0]["profile"]["start"])
            self.assertFalse((path / "events.bin").exists())
            self.assertFalse((path / "acl-summary.json").exists())

    def test_no_stats_retains_every_round_and_final_trace(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            case, expected, _ = self.fixture(path)
            result = self.verify(path, case, expected, no_stats=True)
            self.assertNotIn("summary", result)
            self.assertFalse((path / "core-total-summary.json").exists())
            self.assertEqual(len(json.loads((path / "core-total-records.json").read_text())), 40)
            self.assertTrue((path / "dispatch.last.trace.json").is_file())

    def test_rejects_missing_core_failed_status_and_internal_details(self):
        for error in ("missing_core", "failed_status", "backwards", "inactive", "details", "mode", "symbol", "events"):
            with self.subTest(error=error), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                case, expected, rows = self.fixture(path)
                profile = rows[12]["cores"][0]["profile"]
                if error == "missing_core":
                    rows[12]["cores"].pop()
                elif error == "failed_status":
                    profile["status"] = 1
                elif error == "backwards":
                    profile["end"] = profile["start"] - 1
                elif error == "inactive":
                    profile["active"] = 0
                elif error == "details":
                    profile["ticks"] = [0] * 14
                elif error == "mode":
                    rows[12]["profile_mode"] = "full"
                elif error == "symbol":
                    rows[12]["kernel_symbol"] = "ubx_dispatch_profile"
                else:
                    (path / "events.bin").write_bytes(b"")
                self.write_rows(path, rows)
                with self.assertRaises(AssertionError):
                    self.verify(path, case, expected)

    def test_clock_archive_and_cross_rank_analysis_keep_mode(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # 模拟32rank完整首尾记录与冻结模型，实际校准/硬件性能不在CPU测试中模拟。
            for rank in range(32):
                path = root / f"rank{rank}"
                path.mkdir()
                case, expected, rows = self.fixture(path)
                for row in rows:
                    row.update(
                        rank=rank,
                        node=rank,
                        clock_aligned=True,
                        clock_target=1000000000 + row["round"] * 1000000,
                        clock_local_deadline=1000000000 + row["round"] * 1000000,
                    )
                    for item in row["cores"]:
                        item["profile"].update(
                            start=row["clock_target"] + 600 + item["core"],
                            end=row["clock_target"] + 50600 + item["core"],
                        )
                model = dict(
                    state=2,
                    anchor=1,
                    offset=0,
                    rate=0,
                    frequency=1000000000,
                    window_us=20000000,
                    span=20000000000,
                    samples=4,
                )
                models = dict(
                    schema="ubx-clock-alignment-v1",
                    rank=rank,
                    period_cycles=1000000,
                    first_target=1000000000,
                    local=dict(model, rank=rank % 16),
                    bridge=dict(model, rank=rank // 16),
                )
                (path / "clock-models.json").write_text(json.dumps(models))
                self.write_rows(path, rows)
                full_expected = dict(ranks=[expected["ranks"][0]] * 32)
                verify_rank(
                    path,
                    rank,
                    32,
                    "a" * 40,
                    case,
                    full_expected,
                    list(range(32)),
                    measured=30,
                    no_stats=True,
                    profile_mode="core-total",
                    clock_aligned=True,
                )
            (root / "host-result.json").write_text(
                json.dumps(
                    dict(
                        passed=True,
                        clock_aligned=True,
                        measured=30,
                        kernel_profile_enabled=True,
                        statistics_enabled=False,
                        revision="a" * 40,
                        ranks=[dict(rank=r) for r in range(32)],
                    )
                )
            )
            members = prepare_host(root)
            self.assertIn("rank0/core-total-records.json", members)
            result = analyze(root, "a" * 40, 32, ["84", "184"])
            self.assertEqual(result["profile_mode"], "core-total")
            self.assertFalse(result["stage_details_enabled"])
            self.assertEqual(result["core_total_samples"], 53760)
            self.assertEqual(result["group_stats"]["all"]["mean_us"], 50.0)
            self.assertEqual(result["trace_hashes_verified"], 32)


if __name__ == "__main__":
    unittest.main()
