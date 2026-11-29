"""核验冻结模型与共同目标，只汇总正式轮 core_total，并比较模型下的实际入核偏差。"""

from decimal import Decimal, localcontext
import hashlib
import json
import statistics


def stats(values):
    assert values
    return dict(samples=len(values), mean_us=statistics.mean(values), min_us=min(values), max_us=max(values))


def correct(model, cycle):
    return cycle + Decimal(str(model["offset"])) + Decimal(str(model["rate"])) * (cycle - model["anchor"])


def corrected_entry(models, raw):
    with localcontext() as context:
        context.prec = 40
        return correct(models["bridge"], correct(models["local"], Decimal(raw)))


def schedule_targets(models):
    """兼容旧批次记录；新记录允许预热后重新协商，正式30轮仍严格按1ms排列。"""
    period = models["period_cycles"]
    assert period == 1000000
    if models["schema"] == "ubx-clock-alignment-v1":
        targets = [models["first_target"] + r * period for r in range(40)]
    else:
        assert models["schema"] == "ubx-clock-alignment-v2"
        targets = models["targets"]
    assert len(targets) == 40 and targets[0] == models["first_target"]
    assert all(type(t) is int and 0 < t < 2**64 and t % period == 0 for t in targets)
    assert all(a < b for a, b in zip(targets, targets[1:]))
    assert targets[10:] == [targets[10] + r * period for r in range(30)]
    return targets


def prepare_host(output):
    """由本机控制器在所有数据/trace核验后执行，归档只需保留小记录及最后一轮trace。"""
    result = json.loads((output / "host-result.json").read_text())
    assert result["passed"] and result["clock_aligned"] and result["measured"] == 30
    assert result["kernel_profile_enabled"] and not result["statistics_enabled"]
    members = ["host-result.json"]
    for rank in result["ranks"]:
        directory = output / f"rank{rank['rank']}"
        rows = [json.loads(line) for line in (directory / "rounds.jsonl").read_text().splitlines()]
        assert len(rows) == 40
        compact = []
        for row in rows:
            assert row["verified"] and row["clock_aligned"] and row["revision"] == result["revision"]
            compact.append(
                {
                    key: row[key]
                    for key in (
                        "rank",
                        "bs",
                        "round",
                        "warmup",
                        "tick_hz",
                        "revision",
                        "route_sha256",
                        "clock_target",
                        "clock_local_deadline",
                    )
                }
                | dict(
                    cores=[
                        dict(core=c["core"], start=c["profile"]["start"], end=c["profile"]["end"]) for c in row["cores"]
                    ]
                )
            )
            # 记录采集模式，禁止把只有首尾的trace解释成完整阶段采集。
            compact[-1].update(
                profile_mode=row.get("profile_mode", "full"),
                stage_details_enabled=row.get("stage_details_enabled", True),
            )
        (directory / "core-total-records.json").write_text(json.dumps(compact, separators=(",", ":")))
        members.extend(
            f"rank{rank['rank']}/{name}"
            for name in ("core-total-records.json", "clock-models.json", "dispatch.last.trace.json")
        )
    return members


