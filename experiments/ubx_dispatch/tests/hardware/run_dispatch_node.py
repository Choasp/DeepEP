#!/usr/bin/env python3
"""启动完整EP32 worker并归档原始记录；每卡4路RDMA、组内四卡分摊16个路由来源。"""

import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import threading
import time

from control_plane import Gate, Handler, Server
from export_dispatch_trace import export
from clock_calibration import calibrate
from core_total_results import export_core_total


def active_ranks(local_ranks):
    return [server * 16 + lane for server in range(2) for lane in range(local_ranks)]


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def load_case(directory, bs, local_ranks=16):
    ranks = active_ranks(local_ranks)
    mode = "full" if local_ranks == 16 else "2x2"
    manifest = json.loads((directory / "manifest.json").read_text())
    assert (
        manifest["ep_size"],
        manifest["mode"],
        manifest["experts"],
        manifest["experts_per_rank"],
        manifest["active_ranks"],
    ) == (32, mode, 384, 12, ranks)
    (case,) = [c for c in manifest["cases"] if c["bs"] == bs]
    assert case["shape"] == [32, bs, 8]
    for name in ("expert_ids.bin", "expected.json", "expected_rows.bin"):
        description = case["files"][name]
        assert description["file"] == f"bs{bs}/{name}"
        path = directory / description["file"]
        assert path.stat().st_size == description["bytes"] and digest(path) == description["sha256"], name
    expected = json.loads((directory / f"bs{bs}/expected.json").read_text())
    assert expected["ep_size"] == 32 and expected["bs"] == bs
    assert [r["rank"] for r in expected["ranks"]] == ranks
    return manifest, case, expected


def acl_statistics(rows):
    # Host只汇总正式轮的ACL事件耗时；不触及设备流水，也不把barrier计入Dispatch。
    measured = [row for row in rows if not row["warmup"]]
    values = [row["dispatch_kernel_us"] for row in measured]
    assert values and all(math.isfinite(value) and value > 0 for value in values)
    return dict(
        samples=len(values),
        units="us",
        warmup_excluded=True,
        first_round=measured[0]["round"],
        last_round=measured[-1]["round"],
        mean_us=statistics.mean(values),
        min_us=min(values),
        max_us=max(values),
    )


