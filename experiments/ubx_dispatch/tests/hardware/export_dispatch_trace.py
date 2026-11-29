#!/usr/bin/env python3
"""导出完整56核的 trace 和 CSV，分别记录机内发送与中转的排空。"""

import argparse
import csv
import json
from pathlib import Path
import statistics
import struct

# 提交窗口用于展示；内部准备、发布和等待分别累计，不能把整个窗口再次计入发送。
PAIRS = {
    10: (11, "route_read"),
    12: (13, "planning"),
    32: (33, "prepare"),
    34: (35, "submit_window"),
    38: (39, "send_completion_wait"),
    101: (102, "qp_backpressure"),
    103: (105, "sq_stop_publish"),
    105: (106, "wqe_encode"),
    106: (107, "sq_body_publish"),
    108: (109, "doorbell"),
    110: (111, "cq_poll"),
    111: (112, "cq_retire"),
    115: (116, "wqe_metadata"),
    50: (51, "flag_clear"),
    60: (61, "planning"),
    62: (63, "prepare"),
    64: (65, "send_issue"),
    1000: (1001, "local_sync"),
    1002: (1003, "UB_reuse_wait"),
    1004: (1005, "watch_window"),
}

# planning总窗口保留，以下子窗口用于定位，不能再次计入prepare_us。
PLAN_PAIRS = {
    1100: (1101, "plan_setup"),
    1102: (1103, "plan_route_read"),
    1104: (1105, "plan_route_encode"),
    1106: (1107, "plan_local_prefix"),
    1108: (1109, "plan_directory_build"),
    1110: (1111, "plan_result_publish"),
    1112: (1113, "plan_ready_publish"),
    1114: (1115, "plan_ready_wait"),
    1116: (1117, "plan_stats_read"),
    1118: (1119, "plan_stats_prefix"),
    1120: (1121, "plan_directory_exchange"),
    1122: (1123, "plan_directory_read"),
    1124: (1125, "plan_row_adjust"),
    1126: (1127, "plan_state_init"),
    1144: (1145, "plan_move_descriptors"),
}
CLEAR_PAIRS = {1128: (1129, "clear_zero_prepare"), 1130: (1131, "clear_issue"), 1132: (1133, "clear_drain_and_ready")}
PAIRS.update(PLAN_PAIRS)
PAIRS.update(CLEAR_PAIRS)
# WQE细分只作父窗口内的诊断，不再加入prepare/send成本；issue不表示向量已完成。
WQE_PAIRS = {
    1200: (1201, "wqe_meta_check"),
    1202: (1203, "wqe_meta_gather_issue"),
    1204: (1205, "wqe_meta_scan_issue"),
    1206: (1207, "wqe_meta_readback"),
    1208: (1209, "wqe_encode_setup"),
    1210: (1211, "wqe_wire_zero_issue"),
    1212: (1213, "wqe_register_issue"),
    1214: (1215, "wqe_encode_drain"),
    1216: (1217, "wqe_queue_state"),
    1218: (1219, "wqe_pending"),
    1220: (1221, "wqe_stop_prepare"),
    1222: (1223, "wqe_stop_publish"),
    1224: (1225, "wqe_body_publish"),
    1226: (1227, "wqe_head_publish"),
    1228: (1229, "wqe_dbr_publish"),
}
PAIRS.update(WQE_PAIRS)
# QP预取/收尾已包含在remote sender的planning中，仅展示，不重复累计成本。
PAIRS.update({1230: (1231, "qp_prefetch_issue"), 1232: (1233, "qp_restore_finish")})

# send_issue的诊断子窗口；保留历史逐片事件，当前每个专家一次4096 B提交。
SEND_ISSUE_PAIRS = {
    1300: (1301, "send_address_table_wait"),
    1302: (1303, "send_pipeline_dependency_issue"),
    1304: (1305, "send_fragment_loop"),
    1306: (1307, "send_fragment_address"),
    1308: (1309, "send_mte3_issue"),
    1310: (1311, "send_descriptor_read"),
    1312: (1313, "send_mte3_issue"),
}
SEND_ISSUE_TIMING = {
    "send_address_table_wait": "Scalar waits for Vector address table; later token initialization excluded",
    "send_pipeline_dependency_issue": "Scalar issues Vector/MTE3 handoff; waits execute on consumer pipes",
    "send_fragment_loop": "Scalar eight-fragment loop; includes child windows; not DMA completion",
    "send_fragment_address": "Scalar fragment address setup; not DMA execution",
    "send_mte3_issue": "Scalar transfer setup and MTE3 command issue; not DMA completion",
    "send_descriptor_read": "Scalar UB descriptor read",
}
PAIRS.update(SEND_ISSUE_PAIRS)
PAIRS[1314] = (1315, "send_completion_wait")

# 前十项互不重叠，覆盖watch的主要阶段；后三项嵌套于forward_batch，只作诊断。
RELAY_WATCH_PAIRS = {
    1400: (1401, "watch_arm"),
    1402: (1403, "watch_active_filter_issue"),
    1404: (1405, "watch_active_readback_wait"),
    1406: (1407, "watch_slot_setup"),
    1408: (1409, "watch_sample_setup_issue"),
    1410: (1411, "watch_flag_sample_issue"),
    1412: (1413, "watch_flag_filter_issue"),
    1414: (1415, "watch_ready_readback_wait"),
    1416: (1417, "watch_load_batch"),
    1418: (1419, "watch_forward_batch"),
    1420: (1421, "watch_task_descriptor_read"),
    1422: (1423, "watch_payload_handoff_issue"),
    1424: (1425, "watch_slot_record_issue"),
}
RELAY_WATCH_TOP = {label for event, (_, label) in RELAY_WATCH_PAIRS.items() if event < 1420}
RELAY_WATCH_TIMING = {
    "watch_arm": "Scalar optional armed publication; full dispatch passes armed=0",
    "watch_active_filter_issue": "Scalar issues S_V and Vector active-list compaction; not Vector execution time",
    "watch_active_readback_wait": "Scalar V_S completion wait before reading active count; includes preceding Vector work",
    "watch_slot_setup": "Scalar releases consumed epoch event and allocates eight MTE2_V slot events",
    "watch_sample_setup_issue": "Scalar issues sample-buffer initialization and V_MTE2 dependency; wait executes on MTE2",
    "watch_flag_sample_issue": "Scalar reads flag addresses and issues 32B MTE2 samples; not DMA completion",
    "watch_flag_filter_issue": "Scalar issues MTE2_V dependency, Vector epoch comparison and ready-list compaction; not completion",
    "watch_ready_readback_wait": "Scalar V_S completion wait before reading ready count; includes MTE2 and Vector dependencies",
    "watch_load_batch": "Scalar token selection, slot reuse dependencies, payload load issue and active-state updates; nested diagnostics",
    "watch_forward_batch": "Scalar descriptor reads, Vector handoff/preparation, target MTE3 issue and recycle-event issue; nested diagnostics",
    "watch_task_descriptor_read": "Scalar UB ready-index and token-directory reads plus slot arithmetic",
    "watch_payload_handoff_issue": "Scalar issues MTE2_V and prior V_MTE3-consumption waits; waits execute on Vector",
    "watch_slot_record_issue": "Scalar issues MTE3_MTE2 recycle notification after all token targets; not completion",
    "watch_loop_control": "Derived gaps between top-level stages: Scalar loop control, transitions and instrumentation overhead",
}
PAIRS.update(RELAY_WATCH_PAIRS)