def analyze(collection, revision, bs, hosts):
    values, groups, round_maxima, entries, manifests = [], {h: [] for h in hosts}, {}, {}, []
    route_hashes, profile_modes = set(), set()
    for rank in range(32):
        directory = collection / f"rank{rank}"
        rows = json.loads((directory / "core-total-records.json").read_text())
        models = json.loads((directory / "clock-models.json").read_text())
        assert models["rank"] == rank and models["period_cycles"] == 1000000
        targets = schedule_targets(models)
        for model, expected_rank in ((models["local"], rank % 16), (models["bridge"], rank // 16)):
            assert model["rank"] == expected_rank and model["state"] == 2
            assert model["window_us"] == 20000000 and model["span"] >= 20000000000 and model["samples"] >= 4
            assert model["frequency"] == 1000000000 and abs(model["rate"]) < 0.001
        assert len(rows) == 40
        mode = rows[0].get("profile_mode", "full")
        assert mode in ("full", "core-total")
        profile_modes.add(mode)
        for r, row in enumerate(rows):
            assert row.get("profile_mode", "full") == mode
            assert row.get("stage_details_enabled", True) == (mode == "full")
            assert (row["rank"], row["round"], row["bs"], row["revision"]) == (rank, r, bs, revision)
            assert row["warmup"] == (r < 10) and row["tick_hz"] == 1000000000
            assert row["clock_target"] == targets[r]
            assert [c["core"] for c in row["cores"]] == list(range(56))
            assert all(
                row["clock_local_deadline"] <= c["start"] < c["end"]
                and (r < 10 or c["start"] - row["clock_local_deadline"] < 250000)
                for c in row["cores"]
            )
            route_hashes.add(row["route_sha256"])
            entries.setdefault(r, []).append(
                (rank, row["clock_target"], corrected_entry(models, min(c["start"] for c in row["cores"])))
            )
            if r >= 10:
                samples = [(c["end"] - c["start"]) / 1000 for c in row["cores"]]
                values.extend(samples)
                groups[hosts[rank // 16]].extend(samples)
                round_maxima[r] = max(round_maxima.get(r, 0), max(samples))
        raw = (directory / "dispatch.last.trace.json").read_bytes()
        trace = json.loads(raw)
        assert trace["metadata"]["revision"] == revision and trace["metadata"]["round"] == 39
        assert trace["metadata"]["clock_aligned"] and trace["metadata"]["clock_target"] == rows[-1]["clock_target"]
        if mode == "core-total":
            assert trace["metadata"]["profile_mode"] == mode and not trace["metadata"]["stage_details_enabled"]
            assert len(trace["traceEvents"]) == 56
            assert all(e["name"] == "core_total" and e["ph"] == "X" for e in trace["traceEvents"])
            assert {e["tid"] for e in trace["traceEvents"]} == set(range(56))
        manifests.append(
            dict(rank=rank, file=f"rank{rank}/dispatch.last.trace.json", sha256=hashlib.sha256(raw).hexdigest())
        )
    assert len(route_hashes) == 1 and len(values) == 53760 and len(profile_modes) == 1
    assert len(list(collection.rglob("*.trace.json"))) == 32
    alignments, formal_spreads, host_gaps, lags = [], [], [], []
    for r in range(40):
        row = entries[r]
        assert len(row) == 32 and len({x[1] for x in row}) == 1, "ranks selected different millisecond targets"
        target = row[0][1]
        starts = [float((x[2] - target) / 1000) for x in row]
        assert min(starts) >= 0 and (r < 10 or max(starts) < 250)
        spread = max(starts) - min(starts)
        gap = statistics.mean(starts[16:]) - statistics.mean(starts[:16])
        alignments.append(
            dict(round=r, target=target, entry_lag_us=starts, spread_us=spread, host1_minus_host0_entry_mean_us=gap)
        )
        if r >= 10:
            formal_spreads.append(spread)
            host_gaps.append(gap)
            lags.extend(starts)
    result = dict(
        passed=True,
        revision=revision,
        operator_revision="df260088c293ab86c0b2be716741b28c2b4cd839",
        bs=bs,
        warmup=10,
        measured=30,
        verified_ranks=32,
        verified_rounds_per_rank=40,
        metric="core_total",
        core_total_samples=len(values),
        kernel_profile_enabled=True,
        profile_mode=next(iter(profile_modes)),
        stage_details_enabled=profile_modes == {"full"},
        acl_statistics_enabled=False,
        trace_count=32,
        trace_hashes_verified=32,
        last_trace_round=39,
        physical_hosts_by_logical_group=hosts,
        rank_ranges=[[0, 15], [16, 31]],
        clock_aligned=True,
        shared_targets_verified=True,
        missed_targets=0,
        group_stats={**{h: stats(v) for h, v in groups.items()}, "all": stats(values)},
        round_core_maxima_stats=stats(list(round_maxima.values())),
        aligned_entry_spread_stats=stats(formal_spreads),
        aligned_entry_lag_stats=stats(lags),
        host1_minus_host0_aligned_entry_mean_stats=stats(host_gaps),
        route_sha256=next(iter(route_hashes)),
        scope="core_total: formal rounds10-39,56 cores/rank; includes device final rendezvous; "
        "clock calibration, sleep_at, external barrier excluded; entry alignment is model-relative",
    )
    (collection / "clock-entry-alignment.json").write_text(json.dumps(alignments, indent=2) + "\n")
    (collection / "trace-manifest.json").write_text(
        json.dumps(dict(revision=revision, traces=manifests), indent=2) + "\n"
    )
    (collection / "verified-result.json").write_text(json.dumps(result, indent=2) + "\n")
    return result
