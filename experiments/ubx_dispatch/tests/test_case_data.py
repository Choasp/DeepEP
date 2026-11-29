"""核验发布用例的参与集合、闭合通信拓扑及独立输出行参考。"""

import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import tempfile
import unittest

CASES = Path(__file__).resolve().parents[1] / "testcase"
SPEC = importlib.util.spec_from_file_location("generate_cases", CASES / "generate_cases.py")
GENERATOR = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(GENERATOR)


class CaseDataTest(unittest.TestCase):
    def test_canonical_cases(self):
        with tempfile.TemporaryDirectory() as temporary:
            for mode in ("2x2", "full"):
                with self.subTest(mode=mode):
                    original = CASES / f"ep32-{mode}"
                    regenerated = GENERATOR.generate(Path(temporary), mode)
                    self.assertEqual(regenerated.name, original.name)
                    files = sorted(p.relative_to(original) for p in original.rglob("*") if p.is_file())
                    self.assertEqual(len(files), 10)
                    for name in files:
                        self.assertEqual((original / name).read_bytes(), (regenerated / name).read_bytes(), str(name))
                    self.check_case(original, mode)

    def test_balanced_case(self):
        original = CASES / "ep32-full-balanced"
        with tempfile.TemporaryDirectory() as temporary:
            regenerated = GENERATOR.generate(Path(temporary), "full", balanced=True)
            files = sorted(p.relative_to(original) for p in original.rglob("*") if p.is_file())
            self.assertEqual(len(files), 4)
            for name in files:
                self.assertEqual((original / name).read_bytes(), (regenerated / name).read_bytes())
        self.check_case(original, "full", batches=(32,))
        routes = struct.unpack("<8192I", (original / "bs32/expert_ids.bin").read_bytes())
        # 独立计数实际路由，检查目的rank、接收核、来源和本地/跨server字节量均衡。
        counts = [[[0, 0] for _ in range(16)] for _ in range(32)]
        source_counts = [[0] * 32 for _ in range(32)]
        experts = [[0] * 12 for _ in range(32)]
        for source in range(32):
            for token in range(32):
                values = routes[(source * 32 + token) * 8 : (source * 32 + token + 1) * 8]
                self.assertEqual(sum(e // 12 // 16 == source // 16 for e in values), 4)
                for expert in values:
                    destination = expert // 12
                    counts[destination][source % 16][source // 16] += 1
                    source_counts[destination][source] += 1
                    experts[destination][expert % 12] += 1
        self.assertEqual(counts, [[[8, 8] for _ in range(16)] for _ in range(32)])
        self.assertEqual(source_counts, [[8] * 32 for _ in range(32)])
        for values in experts:
            self.assertEqual(sorted(values), [21] * 8 + [22] * 4)

    def check_case(self, directory, mode, batches=(32, 64, 128)):
        manifest = json.loads((directory / "manifest.json").read_bytes())
        active = [0, 1, 16, 17] if mode == "2x2" else list(range(32))
        self.assertEqual(manifest["active_ranks"], active)
        self.assertEqual(manifest["experts_per_rank"], 384 // 32)
        self.assertEqual([b["rank"] for b in manifest["rank_bindings"]], active)
        for binding in manifest["rank_bindings"]:
            self.assertEqual(binding["rank"], binding["server"] * 16 + binding["local_rank"])
        self.assertEqual([c["bs"] for c in manifest["cases"]], list(batches))
        for case in manifest["cases"]:
            bs, per_rank = case["bs"], 384 // 32
            for description in case["files"].values():
                raw = (directory / description["file"]).read_bytes()
                self.assertEqual(len(raw), description["bytes"])
                self.assertEqual(hashlib.sha256(raw).hexdigest(), description["sha256"])
            raw = (directory / f"bs{bs}/expert_ids.bin").read_bytes()
            self.assertEqual(len(raw), 32 * bs * 8 * 4)
            self.assertEqual(case["shape"], [32, bs, 8])
            routes = struct.unpack(f"<{len(raw) // 4}I", raw)
            histogram = [0] * 384
            expected = {rank: [] for rank in active}
            for source in range(32):
                local_counts = set()
                remote_tokens = {}
                for token in range(bs):
                    values = routes[(source * bs + token) * 8 : (source * bs + token + 1) * 8]
                    if source not in active:
                        self.assertEqual(values, (0xFFFFFFFF,) * 8)
                        continue
                    self.assertEqual(len(set(values)), 8)
                    local_counts.add(sum(e // per_rank // 16 == source // 16 for e in values))
                    for slot, expert in enumerate(values):
                        self.assertLess(expert, 384)
                        destination = expert // per_rank
                        self.assertIn(destination, active)
                        expected[destination].append((expert % per_rank, source, token, slot))
                        histogram[expert] += 1
                        if destination // 16 != source // 16:
                            # 第一跳必须有真实同卡位中转rank，第二跳目的也须真实参与。
                            self.assertIn(destination // 16 * 16 + source % 16, active)
                            remote_tokens.setdefault(destination // 16, set()).add(token)
                if source in active and mode == "2x2":
                    self.assertEqual(local_counts, set(range(9)))
                if source in active:
                    # 紧邻合包后仍至少12条任务，EP32的12个独占QP均能分到工作。
                    selected = next(iter(remote_tokens.values()))
                    tasks, token = 0, 0
                    while token < bs:
                        if token not in selected:
                            token += 1
                            continue
                        tasks += 1
                        token += 2 if token + 1 in selected else 1
                    self.assertGreaterEqual(tasks, 12)
            allowed = {rank * per_rank + e for rank in active for e in range(per_rank)}
            self.assertEqual({e for e, n in enumerate(histogram) if n}, allowed)
            self.assertEqual(histogram, case["expert_route_counts"])
            metadata = json.loads((directory / f"bs{bs}/expected.json").read_bytes())
            rows = (directory / f"bs{bs}/expected_rows.bin").read_bytes()
            self.assertEqual([r["rank"] for r in metadata["ranks"]], active)
            self.assertEqual(metadata["ep_size"], 32)
            self.assertEqual(metadata["bs"], bs)
            offset = 0
            for reference in metadata["ranks"]:
                rank = reference["rank"]
                golden = sorted(expected[rank])
                counts = [sum(row[0] == e for row in golden) for e in range(per_rank)]
                prefix = [sum(counts[:e]) for e in range(per_rank + 1)]
                self.assertEqual(reference["counts"], counts)
                self.assertEqual(reference["prefix"], prefix)
                self.assertEqual(reference["total_rows"], len(golden))
                self.assertEqual(reference["rows_byte_offset"], offset)
                self.assertEqual(reference["rows_bytes"], len(golden) * 16)
                end = offset + reference["rows_bytes"]
                actual = list(struct.iter_unpack("<4I", rows[offset:end]))
                self.assertEqual(actual, golden)
                self.assertEqual(hashlib.sha256(rows[offset:end]).hexdigest(), reference["rows_sha256"])
                offset = end
            self.assertEqual(offset, len(rows))
            self.assertEqual(len(rows) // 16, len(active) * bs * 8)
            self.assertEqual(case["total_rows"], len(active) * bs * 8)


if __name__ == "__main__":
    unittest.main()