# 路由同步保留父窗口及分段，不参与现有prepare/send累计；不加入额外流水等待。
ROUTE_SYNC_PAIRS = {
    1500: (1501, "route_sync"),
    1502: (1503, "route_local_prefetch_issue"),
    1506: (1507, "route_peer_flag_wait"),
    1510: (1511, "route_notify_publish"),
    1512: (1513, "route_notify_wait"),
    1516: (1517, "route_remote_load"),
    1518: (1519, "route_send_to_doorbell"),
}
ROUTE_SYNC_TIMING = {
    "route_sync": "receiver: route sync entry to complete global route snapshot in UB; relay: entry to route load issue/dependency submission",
    "route_local_prefetch_issue": "Scalar submits 16 local-server GM-to-UB copies; not DMA completion",
    "route_peer_flag_wait": "Scalar polling entry to successful epoch observation; includes queued MTE2, comparison and readback",
    "route_notify_publish": "prepare 20 epoch slots, issue strided MTE3 and confirm completion",
    "route_notify_wait": "poll own 512B notification block until all 16 peer slots match",
    "route_remote_load": "receiver: submit 16 remote-server route copies from local-server IPC mappings and confirm completion",
    "route_send_to_doorbell": "route send preparation, WQE publication and doorbell submission; excludes CQ completion",
}
ROUTE_SYNC_POINTS = {
    1504: (
        "route_local_prefetch_confirmed",
        "completion upper bound including first flag sample/comparison/readback; not isolated DMA duration",
    ),
    1508: ("route_peer_flag_observed", "Scalar observes complete epoch flag; not NIC arrival time"),
    1514: ("route_all_peers_ready", "Scalar observes all 16 peer notifications"),
}
PAIRS.update(ROUTE_SYNC_PAIRS)
# 诊断父窗口包含既有规划子窗口，不能再次加进planning耗时。
RECEIVER_SYNC_PAIRS = {
    1520: (1521, "receiver_info_sync"),
    1522: (1523, "receiver_prefix_publish"),
    1524: (1525, "receiver_tail_publish"),
    1526: (1527, "receiver_count_publish"),
    1528: (1529, "receiver_count_read"),
    1530: (1531, "receiver_segment_publish"),
}
RECEIVER_SYNC_TIMING = {
    "receiver_segment_publish": "after this receiver payload output drain: write its 32B begin/end descriptor and confirm MTE3 completion; no peer-count dependency",
    "receiver_info_sync": "local count publication, previous-core ready wait and count read/sum; historical runs: tail chain or statistics/prefix exchange; not pure DMA time",
    "receiver_count_publish": "each receiver independently writes its own token count, confirms completion, then publishes eight epoch words; excludes payload output completion",
    "receiver_count_read": "after all preceding ready flags match: one strided GM-to-UB count read, completion wait and Scalar sum; core0 has no preceding counts",
    "receiver_tail_publish": "each receiver writes cumulative end slot, confirms data completion, then publishes eight epoch words; excludes payload output completion",
    "receiver_prefix_publish": "core0 publishes source prefixes, global counts and epoch-ready using existing completion waits",
}
PAIRS.update(RECEIVER_SYNC_PAIRS)
PAIRS.update(
    {
        1540: (1541, "local_route_publish"),
        1542: (1543, "local_route_receive"),
        1546: (1547, "local_sender_completion_wait"),
    }
)


LEGACY_PARTITION = [12, 16, 16, 12]
PREVIOUS_PARTITION = [12, 8, 16, 20]
CURRENT_PARTITION = [16, 8, 16, 16]

# 这些窗口改为Scalar下发边界；保留原列名以便读取历史采集，单独标明测量语义。
ISSUE_WINDOWS = {
    "route_read",
    "plan_setup",
    "plan_route_read",
    "plan_route_encode",
    "plan_directory_build",
    "plan_directory_read",
    "plan_stats_read",
    "wqe_encode",
    "wqe_encode_drain",
    "wqe_stop_publish",
    "sq_stop_publish",
}


def partition_for(rows):
    # 旧采集未带字段，沿用其原始核划分；新采集显式标记，避免改错历史trace。
    partition = rows[0].get("role_partition", LEGACY_PARTITION)
    assert partition in (LEGACY_PARTITION, PREVIOUS_PARTITION, CURRENT_PARTITION)
    assert all(row.get("role_partition", LEGACY_PARTITION) == partition for row in rows)
    return partition


def role(core, partition):
    boundary = 0
    for count, name in zip(partition, ("remote_sender", "local_sender", "relay", "receiver")):
        boundary += count
        if core < boundary:
            return name
    raise AssertionError(f"invalid business core {core}")