def verify_rank(
    directory,
    node,
    bs,
    revision,
    case,
    expected,
    ranks,
    no_stats=False,
    no_profile=False,
    measured=50,
    clock_aligned=False,
    profile_mode=None,
):
    # 历史调用沿用no_profile；新调用显式选择完整/首尾/生产模式。
    profile_mode = profile_mode or ("none" if no_profile else "full")
    assert profile_mode in ("none", "full", "core-total")
    assert not no_profile or profile_mode == "none"
    no_profile = profile_mode == "none"
    full_profile = profile_mode == "full"
    assert 1 <= measured <= 54
    total = 10 + measured
    rows = [json.loads(line) for line in (directory / "rounds.jsonl").read_text().splitlines()]
    assert len(rows) == total
    split_payload = rows[-1].get("payload_distribution") == "rank_group_8"
    output_layout = rows[-1]["output_layout"]
    schedule = {
        "receiver_source_segments_v3": "offloaded_local_source_v1",
        "receiver_server_segments_v1": "dense_server_segments_v1",
        "receiver_global_expert_order_v1": "dense_global_prefix_v1",
    }[output_layout]
    global_output = output_layout == "receiver_global_expert_order_v1"
    dense_output = global_output or output_layout == "receiver_server_segments_v1"
    reference = expected["ranks"][node]
    for r, row in enumerate(rows):
        assert (row["round"], row["epoch"], row["warmup"]) == (r, r + 1, r < 10)
        assert (row["node"], row["rank"], row["bs"], row["ep_size"], row["sender_qps"]) == (
            node,
            ranks[node],
            bs,
            32,
            16,
        )
        assert row["active_ranks"] == len(ranks)
        assert row.get("clock_aligned", False) == clock_aligned
        if clock_aligned:
            assert row["clock_target"] > 0 and row["clock_target"] % (row["tick_hz"] // 1000) == 0
            assert row["clock_local_deadline"] > 0
            assert all(
                c["profile"]["start"] >= row["clock_local_deadline"]
                and (r < 10 or c["profile"]["start"] - row["clock_local_deadline"] < row["tick_hz"] / 4000)
                for c in row["cores"]
            )
        assert row.get("kernel_profile_enabled", True) == (not no_profile)
        assert row.get("profile_mode", "none" if no_profile else "full") == profile_mode
        assert row["route_distribution"] == "replicate4"
        assert (row.get("payload_distribution") == "rank_group_8") == split_payload
        assert row["route_qps"] == 4 and row["route_sync_verified"]
        assert row.get("stage_details_enabled", full_profile) == full_profile
        assert row["relay_watch_detail_enabled"] == (r == total - 1 and full_profile)
        assert row["route_sync_detail_enabled"] == (r == total - 1 and full_profile)
        assert row["verified"] and row["flags_epoch_verified"] and row["rows"] == reference["total_rows"]
        assert row["role_partition"] == [16, 8, 16, 16]
        assert (row["receiver_schedule"], row["output_layout"], row["output_row_bytes"]) == (
            schedule,
            output_layout,
            4096,
        )
        if profile_mode == "core-total":
            assert row["kernel_symbol"] == "ubx_dispatch_core_total"
            assert [c["core"] for c in row["cores"]] == list(range(56))
            assert all(c["profile"]["status"] == 0 and c["profile"]["active"] == 1 for c in row["cores"])
        elif no_profile:
            assert row["kernel_symbol"] == "ubx_dispatch" and row["cores"] == []
            assert math.isfinite(row["dispatch_kernel_us"]) and row["dispatch_kernel_us"] > 0
        else:
            assert [c["core"] for c in row["cores"]] == list(range(56))
            assert all(c["profile"]["status"] == 0 and c["profile"]["dropped"] == 0 for c in row["cores"])
        # 每轮证据固定绑定提交与同一输入；轮次payload变化由C++逐字节参考核验。
        row.update(revision=revision, route_sha256=case["files"]["expert_ids.bin"]["sha256"])
    queues = json.loads((directory / "rdma-queues.json").read_text())
    assert len(queues) == 16 and [q["sender_core"] for q in queues] == list(range(16))
    assert all(
        q["error"] == 0
        and q["producer"] == q["completed"]
        and 0 <= q["cq_consumer"] <= total
        and bool(q["producer"]) == bool(q["cq_consumer"])
        for q in queues
    )
    raw_routes = (directory / "expert_ids.bin").read_bytes()
    route_bytes = 32 * bs * 8 * 4
    assert len(raw_routes) == total * route_bytes
    assert all(
        hashlib.sha256(raw_routes[r * route_bytes : (r + 1) * route_bytes]).hexdigest()
        == case["files"]["expert_ids.bin"]["sha256"]
        for r in range(total)
    )
    (directory / "rounds.jsonl").write_text("".join(json.dumps(row, separators=(",", ":")) + "\n" for row in rows))
    if profile_mode == "core-total":
        summary = export_core_total(directory, rows, no_stats=no_stats)
        result = dict(
            node=node,
            rank=ranks[node],
            verified=True,
            verified_rounds=total,
            active_sender_qps=16,
            kernel_profile_enabled=True,
            profile_mode=profile_mode,
            stage_details_enabled=False,
            active_route_qps=4,
            route_distribution="replicate4",
            trace_count=1,
            last_round=total - 1,
            trace_sha256=digest(directory / "dispatch.last.trace.json"),
        )
        if summary is not None:
            result["summary"] = summary
        return result
    if no_profile:
        assert not (directory / "events.bin").exists() and not list(directory.glob("*.trace.json"))
        (directory / "last-round.json").write_text(json.dumps(rows[-1], indent=2) + "\n")
        result = dict(
            node=node,
            rank=ranks[node],
            verified=True,
            verified_rounds=total,
            active_sender_qps=16,
            active_route_qps=4,
            route_distribution="replicate4",
            kernel_profile_enabled=False,
            trace_count=0,
            last_round=total - 1,
            dispatch_kernel_us=rows[-1]["dispatch_kernel_us"],
        )
        if not no_stats:
            result["summary"] = acl_statistics(rows)
            (directory / "acl-summary.json").write_text(json.dumps(result["summary"], indent=2) + "\n")
        return result
    summary = export(directory, last_only=True, no_stats=no_stats)
    trace = directory / "dispatch.last.trace.json"
    data = json.loads(trace.read_text())
    timed = [e for e in data["traceEvents"] if e.get("ph") == "X"]
    assert data["metadata"]["round"] == total - 1 and data["metadata"]["warmup_excluded"]
    assert {e["args"]["round"] for e in timed} == {total - 1}
    assert {e["tid"] for e in timed if e["name"] == "core_total"} == set(range(56))
    # 验收每卡四源槽及组内读取路径，只有中转核0..3提交路由。
    assert data["metadata"]["route_sync_detail_version"] == 4
    assert data["metadata"]["route_distribution"] == "replicate4"
    assert {e["tid"] for e in timed if e["name"] == "route_send_to_doorbell"} == set(range(24, 28))
    first_relay = 16 if split_payload else 24
    assert {e["tid"] for e in timed if e["name"] == "route_sync"} == set(range(first_relay, 56))
    assert {e["tid"] for e in timed if e["name"] == "route_remote_load"} == set(range(40, 56))
    local_receivers, peer_receivers = set(range(16)), set(range(40, 56))
    publications = Counter(e["tid"] for e in timed if e["name"] == "receiver_segment_publish")
    assert publications == (
        {40: 1 if global_output else 2} if dense_output else {core: 1 for core in local_receivers | peer_receivers}
    )
    assert {e["tid"] for e in timed if e["name"] == "local_route_publish"} == peer_receivers - {40 + ranks[node] % 16}
    assert {e["tid"] for e in timed if e["name"] == "local_route_receive"} == local_receivers
    assert {e["tid"] for e in timed if e["name"] == "final_output_drain"} == local_receivers | peer_receivers
    assert not [
        e
        for e in timed
        if e["name"]
        in {
            "receiver_count_read",
            "receiver_tail_publish",
            "plan_directory_exchange",
            "plan_ready_wait",
            "plan_result_publish",
            "plan_ready_publish",
        }
    ]
    for event in ("receiver_info_sync", "receiver_count_publish"):
        actual = Counter(e["tid"] for e in timed if e["name"] == event)
        assert actual == ({core: 1 for core in local_receivers | peer_receivers} if dense_output else {})
    for event in ("receiver_prefix_publish", "plan_stats_prefix"):
        actual = Counter(e["tid"] for e in timed if e["name"] == event)
        assert actual == ({40: 2} if dense_output else {})
    points = [e for e in data["traceEvents"] if e.get("ph") == "i"]
    observed = [e for e in points if e["name"] == "route_peer_flag_observed"]
    expected_watchers = {
        core: 2 if split_payload and core < 40 else 1 for core in range(first_relay, 40 + len(ranks) // 2)
    }
    assert Counter(e["tid"] for e in observed) == expected_watchers
    assert not [e for e in points if e["name"] == "route_all_peers_ready"]
    assert sorted(p.name for p in directory.glob("*.trace.json")) == ["dispatch.last.trace.json"]
    binding = dict(
        ep_size=32,
        logical_rank=ranks[node],
        active_ranks=ranks,
        revision=revision,
        route_sha256=case["files"]["expert_ids.bin"]["sha256"],
    )
    if split_payload:
        binding["payload_distribution"] = "rank_group_8"
    data["metadata"].update(binding)
    data["metadata"]["clock_aligned"] = clock_aligned
    if clock_aligned:
        data["metadata"]["clock_target"] = rows[-1]["clock_target"]
        data["metadata"]["clock_models"] = json.loads((directory / "clock-models.json").read_text())
    trace.write_text(json.dumps(data, separators=(",", ":")))
    result = dict(
        node=node,
        rank=ranks[node],
        verified=True,
        verified_rounds=total,
        active_sender_qps=16,
        active_route_qps=4,
        route_distribution="replicate4",
        route_sync_detail_verified=True,
        trace_sha256=digest(trace),
    )
    # 不做统计时仅保留正确性回执与trace绑定，不重新创建summary.json。
    if not no_stats:
        summary.update(binding)
        (directory / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        result["summary"] = summary
    return result


def run(args):
    assert args.local_ranks == 16, "replicate4 requires full EP32"
    # 旧--no-profile是none别名；首尾与完整模式在启动前固定到不同kernel符号。
    profile_mode = "none" if args.no_profile else args.profile_mode
    args.no_profile = profile_mode == "none"
    assert profile_mode != "core-total" or not args.barrier_only
    assert not args.no_profile or not args.barrier_only
    assert (args.clock_models is None) == (args.clock_kernel is None)
    if args.clock_install is not None:
        assert args.clock_models is None and args.local_ranks == 16 and not args.no_profile and not args.barrier_only
    if args.clock_models is not None:
        assert args.local_ranks == 16 and not args.no_profile and not args.barrier_only
        assert args.clock_models.is_dir() and args.clock_kernel.is_file()
    assert 1 <= args.measured <= 54
    assert not args.barrier_only or args.measured == 50
    # 四个stage按server0卡号配对，连接区间从256起，实际bootstrap还加domain5。
    max_route_offset = 256 + (3 * 16 + 15) * 4 + 5
    max_bootstrap_offset = max(max_route_offset, 212 if args.clock_install else 0)
    assert args.tick_hz > 0 and 1024 <= args.port <= 65535 - max_bootstrap_offset
    assert re.fullmatch(r"[0-9a-f]{40}", args.revision)
    assert (
        len(args.devices) == args.local_ranks and len(set(args.devices)) == args.local_ranks and min(args.devices) >= 0
    )
    # 多卡部署显式绑定每个worker的本地NIC；不从逻辑rank猜测硬件拓扑。
    nics = args.nics if args.nics is not None else [args.nic] * args.local_ranks
    assert len(nics) == args.local_ranks
    assert all(re.fullmatch(r"[A-Za-z0-9_.-]{1,63}", nic) and nic not in (".", "..") for nic in nics)
    # 卡号不由可见性过滤器重映射；部署前须另行确认指定物理卡空闲。
    assert not any(os.environ.get(k) for k in ("ASCEND_RT_VISIBLE_DEVICES", "ASCEND_VISIBLE_DEVICES"))
    manifest, case, expected = load_case(args.case_dir, args.bs, args.local_ranks)
    participants = active_ranks(args.local_ranks)
    worker = args.build / "ubx_dispatch_hardware_ep32"
    kernel = args.build / "ubx_dispatch_ep32.o"
    barrier = args.build / "ubx_dispatch_round_barrier.o"
    assert all(p.is_file() and p.stat().st_size > 0 for p in (worker, kernel, barrier))
    args.output.mkdir(parents=True, exist_ok=False)
    if args.clock_install is not None:
        calibrate(args, nics)
    server = None
    processes = []
    logs = []
    nodes = list(range(args.host_index * args.local_ranks, (args.host_index + 1) * args.local_ranks))
    try:
        if args.host_index == 0:
            server = Server(("0.0.0.0", args.port), Handler)
            server.gate = Gate(str(args.port), nodes=len(participants))
            threading.Thread(target=server.serve_forever, daemon=True).start()
        # 只拥有本次启动的worker；任何失败终止本机整组，避免遗留peer写已释放内存。
        for node, device, nic in zip(nodes, args.devices, nics):
            directory = args.output / f"rank{node}"
            directory.mkdir()
            log = (directory / "worker.log").open("wb")
            logs.append(log)
            command = [
                str(worker),
                str(node),
                str(device),
                args.coordinator,
                str(args.port),
                str(kernel),
                str(barrier),
                str(directory),
                str(args.bs),
                "10",
                str(args.measured),
                str(manifest["seed"]),
                "0",
                nic,
                str(args.tick_hz),
                str(int(args.barrier_only)),
                str(args.case_dir / f"bs{args.bs}/expert_ids.bin"),
                str(args.local_ranks),
                str({"none": 0, "full": 1, "core-total": 2}[profile_mode]),
            ]
            if args.clock_models is not None:
                command.extend([str(args.clock_models), str(args.clock_kernel)])
            processes.append(subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT))
        deadline = time.monotonic() + 240
        while any(p.poll() is None for p in processes):
            if any(p.poll() not in (None, 0) for p in processes):
                raise RuntimeError("rank worker failed; inspect saved worker.log")
            if time.monotonic() >= deadline:
                raise TimeoutError("rank workers exceeded 240 seconds")
            time.sleep(0.2)
        assert all(p.returncode == 0 for p in processes)
    finally:
        if server:
            server.gate.abort("controller finished")
        for process in processes:
            if process.poll() is None:
                process.terminate()
        for process in processes:
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
        for log in logs:
            log.close()
        if server:
            server.shutdown()
            server.server_close()
    ranks = []
    for node in nodes:
        directory = args.output / f"rank{node}"
        if args.barrier_only:
            row = json.loads((directory / "barrier.json").read_text())
            assert row["verified"] and row["rounds"] == 60 and row["node"] == node
            assert row["status"] == [0, 60, node, 1]
            assert len(row["stamps"]) == 60
            assert all(s[0] <= s[1] and s[2:] == [r + 1, node] for r, s in enumerate(row["stamps"]))
            ranks.append(dict(node=node, verified=True, rounds=60))
        else:
            ranks.append(
                verify_rank(
                    directory,
                    node,
                    args.bs,
                    args.revision,
                    case,
                    expected,
                    participants,
                    no_stats=args.no_stats,
                    no_profile=args.no_profile,
                    measured=args.measured,
                    clock_aligned=args.clock_models is not None,
                    profile_mode=profile_mode,
                )
            )
    result = dict(
        revision=args.revision,
        ep_size=32,
        local_ranks=args.local_ranks,
        host_index=args.host_index,
        barrier_only=args.barrier_only,
        statistics_enabled=not args.no_stats,
        kernel_profile_enabled=not args.no_profile,
        profile_mode=profile_mode,
        stage_details_enabled=profile_mode == "full",
        warmup=10,
        measured=args.measured,
        clock_aligned=args.clock_models is not None,
        route_distribution="replicate4",
        passed=True,
        ranks=ranks,
        device_bindings=[
            dict(node=node, device=device, nic=nic) for node, device, nic in zip(nodes, args.devices, nics)
        ],
    )
    (args.output / "host-result.json").write_text(json.dumps(result, indent=2) + "\n")
    if args.clock_models is not None:
        from clock_results import prepare_host

        members = prepare_host(args.output)
        (args.output / "archive-members.json").write_text(json.dumps(members) + "\n")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host-index", type=int, choices=(0, 1), required=True)
    parser.add_argument("--local-ranks", type=int, choices=(16,), default=16, help="replicate4仅支持每server16卡")
    parser.add_argument("--devices", nargs="+", type=int, default=list(range(16)))
    parser.add_argument("--coordinator", required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument("--clock-models", type=Path)
    parser.add_argument("--clock-kernel", type=Path)
    parser.add_argument("--clock-install", type=Path, help="独立diagnostics安装；先训练机内/跨机模型，再逐轮sleep_at")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--case-dir", type=Path)
    parser.add_argument("--bs", type=int, choices=(32, 64, 128), required=True)
    parser.add_argument("--nic", default="hrn5_0")
    parser.add_argument("--nics", nargs="+", help="按devices顺序指定各worker的NIC；覆盖单一nic设置")
    parser.add_argument("--tick-hz", type=int, required=True)
    parser.add_argument("--revision", required=True)
    parser.add_argument("--barrier-only", action="store_true")
    parser.add_argument(
        "--measured", type=int, default=50, help="正式轮数1–54，默认50，预热固定10轮；barrier-only固定50轮"
    )
    parser.add_argument("--no-stats", action="store_true", help="保留逐轮正确性核验和末轮记录，不做统计")
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument(
        "--profile-mode",
        choices=("full", "core-total", "none"),
        default="full",
        help="full完整打点（默认）；core-total仅每AIV首尾；none生产入口",
    )
    profiles.add_argument(
        "--no-profile", action="store_true", help="使用生产入口及外部ACL计时，不生成内部trace；默认统计正式轮"
    )
    args = parser.parse_args()
    if args.case_dir is None:
        mode = "full"
        args.case_dir = Path(__file__).resolve().parents[2] / ("testcase/ep32-" + mode)
    for name in ("build", "output", "case_dir"):
        setattr(args, name, getattr(args, name).resolve())
    print(json.dumps(run(args)))


if __name__ == "__main__":
    main()
