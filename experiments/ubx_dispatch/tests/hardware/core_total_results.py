"""导出逐AIV首尾及路由分发模式；保留正式轮记录，末轮trace不生成内部阶段。"""

import json
import statistics


def export_core_total(directory, rows, no_stats=False):
    # 原始周期完整保留供跨rank分析；记录导出不参与设备计时。
    assert not (directory / "events.bin").exists()
    compact, values = [], []
    for row in rows:
        assert row["profile_mode"] == "core-total" and not row["stage_details_enabled"]
        assert [c["core"] for c in row["cores"]] == list(range(56))
        assert row["tick_hz"] > 0
        for item in row["cores"]:
            p = item["profile"]
            assert set(p) == {"start", "end", "status", "active"}
            assert p["active"] == 1 and p["status"] == 0 and 0 < p["start"] < p["end"]
            if not row["warmup"]:
                values.append((p["end"] - p["start"]) * 1e6 / row["tick_hz"])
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
                    "profile_mode",
                    "stage_details_enabled",
                )
            }
            | dict(
                cores=[dict(core=c["core"], start=c["profile"]["start"], end=c["profile"]["end"]) for c in row["cores"]]
            )
        )
        if "route_distribution" in row:
            compact[-1]["route_distribution"] = row["route_distribution"]
        if row["clock_aligned"]:
            compact[-1].update(clock_target=row["clock_target"], clock_local_deadline=row["clock_local_deadline"])
    (directory / "core-total-records.json").write_text(json.dumps(compact, separators=(",", ":")) + "\n")
    last = rows[-1]
    assert not last["warmup"]
    origin = min(c["profile"]["start"] for c in last["cores"])
    scale = 1e6 / last["tick_hz"]
    metadata = {key: last[key] for key in ("round", "rank", "bs", "revision", "route_sha256", "clock_aligned")}
    if "route_distribution" in last:
        metadata["route_distribution"] = last["route_distribution"]
    metadata.update(
        profile_mode="core-total",
        stage_details_enabled=False,
        warmup_excluded=True,
        scope="per-AIV core_total; final rendezvous included; record export and external barrier excluded",
    )
    if last["clock_aligned"]:
        metadata.update(
            clock_target=last["clock_target"], clock_models=json.loads((directory / "clock-models.json").read_text())
        )
    # trace中的56条事件仅由首尾记录构造，不伪造内部阶段和零耗时。
    trace = [
        dict(
            ph="X",
            name="core_total",
            cat="core_total",
            pid=last["rank"],
            tid=c["core"],
            ts=(c["profile"]["start"] - origin) * scale,
            dur=(c["profile"]["end"] - c["profile"]["start"]) * scale,
            args=dict(round=last["round"], rank=last["rank"]),
        )
        for c in last["cores"]
    ]
    (directory / "dispatch.last.trace.json").write_text(
        json.dumps(dict(traceEvents=trace, displayTimeUnit="us", metadata=metadata), separators=(",", ":")) + "\n"
    )
    assert sorted(p.name for p in directory.glob("*.trace.json")) == ["dispatch.last.trace.json"]
    if no_stats:
        return None
    summary = dict(
        metric="core_total",
        units="us",
        samples=len(values),
        warmup_excluded=True,
        first_round=next(row["round"] for row in rows if not row["warmup"]),
        last_round=last["round"],
        mean_us=statistics.mean(values),
        min_us=min(values),
        max_us=max(values),
        profile_mode="core-total",
        stage_details_enabled=False,
    )
    (directory / "core-total-summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    return summary