def export_average(directory, cores, rounds, measured):
    """按正式轮算术平均展示耗时构成；拼接的子阶段不表示真实发生顺序。"""
    sample_count = len(measured)
    assert sample_count == len(rounds) and sample_count > 0
    assert len(cores) == sample_count * 56
    assert {int(row["round"]) for row in rounds} == {row["round"] for row in measured}
    node = measured[0]["node"]
    partition = partition_for(measured)
    average = []
    events = [
        {
            "ph": "M",
            "name": "process_name",
            "pid": node,
            "args": {"name": f"rank{node}: mean of {sample_count} measured rounds; synthetic cost layout"},
        }
    ]
    for core in range(56):
        selected = [row for row in cores if int(row["core"]) == core]
        assert len(selected) == sample_count and {int(row["round"]) for row in selected} == {
            row["round"] for row in measured
        }
        row = {"core": core, "role": role(core, partition), "samples": sample_count}
        watch_samples = [item for item in selected if item["relay_watch_detail_enabled"]]
        row["relay_watch_detail_samples"] = len(watch_samples)
        watch_keys = {label for _, label in RELAY_WATCH_PAIRS.values()} | {
            "watch_loop_control",
            "watch_detail_covered",
            "watch_scan_count",
            "watch_sampled_flags",
            "watch_ready_tokens",
            "watch_empty_poll_batches",
        }
        for key in selected[0]:
            if key not in ("round", "core", "role", "relay_watch_detail_enabled"):
                samples = watch_samples if key in watch_keys else selected
                row[key] = statistics.mean(float(item[key]) for item in samples) if samples else None
        # 总条保留相对本轮最早核入口的平均偏移；内部只按成本分类排列，不匹配可变数量的token事件。
        assert all(item["cores"][core]["core"] == core for item in measured)
        offset = statistics.mean(
            (item["cores"][core]["profile"]["start"] - min(c["profile"]["start"] for c in item["cores"]))
            * 1e6
            / item["tick_hz"]
            for item in measured
        )
        other = row["core_us"] - row["prepare_us"] - row["send_us"]
        assert other >= -1e-6, f"overlapping average cost categories for core {core}"
        row["other_us"] = max(0.0, other)
        average.append(row)
        events.append(
            {
                "ph": "M",
                "name": "thread_name",
                "pid": node,
                "tid": core,
                "args": {"name": f"AIV {core:02d} / {role(core, partition)}"},
            }
        )
        events.append(
            {
                "ph": "X",
                "name": "core_total_mean",
                "cat": "average",
                "pid": node,
                "tid": core,
                "ts": offset,
                "dur": row["core_us"],
                "args": dict(row),
            }
        )
        for name, key in [("prepare_mean", "prepare_us"), ("send_mean", "send_us"), ("other_mean", "other_us")]:
            events.append(
                {
                    "ph": "X",
                    "name": name,
                    "cat": "average_cost",
                    "pid": node,
                    "tid": core,
                    "ts": offset,
                    "dur": row[key],
                    "args": {"samples": sample_count, "synthetic_position": True},
                }
            )
            offset += row[key]
    barrier_offset = statistics.mean(
        (item["barrier"][0] - min(c["profile"]["start"] for c in item["cores"])) * 1e6 / item["tick_hz"]
        for item in measured
    )
    result = {
        "node": node,
        "role_partition": partition,
        "logical_rank": measured[0]["rank"],
        "samples": sample_count,
        "warmup_excluded": True,
        "aggregation": "arithmetic mean over measured rounds",
        "barrier_excluded": True,
        "layout": "core entry offsets averaged per round; cost categories concatenated synthetically; no cross-core overlap inference",
        "dispatch_core_envelope_mean_us": statistics.mean(float(row["dispatch_core_envelope_us"]) for row in rounds),
        "dispatch_kernel_mean_us": statistics.mean(float(row["dispatch_kernel_us"]) for row in rounds),
        "barrier_mean_us": statistics.mean(float(row["barrier_us"]) for row in rounds),
    }
    events.extend(
        [
            {
                "ph": "M",
                "name": "thread_name",
                "pid": node,
                "tid": 56,
                "args": {"name": "DeviceBarrier mean (excluded)"},
            },
            {
                "ph": "X",
                "name": "DeviceBarrier_mean",
                "cat": "barrier",
                "pid": node,
                "tid": 56,
                "ts": barrier_offset,
                "dur": result["barrier_mean_us"],
                "args": {"samples": sample_count, "excluded_from_operator": True},
            },
        ]
    )
    (directory / "dispatch.average.trace.json").write_text(
        json.dumps({"traceEvents": events, "displayTimeUnit": "us", "metadata": result}, separators=(",", ":"))
    )
    with (directory / "average.cores.csv").open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=list(average[0]))
        writer.writeheader()
        writer.writerows(average)
    (directory / "average.summary.json").write_text(json.dumps(result, indent=2) + "\n")
    return result


# v3/v4 按源记录 load，v5/v6 按专家任务记录 load。v6 的输出事件按连续批记录。
RECEIVER_METRICS = (
    "receiver_payload_count",
    "receiver_load_gap_count",
    "receiver_token_load_gap_mean_us",
    "receiver_token_load_gap_max_us",
    "receiver_last_output_from_watch_us",
    "receiver_last_output_from_core_us",
    "receiver_final_output_drain_us",
    "receiver_last_output_to_drain_complete_us",
)


