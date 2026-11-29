#!/usr/bin/env python3
"""生成 EP32 的 2×2 与完整 rank 路由、接收参考及文件校验清单。"""

import argparse
import hashlib
import json
from pathlib import Path
import struct

RANKS, EXPERTS, TOP_K, INVALID = 32, 384, 8, 0xFFFFFFFF
BATCHES = (32, 64, 128)
DEFAULT_SEED = 20261109


class Random32:
    # 固定非零 xorshift32 和拒绝采样，使不同 Python 版本生成相同二进制。
    def __init__(self, seed):
        if not 0 < seed <= 0xFFFFFFFF:
            raise ValueError("seed must be a nonzero uint32")
        self.state = seed

    def below(self, count):
        limit = (0xFFFFFFFF // count) * count
        while True:
            value = self.state
            value ^= (value << 13) & 0xFFFFFFFF
            value ^= value >> 17
            value ^= (value << 5) & 0xFFFFFFFF
            self.state = value & 0xFFFFFFFF
            sample = self.state - 1
            if sample < limit:
                return sample % count

    def sample(self, values, count):
        pool = list(values)
        for slot in range(count):
            index = slot + self.below(len(pool) - slot)
            pool[slot], pool[index] = pool[index], pool[slot]
        return pool[:count]


def active_ranks(mode):
    if mode not in ("2x2", "full"):
        raise ValueError("requires 2x2/full mode")
    return [0, 1, 16, 17] if mode == "2x2" else list(range(RANKS))


def make_routes(mode, bs, seed=DEFAULT_SEED):
    active = active_ranks(mode)
    if bs not in BATCHES:
        raise ValueError("requires BS32/64/128")
    rng = Random32(seed)
    per_rank = EXPERTS // RANKS
    result = [INVALID] * (RANKS * bs * TOP_K)
    for source in active:
        local = [rank * per_rank + e for rank in active if rank // 16 == source // 16 for e in range(per_rank)]
        remote = [rank * per_rank + e for rank in active if rank // 16 != source // 16 for e in range(per_rank)]
        for token in range(bs):
            if mode == "2x2":
                # 每个源覆盖 0..8 个本机命中；目的 rank 只限四张真实卡，槽位随机。
                count = token % (TOP_K + 1)
                selected = rng.sample(local, count) + rng.sample(remote, TOP_K - count)
                selected = rng.sample(selected, TOP_K)
            else:
                selected = rng.sample(range(EXPERTS), TOP_K)
            start = (source * bs + token) * TOP_K
            result[start : start + TOP_K] = selected
    return result


def make_reference(mode, bs, routes):
    per_rank = EXPERTS // RANKS
    # 按专家收集 source/token/slot 原序，再按 rank/本地专家串接，不复用生产 planning。
    experts = [[] for _ in range(EXPERTS)]
    for source in active_ranks(mode):
        for token in range(bs):
            start = (source * bs + token) * TOP_K
            for slot, expert in enumerate(routes[start : start + TOP_K]):
                experts[expert].append((expert % per_rank, source, token, slot))
    rows = bytearray()
    references = []
    for rank in active_ranks(mode):
        counts = [len(experts[rank * per_rank + e]) for e in range(per_rank)]
        prefix = [0]
        for count in counts:
            prefix.append(prefix[-1] + count)
        offset = len(rows)
        for expert in range(rank * per_rank, (rank + 1) * per_rank):
            for row in experts[expert]:
                rows.extend(struct.pack("<4I", *row))
        references.append(
            dict(
                rank=rank,
                counts=counts,
                prefix=prefix,
                total_rows=prefix[-1],
                rows_byte_offset=offset,
                rows_bytes=len(rows) - offset,
                rows_sha256=hashlib.sha256(rows[offset:]).hexdigest(),
            )
        )
    return bytes(rows), references


def make_balanced_routes():
    # BS32下每源向每个目的rank恰好发8条；配对源归同一接收核后恰好16条。
    # 每token的8个目的rank互异、本地/跨server各4个；各目的的12专家各21或22条。
    return [
        ((token + 4 * slot + source) % RANKS) * (EXPERTS // RANKS) + (source * TOP_K + slot) % (EXPERTS // RANKS)
        for source in range(RANKS)
        for token in range(32)
        for slot in range(TOP_K)
    ]


def write_json(path, data):
    path.write_bytes((json.dumps(data, indent=2) + "\n").encode("utf-8"))


def generate(output, mode, seed=DEFAULT_SEED, balanced=False):
    if balanced and mode != "full":
        raise ValueError("balanced case requires full EP32")
    active = active_ranks(mode)
    Random32(seed)
    directory = output / (f"ep32-{mode}-balanced" if balanced else f"ep32-{mode}")
    directory.mkdir(parents=True, exist_ok=True)
    manifest = dict(
        schema=1,
        ep_size=RANKS,
        mode=mode,
        seed=seed,
        generator="xorshift32-nonzero/rejection/partial-fisher-yates-v1",
        experts=EXPERTS,
        experts_per_rank=EXPERTS // RANKS,
        ranks_per_server=16,
        logical_servers=RANKS // 16,
        active_ranks=active,
        active_servers=sorted({rank // 16 for rank in active}),
        rank_bindings=[dict(rank=rank, server=rank // 16, local_rank=rank % 16) for rank in active],
        top_k=TOP_K,
        route_dtype="uint32_le",
        inactive_route_value=INVALID,
        route_order=["source_rank", "token", "route_slot"],
        reference_row_dtype="uint32_le[4]",
        reference_row_fields=["local_expert", "source_rank", "source_token", "route_slot"],
        reference_row_order=["destination_rank", "local_expert", "source_rank", "source_token", "route_slot"],
        cases=[],
    )
    if balanced:
        manifest["generator"] = "cyclic-balanced-bs32-v1"
    for bs in (32,) if balanced else BATCHES:
        routes = make_balanced_routes() if balanced else make_routes(mode, bs, seed)
        raw = struct.pack(f"<{len(routes)}I", *routes)
        rows, ranks = make_reference(mode, bs, routes)
        case_dir = directory / f"bs{bs}"
        case_dir.mkdir(exist_ok=True)
        (case_dir / "expert_ids.bin").write_bytes(raw)
        (case_dir / "expected_rows.bin").write_bytes(rows)
        write_json(case_dir / "expected.json", dict(ep_size=RANKS, bs=bs, ranks=ranks))
        files = {}
        for name in ("expert_ids.bin", "expected_rows.bin", "expected.json"):
            data = (case_dir / name).read_bytes()
            files[name] = dict(file=f"bs{bs}/{name}", bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
        histogram = [0] * EXPERTS
        for expert in routes:
            if expert != INVALID:
                histogram[expert] += 1
        manifest["cases"].append(
            dict(
                bs=bs,
                shape=[RANKS, bs, TOP_K],
                total_rows=len(active) * bs * TOP_K,
                expert_route_counts=histogram,
                files=files,
            )
        )
    write_json(directory / "manifest.json", manifest)
    return directory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--mode", choices=("2x2", "full"))
    parser.add_argument("--seed", type=int, default=DEFAULT_SEED)
    parser.add_argument("--balanced", action="store_true", help="生成完整EP32的BS32均衡用例")
    args = parser.parse_args()
    if not 0 < args.seed <= 0xFFFFFFFF:
        parser.error("seed must be a nonzero uint32")
    if args.balanced and args.mode == "2x2":
        parser.error("--balanced requires --mode full")
    for mode in (args.mode,) if args.mode else (("full",) if args.balanced else ("2x2", "full")):
        print(generate(args.output, mode, args.seed, args.balanced))


if __name__ == "__main__":
    main()