def receiver_pipeline(events, record, scale, source_span=None, drain_events=(38, 39)):
    """统计接收核 Scalar 下发间隔和输出排空耗时。"""
    loads = sorted(
        ((timestamp, token) for event, token, _, _, timestamp in events if event == 1141), key=lambda load: load[0]
    )
    finishes = [timestamp for event, _, _, _, timestamp in events if event == drain_events[1]]
    begins = [timestamp for event, _, _, _, timestamp in events if event == drain_events[0]]
    watches = [timestamp for event, _, _, _, timestamp in events if event == 1004]
    issued = [(token, timestamp) for event, token, _, _, timestamp in events if event == 1142]
    assert len(begins) == len(finishes) == len(watches) == len(issued) == 1
    assert len(loads) == issued[0][0]
    metrics = dict.fromkeys(RECEIVER_METRICS, 0)
    spans = [
        ("final_output_drain", begins[0], finishes[0], {"timing": "completion measurement; Finish waits for MTE3_S"})
    ]
    metrics["receiver_payload_count"] = len(loads)
    metrics["receiver_load_gap_count"] = max(0, len(loads) - 1)
    metrics["receiver_final_output_drain_us"] = (finishes[0] - begins[0]) * scale
    assert finishes[0] >= begins[0]

    def task_fields(key, prefix=""):
        if source_span is None:
            return {prefix + "source": key}
        return {prefix + "task": key, prefix + "source": key % source_span, prefix + "local_expert": key // source_span}

    gaps = []
    for (previous_timestamp, previous_source), (timestamp, source) in zip(loads, loads[1:]):
        gaps.append((timestamp - previous_timestamp) * scale)
        spans.append(
            (
                "token_load_issue_gap",
                previous_timestamp,
                timestamp,
                dict(
                    task_fields(previous_source, "previous_"),
                    **task_fields(source),
                    timing="between Scalar load issue timestamps; not DMA start",
                ),
            )
        )
    if loads:
        # 65紧邻最后一个输出指令；1142在Record之后确认任务数，只用于核对阶段完成。
        last_output = max(timestamp for event, _, _, _, timestamp in events if event == 65)
        assert last_output >= loads[-1][0] and finishes[0] >= issued[0][1] >= last_output >= watches[0]
        metrics.update(
            receiver_token_load_gap_mean_us=statistics.mean(gaps) if gaps else 0,
            receiver_token_load_gap_max_us=max(gaps, default=0),
            receiver_last_output_from_watch_us=(last_output - watches[0]) * scale,
            receiver_last_output_from_core_us=(last_output - record["start"]) * scale,
            receiver_last_output_to_drain_complete_us=(finishes[0] - last_output) * scale,
        )
        spans.append(
            (
                "last_output_to_drain_complete",
                last_output,
                finishes[0],
                {"timing": "Scalar all-outputs-issued to Finish completion"},
            )
        )
    return metrics, spans, last_output if loads else None


def export(directory, last_only=False, no_stats=False):
    rows = [json.loads(line) for line in (directory / "rounds.jsonl").read_text().splitlines()]
    assert rows and all(
        row["verified"] and (row.get("flags_epoch_verified") or row.get("flags_zero_verified")) for row in rows
    )
    assert 11 <= len(rows) <= 64
    assert all(row["round"] == r and row["warmup"] == (r < 10) for r, row in enumerate(rows))
    raw = (directory / "events.bin").read_bytes()
    measured = [row for row in rows if not row["warmup"]]
    last_round = measured[-1]["round"]
    origin = min(item["profile"]["start"] for item in measured[-1]["cores"])
    scale = 1e6 / measured[0]["tick_hz"]
    node = rows[0]["node"]
    partition = partition_for(rows)
    receiver_cost_accounting = (
        "v3/v4/v5/v6 use send_issue parent; receiver ticks[5,6,9,11] omitted; not comparable with v2 microscopic costs"
        if rows[0].get("pipeline_timing")
        in ("consumer_wait_v3", "consumer_wait_v4", "consumer_wait_v5", "consumer_wait_v6")
        else "legacy receiver stage counters"
    )
    trace = []
    summary = []
    round_summary = []

    def span(name, core, begin, end, arguments, category="dispatch"):
        assert end >= begin
        if arguments["round"] != last_round:
            return
        issue_window = name in ISSUE_WINDOWS or (
            name == "prepare" and arguments.get("role") in ("relay", "remote_sender")
        )
        timing = rows[0].get("pipeline_timing")
        if (
            timing
            in ("consumer_wait_v2", "consumer_wait_v3", "consumer_wait_v4", "consumer_wait_v5", "consumer_wait_v6")
            and arguments.get("role") == "receiver"
            and name in ("prepare", "send_issue")
        ):
            issue_window = True
        if (
            timing
            in (
                "consumer_wait_v1",
                "consumer_wait_v2",
                "consumer_wait_v3",
                "consumer_wait_v4",
                "consumer_wait_v5",
                "consumer_wait_v6",
            )
            and issue_window
        ):
            arguments = dict(arguments, timing="scalar_issue; consumer pipeline waits for completion")
        if name in SEND_ISSUE_TIMING:
            arguments = dict(
                arguments,
                timing=SEND_ISSUE_TIMING[name],
                stream="Scalar",
                included_in="send_issue",
                diagnostic_only=True,
            )
            category = "send_issue_detail"
        if name in RELAY_WATCH_TIMING:
            arguments = dict(
                arguments,
                timing=RELAY_WATCH_TIMING[name],
                stream="Scalar",
                included_in="watch_window",
                diagnostic_only=True,
            )
            category = "relay_watch_detail"
        trace.append(
            {
                "name": name,
                "cat": category,
                "ph": "X",
                "pid": node,
                "tid": core,
                "ts": (begin - origin) * scale,
                "dur": (end - begin) * scale,
                "args": arguments,
            }
        )

    trace.append(
        {
            "ph": "M",
            "name": "process_name",
            "pid": node,
            "args": {"name": f"test rank{node} / logical rank{rows[0]['rank']}; native device clock"},
        }
    )
    for core in range(57):
        name = f"AIV {core:02d} / {role(core, partition)}" if core < 56 else "round DeviceBarrier (excluded)"
        trace.append({"ph": "M", "name": "thread_name", "pid": node, "tid": core, "args": {"name": name}})
    # 不做统计时只解析末轮事件；全部轮次的正确性仍由上面的verified记录约束。
    for row in measured[-1:] if no_stats else measured:
        assert [item["core"] for item in row["cores"]] == list(range(56))
        first = min(item["profile"]["start"] for item in row["cores"])
        last = max(item["profile"]["end"] for item in row["cores"])
        barrier_begin, barrier_end = row["barrier"]
        assert barrier_begin >= last
        if not no_stats:
            round_summary.append(
                {
                    "round": row["round"],
                    "dispatch_core_envelope_us": (last - first) * scale,
                    "dispatch_kernel_us": row["dispatch_kernel_us"],
                    "barrier_us": (barrier_end - barrier_begin) * scale,
                    "rows": row["rows"],
                }
            )
        span(
            "DeviceBarrier",
            56,
            barrier_begin,
            barrier_end,
            {"round": row["round"], "excluded_from_operator": True},
            "barrier",
        )
        for item in row["cores"]:
            core = item["core"]
            record = item["profile"]
            assert record["status"] == 0 and record["dropped"] == 0
            counters = {label: 0.0 for _, label in PAIRS.values()}
            counters.update(
                plan_ready_polls=0,
                plan_route_bytes=0,
                plan_published_records=0,
                plan_directory_records=0,
                plan_nonempty_segments=0,
                plan_move_count=0,
                clear_batches=0,
                cq_polls=0,
                cq_snapshot_bytes=0,
                wqe_tasks=0,
                wqe_tokens=0,
                wqe_blocks=0,
                rdma_payload_bytes=0,
                watch_loop_control=0.0,
                watch_detail_covered=0.0,
                watch_scan_count=0,
                watch_sampled_flags=0,
                watch_ready_tokens=0,
                watch_empty_poll_batches=0,
            )
            pending = {}
            decoded = []
            send_details = {}
            watch_phases = []
            sends = 0
            tasks = 0
            args = {"round": row["round"], "role": role(core, partition)}
            relay_stage = args["role"] == "relay"
            relay_watch_work = 0.0
            last_mte3_issue = None
            global_output = row.get("receiver_schedule") == "dense_global_prefix_v1"
            dense_output = global_output or row.get("receiver_schedule") == "dense_server_segments_v1"
            offloaded = dense_output or row.get("receiver_schedule") == "offloaded_local_source_v1"
            local_receiver = offloaded and args["role"] == "remote_sender"
            is_receiver = local_receiver or args["role"] == "receiver"
            if offloaded and is_receiver:
                args["receiver_path"] = "local" if local_receiver else "peer"
            span("core_total", core, record["start"], record["end"], args)
            for index in range(record["count"]):
                packed, timestamp = struct.unpack_from("<QQ", raw, item["event_offset"] + index * 16)
                event, token, route = packed & 0xFFFF, packed >> 16 & 0xFFFF, packed >> 32 & 0xFF
                fragment = packed >> 40 & 0xFF
                assert row.get("relay_watch_detail_enabled", True) or not 1400 <= event <= 1425
                assert row.get("route_sync_detail_enabled", True) or not 1500 <= event <= 1531
                decoded.append((event, token, route, fragment, timestamp))
                assert record["start"] <= timestamp <= record["end"]
                if event == 1313:
                    last_mte3_issue = timestamp
                # 单点同时提供本核与本rank核入口基准；跨rank设备时钟不可相减。
                if event in ROUTE_SYNC_POINTS and row["round"] == last_round:
                    name, timing = ROUTE_SYNC_POINTS[event]
                    detail = dict(
                        args,
                        timing=timing,
                        core_entry_us=(timestamp - record["start"]) * scale,
                        rank_entry_us=(timestamp - origin) * scale,
                    )
                    if event == 1508:
                        detail["peer_lane"] = (
                            token
                            if args["role"] == "receiver" or row.get("payload_distribution") == "rank_group_8"
                            else row["rank"] % 16
                        )
                    trace.append(
                        dict(
                            name=name,
                            cat="route_sync",
                            ph="i",
                            s="t",
                            pid=node,
                            tid=core,
                            ts=(timestamp - origin) * scale,
                            args=detail,
                        )
                    )
                    if event == 1504:
                        begin = next(t for e, _, _, _, t in decoded if e == 1502)
                        span(
                            "route_local_prefetch_completion_upper_bound",
                            core,
                            begin,
                            timestamp,
                            dict(args, timing=timing),
                            "route_sync",
                        )
                # 113/114是一次批次汇总，不是时间窗口；所有正式轮进CSV，trace仍只有最后一轮。
                if event == 113:
                    counters["cq_polls"] += token | route << 16 | fragment << 24
                    counters["cq_snapshot_bytes"] = counters["cq_polls"] * 64
                elif event == 114:
                    counters["wqe_tasks"] += token
                    counters["wqe_tokens"] += route
                    counters["wqe_blocks"] += fragment
                    if row.get("payload_wire_layout") == "field_grouped_v1":
                        counters["rdma_payload_bytes"] += route * 3744 + token * 32
                    else:
                        counters["rdma_payload_bytes"] += route * 3776
                if event == 1543 and row["round"] == last_round:
                    trace.append(
                        dict(
                            name="local_route_ready",
                            cat="route_sync",
                            ph="i",
                            s="t",
                            pid=node,
                            tid=core,
                            ts=(timestamp - origin) * scale,
                            args=dict(args, source_lane=token),
                        )
                    )
                if event in pending:
                    label, begin, source, contribution, piece = pending.pop(event)
                    duration = (timestamp - begin) * scale
                    counters[label] += duration
                    if relay_stage and label in ("prepare", "send_issue", "UB_reuse_wait"):
                        relay_watch_work += duration
                    detail = dict(args, source=source, contribution=contribution)
                    if label in RELAY_WATCH_TIMING:
                        assert relay_stage and 1005 in pending
                        assert pending[1005][1] <= begin <= timestamp
                        if label in RELAY_WATCH_TOP:
                            watch_phases.append((begin, timestamp, label))
                        else:
                            assert 1419 in pending and pending[1419][1] <= begin
                        if event == 1405:
                            counters["watch_scan_count"] += 1
                            detail.update(scan=source, active_count=route)
                        elif event in (1409, 1411, 1413, 1415):
                            detail.update(scan=source, first=contribution, sampled_count=piece)
                            if event == 1411:
                                counters["watch_sampled_flags"] += piece
                            elif event == 1415:
                                detail.update(sampled_count=piece, ready_count=fragment)
                                counters["watch_ready_tokens"] += fragment
                                counters["watch_empty_poll_batches"] += int(fragment == 0)
                        elif event in (1417, 1419):
                            detail.update(first_load_ordinal=source, tokens=contribution)
                    if label in SEND_ISSUE_TIMING:
                        assert (token, route, fragment) == (source, contribution, piece)
                        assert args["role"] in ("local_sender", "relay") and 65 in pending
                        assert pending[65][1] <= begin <= timestamp
                        # 历史逐片提交必须嵌套于八片循环；整槽提交直接位于send_issue内。
                        if label == "send_fragment_address" or event == 1309:
                            assert piece in range(8) and 1305 in pending
                            assert pending[1305][1] <= begin
                        counts = send_details.setdefault((relay_stage, source, contribution), {})
                        counts.setdefault(label, []).append(piece)
                        detail.update(
                            item=source,
                            target_index=contribution,
                            fragment=piece,
                            item_unit="relay_slot" if relay_stage else "local_task",
                        )
                        if label == "send_mte3_issue":
                            detail.update(bytes=4096 if event == 1313 else 512, fragments=8 if event == 1313 else 1)
                    if is_receiver and label == "send_issue":
                        if dense_output:
                            assert 1 <= contribution <= 4
                            detail.pop("source")
                            detail.pop("contribution")
                            detail.update(
                                first_output_ordinal=source,
                                rows=contribution,
                                bytes=contribution * 4096,
                                timing="group tail preparation and planned UB-to-GM command issue",
                            )
                        elif row.get("receiver_output_dma") == "contiguous_group4_v1":
                            assert 1 <= contribution <= 4
                            detail.pop("source")
                            detail.pop("contribution")
                            detail.update(
                                first_local_row=source,
                                rows=contribution,
                                bytes=contribution * 4096,
                                dma_commands=1,
                                timing="group tail preparation and continuous UB-to-GM command issue; not DMA completion",
                            )
                        elif row.get("receiver_output_dma") == "strided_batch_v1":
                            detail.pop("source")
                            detail.pop("contribution")
                            detail.update(
                                first_local_row=source,
                                rows=contribution,
                                bytes=contribution * 3744,
                                dma_commands=1,
                                timing="Scalar issues one strided UB-to-GM batch; not DMA completion",
                            )
                        elif row.get("receiver_output_dma") == "single_token_v1" or row.get("pipeline_timing") in (
                            "consumer_wait_v5",
                            "consumer_wait_v6",
                        ):
                            source_span = row["ep_size"] * row["bs"]
                            detail.update(task=source, source=source % source_span, local_expert=source // source_span)
                            if row.get("receiver_output_dma") == "single_token_v1":
                                detail.update(
                                    bytes=3744,
                                    dma_commands=1,
                                    timing="tail preparation and single-record UB-to-GM command issue; not DMA completion",
                                )
                    if event == 1115:
                        counters["plan_ready_polls"] = token | route << 16 | fragment << 24
                        detail["polls"] = counters["plan_ready_polls"]
                    elif event == 1103:
                        counters["plan_route_bytes"] += token * 32
                        detail["bytes"] = token * 32
                    elif event == 1111:
                        counters["plan_published_records"] = token
                        detail["records"] = token
                    elif event in (1123, 1125):
                        detail["records"] = token
                        if event == 1123:
                            counters["plan_directory_records"] += token
                            counters["plan_nonempty_segments"] += int(token != 0)
                    elif event == 1145:
                        counters["plan_move_count"] = token
                        detail["moves"] = token
                    elif event == 1131:
                        counters["clear_batches"] = token
                        detail["batches"] = token
                    if event in (1315, 1547):
                        assert args["role"] in ("local_sender", "relay")
                        detail.update(stream="Scalar", timing="completion confirmation; final MTE3_S")
                        if last_mte3_issue is not None and row["round"] == last_round:
                            assert last_mte3_issue <= begin <= timestamp
                            for flow_phase, tick in (("s", last_mte3_issue), ("f", timestamp)):
                                trace.append(
                                    dict(
                                        name="last_mte3_issue_to_completion",
                                        cat="pipeline",
                                        ph=flow_phase,
                                        pid=node,
                                        tid=core,
                                        id=f"{node}:{row['round']}:{core}:{event}",
                                        ts=(tick - origin) * scale,
                                        **({"bp": "e"} if flow_phase == "f" else {}),
                                        args=dict(
                                            args,
                                            stage="relay" if relay_stage else "local_sender",
                                            timing="Scalar issue to final MTE3_S confirmation; not DMA execution span",
                                        ),
                                    )
                                )
                        last_mte3_issue = None
                    if label in ROUTE_SYNC_TIMING:
                        detail.update(timing=ROUTE_SYNC_TIMING[label], diagnostic_only=True)
                        if partition == CURRENT_PARTITION:
                            if label == "route_sync":
                                detail["timing"] = (
                                    "receiver: entry to peer route complete in UB; relay: entry to route load issue"
                                    if offloaded
                                    else "receiver: route sync entry to both owned source routes complete in UB; relay: entry to route load issue/dependency submission"
                                )
                            elif label == "route_local_prefetch_issue":
                                detail["timing"] = (
                                    "Scalar submits one local-server source route copy for this receiver lane"
                                )
                            elif label == "route_remote_load":
                                detail["timing"] = (
                                    "receiver: load one remote source from the holding card in this four-card group and confirm both source routes complete"
                                    if row.get("route_distribution") == "replicate4"
                                    else "receiver: load one remote source from the source-indexed slot on this card and confirm both source routes complete"
                                    if row.get("route_distribution") == "replicate16"
                                    else "receiver: load one same-lane remote source via local IPC and confirm both source routes complete"
                                )
                        if label == "route_remote_load" and offloaded and args["role"] == "receiver":
                            detail["timing"] = (
                                "receiver: load the peer source from this card and confirm completion"
                                if row.get("route_distribution") == "replicate16"
                                else "receiver: load the peer source from the holding card and confirm completion"
                            )
                        if label == "route_remote_load" and (
                            relay_stage
                            or (row.get("payload_distribution") == "rank_group_8" and args["role"] == "local_sender")
                        ):
                            label = "route_relay_load_issue"
                            detail["timing"] = "Scalar issues the route load into UB and sets up the vector dependency"
                    if label in RECEIVER_SYNC_TIMING:
                        detail.update(timing=RECEIVER_SYNC_TIMING[label], diagnostic_only=True)
                        if dense_output and label == "receiver_info_sync":
                            detail["timing"] = (
                                "publish the source count, build the source directory and wait for global offsets"
                                if global_output
                                else "publish this source count and obtain its segment prefix and output base"
                            )
                        elif dense_output and label == "receiver_prefix_publish":
                            detail["timing"] = (
                                "AIV40 writes this server group’s source-rank prefixes"
                                if global_output
                                else "AIV40 publishes segment boundaries and prefixes, then the segment epoch"
                            )
                        elif dense_output and label == "receiver_segment_publish":
                            detail["timing"] = "AIV40 writes the 96-byte output descriptor during planning"
                        elif (
                            label == "receiver_info_sync"
                            and row.get("receiver_schedule") == "prefetch_batch_before_counts_v1"
                        ):
                            detail["timing"] = (
                                "after first-batch token load and tail preparation issue: preceding ready wait and count read/sum only; excludes earlier count publication; not pure DMA time"
                            )
                    span(label, core, begin, timestamp, detail)
                    if label in ("submit_window", "send_issue"):
                        sends += 1
                    if label == "planning" and (is_receiver or relay_stage):
                        tasks = token
                    if event == 1547:
                        relay_stage = True
                if event == 12 and args["role"] == "local_sender":
                    # 本地发送规划使用LocalPlanBegin；PlanBegin表示已进入中转规划。
                    relay_stage = True
                if event in PAIRS:
                    finish, label = PAIRS[event]
                    assert finish not in pending
                    pending[finish] = (label, timestamp, token, route, fragment)
            assert not pending, f"unclosed stage: {pending}"
            if watch_phases:
                watches = [timestamp for event, _, _, _, timestamp in decoded if event == 1004]
                ends = [timestamp for event, _, _, _, timestamp in decoded if event == 1005]
                assert len(watches) == len(ends) == 1
                cursor = watches[0]
                # 只取互不重叠的顶层区间；prepare/send等子窗口不重复累加到watch成本。
                for begin, end, _ in sorted(watch_phases):
                    assert cursor <= begin <= end <= ends[0], "overlapping/out-of-watch relay stages"
                    if begin > cursor:
                        span("watch_loop_control", core, cursor, begin, dict(args, derived=True))
                        counters["watch_loop_control"] += (begin - cursor) * scale
                    counters["watch_detail_covered"] += (end - begin) * scale
                    cursor = end
                if cursor < ends[0]:
                    span("watch_loop_control", core, cursor, ends[0], dict(args, derived=True))
                    counters["watch_loop_control"] += (ends[0] - cursor) * scale
                assert (
                    abs(counters["watch_detail_covered"] + counters["watch_loop_control"] - counters["watch_window"])
                    < 1e-6
                )
            for counts in send_details.values():
                if "send_descriptor_read" not in counts:
                    continue  # 地址表交接或目录级流水依赖，不代表一项专家搬运。
                assert len(counts["send_descriptor_read"]) == 1
                if "send_fragment_loop" in counts:
                    assert len(counts["send_fragment_loop"]) == 1
                    assert (
                        sorted(counts["send_fragment_address"]) == sorted(counts["send_mte3_issue"]) == list(range(8))
                    )
                else:
                    assert counts["send_mte3_issue"] == [0] and "send_fragment_address" not in counts
            # 父目录窗口包含读取与行号修正；只对叶子窗口求和，余量包含打点及阶段间控制。
            plan_parts = sum(counters[label] for _, label in PLAN_PAIRS.values() if label != "plan_directory_exchange")
            counters["plan_unattributed"] = max(0.0, counters["planning"] - plan_parts)
            if counters["plan_ready_polls"]:
                assert plan_parts <= counters["planning"] + 1e-6
                assert sum(counters[label] for _, label in CLEAR_PAIRS.values()) <= counters["flag_clear"] + 1e-6
            if role(core, partition) == "local_sender" and "points" in record:
                begin, end = record["points"][:2]
                counters["route_read"] = (end - begin) * scale
                span("route_read", core, begin, end, args)
            # 接收者槽复用等待使用累计计数器，避免每token额外两条事件挤占UB。
            if is_receiver:
                counters["UB_reuse_wait"] += record["ticks"][6] * scale
                counters["receiver_tail_prepare"] = record["ticks"][9] * scale
                counters["receiver_tail_wait"] = record["ticks"][11] * scale
                counters["receiver_output_issue"] = record["ticks"][5] * scale
            else:
                counters["receiver_tail_prepare"] = 0.0
                counters["receiver_tail_wait"] = 0.0
                counters["receiver_output_issue"] = 0.0
            counters.update(dict.fromkeys(RECEIVER_METRICS, 0))
            receiver_instrumented = is_receiver and row.get("pipeline_timing") in (
                "consumer_wait_v3",
                "consumer_wait_v4",
                "consumer_wait_v5",
                "consumer_wait_v6",
            )
            if receiver_instrumented:
                metrics, receiver_spans, last_output = receiver_pipeline(
                    decoded,
                    record,
                    scale,
                    row["ep_size"] * row["bs"]
                    if row.get("pipeline_timing") in ("consumer_wait_v5", "consumer_wait_v6")
                    else None,
                    drain_events=(1544, 1545) if offloaded else (38, 39),
                )
                counters.update(metrics)
                for name, begin, end, detail in receiver_spans:
                    span(name, core, begin, end, dict(args, **detail), "receiver_pipeline")
                if last_output is not None and row["round"] == last_round:
                    if offloaded:
                        # 历史记录逐 token 写入 1140，当前记录每核只写首次就绪。
                        first_ready = min(timestamp for event, _, _, _, timestamp in decoded if event == 1140)
                        trace.append(
                            dict(
                                name="first_receiver_payload_ready",
                                cat="receiver_pipeline",
                                ph="i",
                                s="t",
                                pid=node,
                                tid=core,
                                ts=(first_ready - origin) * scale,
                                args=args,
                            )
                        )
                    trace.append(
                        {
                            "name": "last_output_issue",
                            "cat": "receiver_pipeline",
                            "ph": "i",
                            "s": "t",
                            "pid": node,
                            "tid": core,
                            "ts": (last_output - origin) * scale,
                            "args": dict(
                                args,
                                payloads=metrics["receiver_payload_count"],
                                from_watch_us=metrics["receiver_last_output_from_watch_us"],
                                from_core_us=metrics["receiver_last_output_from_core_us"],
                                timing="Scalar all-outputs-issued; not DMA completion",
                            ),
                        }
                    )
            counters["wqe_build_total"] = counters["wqe_metadata"] + counters["wqe_encode"]
            publish = counters["sq_stop_publish"] + counters["sq_body_publish"] + counters["doorbell"]
            counters["submit_prepare"] = max(0.0, counters["submit_window"] - publish - counters["qp_backpressure"])
            if relay_stage:
                counters["watch_poll_and_control"] = max(0.0, counters["watch_window"] - relay_watch_work)
            elif is_receiver:
                counters["watch_poll_and_control"] = max(
                    0.0,
                    counters["watch_window"] - counters["prepare"] - counters["send_issue"] - counters["UB_reuse_wait"],
                )
            else:
                counters["watch_poll_and_control"] = 0.0
            if not no_stats:
                summary.append(
                    dict(
                        round=row["round"],
                        core=core,
                        role=role(core, partition),
                        relay_watch_detail_enabled=row.get("relay_watch_detail_enabled", True),
                        core_us=(record["end"] - record["start"]) * scale,
                        prepare_us=counters["route_read"]
                        + counters["planning"]
                        + counters["prepare"]
                        + counters["submit_prepare"]
                        + counters["receiver_tail_prepare"],
                        send_us=publish
                        + counters["send_completion_wait"]
                        + counters["local_sender_completion_wait"]
                        + counters["qp_backpressure"]
                        + (
                            counters["receiver_output_issue"] + counters["receiver_tail_wait"]
                            if is_receiver and not receiver_instrumented
                            else counters["send_issue"]
                        ),
                        send_batches=sends,
                        **(
                            {"planned_tasks": tasks}
                            if row.get("pipeline_timing") in ("consumer_wait_v5", "consumer_wait_v6")
                            else {"planned_source_groups": tasks}
                        ),
                        **counters,
                    )
                )
    (directory / "dispatch.last.trace.json").write_text(
        json.dumps(
            {
                "traceEvents": trace,
                "displayTimeUnit": "us",
                "metadata": {
                    "round": last_round,
                    "warmup_excluded": True,
                    "role_partition": partition,
                    "pipeline_timing": rows[0].get("pipeline_timing", "legacy_completion"),
                    "issue_windows": sorted(ISSUE_WINDOWS)
                    if rows[0].get("pipeline_timing")
                    in (
                        "consumer_wait_v1",
                        "consumer_wait_v2",
                        "consumer_wait_v3",
                        "consumer_wait_v4",
                        "consumer_wait_v5",
                        "consumer_wait_v6",
                    )
                    else [],
                    "receiver_cost_accounting": receiver_cost_accounting,
                    "send_issue_detail": "nested diagnostic windows; Scalar issue except explicit address-table wait; no duplicate cost accounting",
                    "send_issue_detail_version": 2,
                    "relay_watch_detail_version": 1,
                    "route_sync_detail_version": (
                        4
                        if rows[0].get("route_distribution") == "replicate4"
                        else 3
                        if rows[0].get("route_distribution") == "replicate16"
                        else 2
                        if partition == CURRENT_PARTITION
                        else 1
                    ),
                    "route_distribution": rows[0].get("route_distribution", "same_lane"),
                    "route_sync_timing": "Scalar observations; local prefetch completion is an upper bound including first flag readback; per-rank clocks only; nested windows must not be added",
                    "relay_watch_detail_rounds": [
                        row["round"] for row in rows if row.get("relay_watch_detail_enabled", True)
                    ],
                    "relay_watch_detail": "top-level stages plus derived loop-control gaps partition watch_window; nested children are diagnostic only; times observed on Scalar",
                    "receiver_source_ownership": "rank i and rank i+16 per receiver i"
                    if partition == CURRENT_PARTITION
                    else "output row partition",
                    "receiver_task_unit": "source_token,target_expert"
                    if rows[0].get("pipeline_timing") in ("consumer_wait_v5", "consumer_wait_v6")
                    else "source_token",
                    **(
                        {
                            "receiver_output_dma": rows[0]["receiver_output_dma"],
                            "output_layout": rows[0]["output_layout"],
                            "receiver_output_order": (
                                "16 independent segments; ready batches append within each segment; expert order not required"
                                if rows[0].get("output_layout")
                                in (
                                    "receiver_segments_v1",
                                    "receiver_segments_weights_v2",
                                    "receiver_source_segments_v3",
                                )
                                else "core-major; ready batches append within each core; expert order not required"
                            ),
                        }
                        if rows[0].get("receiver_output_dma")
                        in ("strided_batch_v1", "single_token_v1", "contiguous_group4_v1")
                        else {}
                    ),
                    **(
                        {
                            "receiver_schedule": "offloaded_local_source_v1",
                            "output_segments": 32,
                            "output_segment_index": "global source rank",
                            "local_route_fragment_layout": "480 bytes of route data and 32 bytes of epoch",
                        }
                        if rows[0].get("receiver_schedule") == "offloaded_local_source_v1"
                        else {}
                    ),
                    **(
                        {
                            "receiver_schedule": "dense_server_segments_v1",
                            "output_segments": 2,
                            "output_segment_index": "local server then peer server",
                            "output_layout": rows[0]["output_layout"],
                            "receiver_output_dma": rows[0]["receiver_output_dma"],
                            "receiver_output_order": "expert, source rank, source token, TopK slot within each segment",
                            "receiver_segment_publish_timing": "AIV40 writes segment boundaries and expert prefixes before payload drain",
                        }
                        if rows[0].get("receiver_schedule") == "dense_server_segments_v1"
                        else {}
                    ),
                    **(
                        {
                            "receiver_schedule": "dense_global_prefix_v1",
                            "output_segments": 1,
                            "output_layout": rows[0]["output_layout"],
                            "receiver_output_dma": rows[0]["receiver_output_dma"],
                            "receiver_output_order": "expert, global source rank, source token, TopK slot",
                            "receiver_segment_publish_timing": "AIV40 merges server prefixes and writes global expert boundaries before payload drain",
                        }
                        if rows[0].get("receiver_schedule") == "dense_global_prefix_v1"
                        else {}
                    ),
                    **(
                        {
                            "receiver_schedule": "independent_segments_v1",
                            "receiver_ub_reuse": rows[0].get("receiver_ub_reuse", "batch_completion_v1"),
                            "receiver_planning_timing": "owned two-source count, local task directory and pending-state initialization; no inter-receiver synchronization",
                            "receiver_watch_timing": "pending-token scan through all output issues; starts after planning",
                            "receiver_send_issue_timing": (
                                "tail preparation and single-record output command issue; not DMA completion"
                                if rows[0].get("receiver_output_dma") == "single_token_v1"
                                else "group tail preparation and continuous output command issue; not DMA completion"
                                if rows[0].get("receiver_output_dma") == "contiguous_group4_v1"
                                else "output DMA issue only"
                            ),
                            "receiver_segment_publish_timing": "descriptor write after this receiver output drain; no peer-count dependency",
                        }
                        if rows[0].get("receiver_schedule") == "independent_segments_v1"
                        else {}
                    ),
                    **(
                        {
                            "receiver_schedule": rows[0]["receiver_schedule"],
                            "receiver_ub_reuse": rows[0].get("receiver_ub_reuse", "batch_completion_v1"),
                            "receiver_planning_timing": "local count/relative directory, first ready batch load and tail preparation issue, then preceding-count synchronization; empty receivers skip prefetch",
                            "receiver_watch_timing": "pending-token scan through all output issues; overlaps planning during first-batch prefetch and count synchronization; do not add these windows",
                            "receiver_send_issue_timing": "output DMA issue only; token load dependency and tail preparation are issued earlier",
                        }
                        if rows[0].get("receiver_schedule") == "prefetch_batch_before_counts_v1"
                        else {}
                    ),
                },
            },
            separators=(",", ":"),
        )
    )
    if no_stats:
        # 末轮trace成功写入后清理旧导出，防止将历史统计或平均图误认为本次产物。
        for name in (
            "cores.csv",
            "rounds.csv",
            "summary.json",
            "average.cores.csv",
            "average.summary.json",
            "dispatch.average.trace.json",
            "dispatch.trace.json",
        ):
            (directory / name).unlink(missing_ok=True)
        return dict(
            node=node,
            logical_rank=rows[0]["rank"],
            warmup=10,
            measured=len(measured),
            all_rounds_verified=True,
            business_core_tracks=56,
            trace_round=last_round,
            statistics_enabled=False,
        )
    for name, records in [("cores.csv", summary), ("rounds.csv", round_summary)]:
        with (directory / name).open("w", newline="") as output:
            writer = csv.DictWriter(output, fieldnames=list(records[0]))
            writer.writeheader()
            writer.writerows(records)
    result = {
        "node": node,
        "role_partition": partition,
        "logical_rank": rows[0]["rank"],
        "warmup": 10,
        "measured": len(measured),
        "pipeline_timing": rows[0].get("pipeline_timing", "legacy_completion"),
        "receiver_cost_accounting": receiver_cost_accounting,
        "all_rounds_verified": True,
        "business_core_tracks": 56,
        "barrier_excluded": True,
        "tick_hz": rows[0]["tick_hz"],
        "dispatch_core_envelope_median_us": statistics.median(r["dispatch_core_envelope_us"] for r in round_summary),
        "dispatch_kernel_median_us": statistics.median(r["dispatch_kernel_us"] for r in round_summary),
        "barrier_median_us": statistics.median(r["barrier_us"] for r in round_summary),
        "clock": "rank-native; do not subtract timestamps across ranks",
        "operator_timing": "per-core entry to required cleanup completion; trace export and flag audit excluded",
    }
    (directory / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    if not last_only:
        export_average(directory, summary, round_summary, measured)
    else:
        # 最后一轮图成功后才移除本目录旧平均图；正式轮CSV和原始采集证据保留。
        average = directory / "dispatch.average.trace.json"
        if average.exists():
            average.unlink()
    # 新图导出成功后移除旧版逐轮图；原始输入、事件和CSV仍保留。
    legacy = directory / "dispatch.trace.json"
    if legacy.exists():
        legacy.unlink()
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--last-only", action="store_true", help="兼容参数：本发布目录命令行始终仅导出最后一轮trace")
    parser.add_argument("--no-stats", action="store_true", help="仅生成末轮trace，不计算统计或导出统计文件")
    args = parser.parse_args()
    print(json.dumps(export(args.directory, last_only=True, no_stats=args.no_stats)))
