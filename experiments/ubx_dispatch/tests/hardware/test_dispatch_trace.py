"""覆盖历史 trace、机内发送核切换中转的 trace 和 replicate4 验收回执。"""

import csv
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
from export_dispatch_trace import export, RELAY_WATCH_TOP
from run_dispatch_node import verify_rank


class DispatchTraceTest(unittest.TestCase):
    def fixture(
        self,
        path,
        overflow=False,
        planning_detail=False,
        wqe_detail=False,
        send_issue_detail=False,
        send_issue_bytes=512,
        slot_pipeline=False,
        relay_watch_detail=False,
        last_watch_only=False,
        route_sync_detail=False,
        paired_sources=False,
        tail_chain=False,
        count_publish=False,
        independent_segments=False,
        measured=50,
    ):
        remote_end, relay_begin, receiver_begin = (16, 24, 40) if paired_sources else (12, 20, 36)
        rows = []
        raw = bytearray()
        total = 10 + measured
        for r in range(total):
            cores = []
            for core in range(56):
                start = 10000 * r + core
                events = [
                    (10, start + 1),
                    (11, start + 11),
                    (12, start + 12),
                    (13, start + 22),
                    (32, start + 23),
                    (33, start + 33),
                    (64, start + 34),
                    (65, start + 44),
                    (38, start + 45),
                    (39, start + 55),
                ]
                if core < remote_end:
                    events = events[:6] + [
                        (34, start + 34),
                        (115, start + 35),
                        (116, start + 43),
                        (100, start + 43),
                        (103, start + 44),
                        (105, start + 46),
                        (106, start + 66),
                        (107, start + 76),
                        (108, start + 77),
                        (109, start + 79),
                        (35, start + 80),
                        (38, start + 81),
                        (110, start + 82),
                        (111, start + 87),
                        (113 | 3 << 16, start + 87),
                        (112, start + 90),
                        (114 | 4 << 16 | 8 << 32 | 16 << 40, start + 90),
                        (39, start + 91),
                    ]
                    if wqe_detail:
                        # 不改变父窗口，额外子窗口不能在prepare/send中重复计费。
                        stages = [
                            (1230, 13),
                            (1231, 15),
                            (1232, 19),
                            (1233, 21),
                            (1200, 36),
                            (1201, 37),
                            (1202, 37),
                            (1203, 38),
                            (1204, 38),
                            (1205, 40),
                            (1206, 40),
                            (1207, 42),
                            (1208, 47),
                            (1209, 49),
                            (1210, 49),
                            (1211, 51),
                            (1212, 51),
                            (1213, 59),
                            (1214, 59),
                            (1215, 65),
                            (1224, 67),
                            (1225, 72),
                            (1226, 72),
                            (1227, 75),
                        ]
                        events += [(event, start + tick) for event, tick in stages]
                        events.sort(key=lambda item: item[1])
                if planning_detail and core >= receiver_begin:
                    # 两个目录读取子窗口及一个行号修正窗口嵌入同一父窗口，检验统计不重复累计。
                    stages = [
                        (12, 12),
                        (1100, 13),
                        (1101, 15),
                        (1102, 15),
                        (1103 | 6 << 16, 16),
                        (1102 | 6 << 16, 16),
                        (1103 | 2 << 16, 17),
                        (1104, 17),
                        (1105, 19),
                        (1106, 19),
                        (1107, 21),
                        (1108, 21),
                        (1109, 23),
                        (1110, 23),
                        (1111 | 5 << 16, 25),
                        (1112, 25),
                        (1113, 27),
                        (1114, 27),
                        (1115 | 0x3456 << 16 | 0x12 << 32 | 1 << 40, 30),
                        (1116, 30),
                        (1117, 32),
                        (1118, 32),
                        (1119, 34),
                        (1120, 34),
                        (1144, 34),
                        (1145 | 2 << 16, 34),
                        (1122, 34),
                        (1123 | 3 << 16, 37),
                        (1124, 37),
                        (1125 | 3 << 16, 40),
                        (1122, 40),
                        (1123 | 2 << 16, 43),
                        (1121, 44),
                        (1126, 44),
                        (1127, 46),
                        (13, 47),
                        (50, 60),
                        (1128, 61),
                        (1129, 64),
                        (1130, 64),
                        (1131 | 3 << 16, 66),
                        (1132, 66),
                        (1133, 69),
                        (51, 70),
                    ]
                    events = [(event, start + tick) for event, tick in stages]
                if send_issue_detail and remote_end <= core < receiver_begin:
                    # 两种提交粒度均嵌入send_issue；local等待地址表，relay仅下发流水依赖。
                    item, target = (7, 0) if core < relay_begin else (17, 3)
                    packed = item << 16 | target << 32
                    dependency = 1300 if core < relay_begin else 1302
                    events = events[:6] + [
                        (64, start + 34),
                        (dependency | packed, start + 35),
                        (dependency + 1 | packed, start + 37),
                        (1310 | packed, start + 38),
                        (1311 | packed, start + 40),
                    ]
                    if send_issue_bytes == 4096:
                        events += [(1312 | packed, start + 41), (1313 | packed, start + 44)]
                        if slot_pipeline:
                            second = item << 16 | (target + 1) << 32
                            events += [
                                (1310 | second, start + 46),
                                (1311 | second, start + 48),
                                (1312 | second, start + 50),
                                (1313 | second, start + 53),
                            ]
                    else:
                        events += [(1304 | packed, start + 41)]
                        for fragment in range(8):
                            fields = packed | fragment << 40
                            tick = start + 42 + fragment * 5
                            events += [
                                (1306 | fields, tick),
                                (1307 | fields, tick + 1),
                                (1308 | fields, tick + 1),
                                (1309 | fields, tick + 4),
                            ]
                        events += [(1305 | packed, start + 83)]
                    events += [(65, start + 85), (38, start + 86), (39, start + 95)]
                if slot_pipeline and remote_end <= core < receiver_begin:
                    events = [
                        ((packed & ~0xFFFF) | {38: 1314, 39: 1315}.get(packed & 0xFFFF, packed & 0xFFFF), tick)
                        for packed, tick in events
                    ]
                if relay_watch_detail and relay_begin <= core < receiver_begin:
                    # 两轮扫描：首轮无就绪项，次轮搬入和转发一项；35号核为空任务。
                    stages = [(1004, 23), (1400, 24), (1401, 25)]
                    if core != receiver_begin - 1:
                        for scan, shift, ready in ((1, 0, 0), (2, 19, 1)):
                            scan_field = scan << 16
                            stages += [
                                (1402 | scan_field, 26 + shift),
                                (1403 | scan_field, 27 + shift),
                                (1404 | scan_field, 28 + shift),
                                (1405 | scan_field | 1 << 32, 29 + shift),
                            ]
                            if scan == 1:
                                stages += [(1406, 30), (1407, 31)]
                            for begin, tick in ((1408, 32), (1410, 34), (1412, 36), (1414, 38)):
                                sampled = scan_field | 1 << 40
                                end_fields = scan_field | ready << 40 if begin == 1414 else sampled
                                stages += [(begin | sampled, tick + shift), (begin + 1 | end_fields, tick + 1 + shift)]
                        stages += [
                            (1416 | 1 << 32, 59),
                            (1002, 60),
                            (1003, 61),
                            (62, 62),
                            (63, 64),
                            (1417 | 1 << 32, 66),
                            (1418 | 1 << 32, 67),
                            (1420, 68),
                            (1421, 69),
                            (1422, 70),
                            (1423, 71),
                            (32, 72),
                            (33, 74),
                            (64 | 1 << 32, 75),
                            (1302 | 1 << 32, 76),
                            (1303 | 1 << 32, 77),
                            (1310, 78),
                            (1311, 79),
                            (1312, 80),
                            (1313, 82),
                            (65 | 1 << 32, 84),
                            (1424, 85),
                            (1425, 86),
                            (1419 | 1 << 32, 87),
                            (1005, 89),
                            (1314, 90),
                            (1315, 95),
                        ]
                    else:
                        stages += [(1005, 26), (1314, 27), (1315, 29)]
                    events = events[:4] + [(event, start + tick) for event, tick in stages]
                # 路由同步在规划前完成；模拟末轮的完成上界、外部Flag观察和通知汇合。
                if route_sync_detail and r == total - 1 and core >= relay_begin:
                    stages = [(1500, 0), (1516, 8), (1517, 10), (1501, 11)]
                    if core < receiver_begin:
                        stages += [(1506, 3), (1507, 5), (1508, 5)]
                        if core == relay_begin:
                            stages += [(1518, 1), (1519, 2)]
                    else:
                        stages += [(1502, 1), (1503, 2), (1504, 4)]
                        if independent_segments:
                            stages += [(1530, 96), (1531, 97)]
                        elif paired_sources:
                            stages += [(1520, 16), (1521, 21)]
                            if count_publish:
                                stages += [(1526, 16), (1527, 18)]
                                if core > receiver_begin:
                                    stages += [(1528, 19), (1529, 20)]
                            elif tail_chain:
                                stages += [(1524, 18), (1525, 20)]
                            elif core == receiver_begin:
                                stages += [(1522, 18), (1523, 20)]
                        if not paired_sources:
                            stages += [(1512, 7 if core < receiver_begin + 16 else 3), (1513, 8), (1514, 8)]
                        if core < receiver_begin + 16:
                            lane = (core - receiver_begin) << 16
                            stages += [(1506, 3), (1507, 5), (1508 | lane, 5)]
                            if not paired_sources:
                                stages += [(1510, 6), (1511, 7)]
                    events += [(event, start + tick) for event, tick in stages]
                    events.sort(key=lambda item: item[1])
                offset = len(raw)
                if last_watch_only and r != total - 1:
                    events = [(event, tick) for event, tick in events if not 1400 <= event & 0xFFFF <= 1425]
                for event in events:
                    raw.extend(struct.pack("<QQ", *event))
                cores.append(
                    {
                        "core": core,
                        "event_offset": offset,
                        "profile": {
                            "start": start,
                            "end": start + 100,
                            "status": 0,
                            "count": len(events),
                            "dropped": int(overflow),
                            "ticks": [0] * 14,
                        },
                    }
                )
            rows.append(
                {
                    "node": 0,
                    "rank": 0,
                    "round": r,
                    "warmup": r < 10,
                    "verified": True,
                    "flags_zero_verified": True,
                    "tick_hz": 1000000000,
                    "rows": 100,
                    "dispatch_kernel_us": 0.18,
                    "barrier": [10000 * r + 200, 10000 * r + 1200],
                    "cores": cores,
                }
            )
            if planning_detail or send_issue_detail or relay_watch_detail or route_sync_detail:
                rows[-1]["role_partition"] = [16, 8, 16, 16] if paired_sources else [12, 8, 16, 20]
            if independent_segments:
                rows[-1].update(
                    receiver_schedule="independent_segments_v1",
                    receiver_output_dma="strided_batch_v1",
                    receiver_ub_reuse="batch_completion_v1",
                    output_layout="receiver_segments_v1",
                )
            if last_watch_only:
                rows[-1]["relay_watch_detail_enabled"] = r == total - 1
            if route_sync_detail:
                rows[-1]["route_sync_detail_enabled"] = r == total - 1
        (path / "events.bin").write_bytes(raw)
        (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))

    def test_independent_segments_per_slot_output_metadata(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, independent_segments=True)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                row.update(receiver_output_dma="single_token_v1", receiver_ub_reuse="per_slot_v1", ep_size=32, bs=32)
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, no_stats=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["receiver_ub_reuse"], "per_slot_v1")
            self.assertEqual(trace["metadata"]["receiver_output_dma"], "single_token_v1")
            self.assertEqual(trace["metadata"]["output_layout"], "receiver_segments_v1")
            issues = [
                e for e in trace["traceEvents"] if e.get("ph") == "X" and e["name"] == "send_issue" and e["tid"] >= 40
            ]
            self.assertTrue(issues)
            for e in issues:
                self.assertEqual(e["args"]["bytes"], 3744)
                self.assertEqual(e["args"]["dma_commands"], 1)
                self.assertIn("task", e["args"])
                self.assertNotIn("first_local_row", e["args"])
                self.assertNotIn("rows", e["args"])

    def test_group4_output_metadata_keeps_short_batch_bytes(self):
        # 同一历史事件样本改为新DMA布局，验证短批按真实行数输出，不冒充四行。
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, independent_segments=True)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                row.update(
                    receiver_output_dma="contiguous_group4_v1",
                    receiver_ub_reuse="group4_completion_v1",
                    output_layout="receiver_segments_weights_v2",
                    output_row_bytes=4096,
                )
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            raw = bytearray((path / "events.bin").read_bytes())
            for row in rows:
                for item in row["cores"][40:]:
                    for index in range(item["profile"]["count"]):
                        offset = item["event_offset"] + index * 16
                        (packed,) = struct.unpack_from("<Q", raw, offset)
                        if packed & 0xFFFF in (64, 65):
                            struct.pack_into("<Q", raw, offset, (packed & ~(255 << 32)) | 3 << 32)
            (path / "events.bin").write_bytes(raw)
            export(path, no_stats=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["receiver_output_dma"], "contiguous_group4_v1")
            self.assertEqual(trace["metadata"]["output_layout"], "receiver_segments_weights_v2")
            issues = [
                e for e in trace["traceEvents"] if e.get("ph") == "X" and e["name"] == "send_issue" and e["tid"] >= 40
            ]
            self.assertTrue(issues)
            for event in issues:
                self.assertEqual(event["args"]["bytes"], event["args"]["rows"] * 4096)
                self.assertIn(event["args"]["rows"], range(1, 5))
                self.assertEqual(event["args"]["dma_commands"], 1)
                self.assertIn("first_local_row", event["args"])

    def test_independent_segments_have_output_publication_without_count_sync(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, independent_segments=True)
            export(path, no_stats=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["output_layout"], "receiver_segments_v1")
            self.assertIn("no inter-receiver synchronization", trace["metadata"]["receiver_planning_timing"])
            spans = [e for e in trace["traceEvents"] if e.get("ph") == "X"]
            publishes = [e for e in spans if e["name"] == "receiver_segment_publish"]
            self.assertEqual({e["tid"] for e in publishes}, set(range(40, 56)))
            self.assertTrue(all("output drain" in e["args"]["timing"] for e in publishes))
            self.assertFalse(
                [
                    e
                    for e in spans
                    if e["name"]
                    in {"receiver_info_sync", "receiver_count_publish", "receiver_count_read", "plan_ready_wait"}
                ]
            )

    def test_thirty_profiled_rounds_keep_last_trace_and_formal_statistics(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, independent_segments=True, measured=30)
            result = export(path)
            self.assertEqual(result["measured"], 30)
            average = json.loads((path / "average.summary.json").read_text())
            self.assertEqual(average["samples"], 30)
            with (path / "rounds.csv").open() as source:
                self.assertEqual([int(row["round"]) for row in csv.DictReader(source)], list(range(10, 40)))
            result = export(path, no_stats=True)
            self.assertEqual((result["measured"], result["trace_round"]), (30, 39))
            self.assertEqual([p.name for p in path.glob("*.trace.json")], ["dispatch.last.trace.json"])
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            spans = [e for e in trace["traceEvents"] if e.get("ph") == "X"]
            self.assertEqual({e["args"]["round"] for e in spans}, {39})
            self.assertEqual({e["tid"] for e in spans if e["name"] == "receiver_segment_publish"}, set(range(40, 56)))

    def test_independent_count_publication_and_read_are_decoded(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, count_publish=True)
            export(path, no_stats=True)
            events = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            publishes = [e for e in events if e["name"] == "receiver_count_publish"]
            reads = [e for e in events if e["name"] == "receiver_count_read"]
            self.assertEqual({e["tid"] for e in publishes}, set(range(40, 56)))
            self.assertEqual({e["tid"] for e in reads}, set(range(41, 56)))
            self.assertTrue(all(e["args"]["diagnostic_only"] for e in publishes + reads))
            self.assertFalse([e for e in events if e["name"] in {"receiver_tail_publish", "receiver_prefix_publish"}])
            self.assertFalse(list(path.glob("*.csv")))

    def test_tail_chain_publication_is_separate_from_legacy_prefixes(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, tail_chain=True)
            export(path, no_stats=True)
            events = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            tails = [e for e in events if e["name"] == "receiver_tail_publish"]
            self.assertEqual({e["tid"] for e in tails}, set(range(40, 56)))
            self.assertTrue(all(e["args"]["diagnostic_only"] for e in tails))
            self.assertTrue(all("excludes payload" in e["args"]["timing"] for e in tails))
            self.assertFalse([e for e in events if e["name"] == "receiver_prefix_publish"])
            self.assertFalse(list(path.glob("*.csv")))

    def test_prefetch_schedule_has_distinct_timing_boundaries(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True, count_publish=True)
            records = path / "rounds.jsonl"
            rows = [json.loads(line) for line in records.read_text().splitlines()]
            for row in rows:
                row["receiver_schedule"] = "prefetch_batch_before_counts_v1"
                row["receiver_ub_reuse"] = "per_slot_v1"
            records.write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, no_stats=True)
            data = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(data["metadata"]["receiver_schedule"], "prefetch_batch_before_counts_v1")
            self.assertEqual(data["metadata"]["receiver_ub_reuse"], "per_slot_v1")
            sync = [e for e in data["traceEvents"] if e["name"] == "receiver_info_sync"]
            self.assertEqual(len(sync), 16)
            self.assertTrue(all("excludes earlier count publication" in e["args"]["timing"] for e in sync))
            self.assertIn("first ready batch", data["metadata"]["receiver_planning_timing"])
            self.assertIn("overlaps planning", data["metadata"]["receiver_watch_timing"])

    def test_strided_output_batch_is_not_decoded_as_one_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, paired_sources=True, route_sync_detail=True)
            records = path / "rounds.jsonl"
            rows = [json.loads(line) for line in records.read_text().splitlines()]
            raw = bytearray((path / "events.bin").read_bytes())
            for row in rows:
                row.update(receiver_output_dma="strided_batch_v1", output_layout="receiver_core_major_v2")
                for core in row["cores"][40:]:
                    for i in range(core["profile"]["count"]):
                        offset = core["event_offset"] + i * 16
                        (packed,) = struct.unpack_from("<Q", raw, offset)
                        if packed & 0xFFFF in (64, 65):
                            struct.pack_into("<Q", raw, offset, packed | 2 << 32)
            records.write_text("".join(json.dumps(row) + "\n" for row in rows))
            (path / "events.bin").write_bytes(raw)
            export(path, no_stats=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["receiver_output_dma"], "strided_batch_v1")
            batches = [e for e in trace["traceEvents"] if e["name"] == "send_issue" and e["tid"] >= 40]
            self.assertEqual(len(batches), 16)
            for batch in batches:
                self.assertEqual(
                    (batch["args"]["first_local_row"], batch["args"]["rows"], batch["args"]["bytes"]), (0, 2, 7488)
                )
                self.assertEqual(batch["args"]["dma_commands"], 1)
                self.assertNotIn("source", batch["args"])
                self.assertNotIn("task", batch["args"])

    def test_paired_source_roles_and_route_observations(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True, paired_sources=True)
            export(path, no_stats=True)
            data = json.loads((path / "dispatch.last.trace.json").read_text())
            events = data["traceEvents"]
            self.assertEqual(data["metadata"]["role_partition"], [16, 8, 16, 16])
            self.assertEqual(data["metadata"]["route_sync_detail_version"], 2)
            self.assertEqual({e["tid"] for e in events if e["name"] == "receiver_info_sync"}, set(range(40, 56)))
            self.assertEqual({e["tid"] for e in events if e["name"] == "receiver_prefix_publish"}, {40})
            self.assertTrue(all(e["args"]["diagnostic_only"] for e in events if e["name"] == "receiver_info_sync"))
            self.assertEqual({e["tid"] for e in events if e["name"] == "route_sync"}, set(range(24, 56)))
            receivers = [e for e in events if e["name"] == "route_remote_load"]
            self.assertEqual({e["tid"] for e in receivers}, set(range(40, 56)))
            self.assertTrue(all("one same-lane" in e["args"]["timing"] for e in receivers))
            self.assertFalse(
                [
                    e
                    for e in events
                    if e["name"] in ("route_notify_wait", "route_notify_publish", "route_all_peers_ready")
                ]
            )
            observed = [e for e in events if e["name"] == "route_peer_flag_observed"]
            self.assertEqual({e["tid"] for e in observed}, set(range(24, 56)))
            self.assertEqual([e["args"]["peer_lane"] for e in observed if e["tid"] >= 40], list(range(16)))

    def test_route_sync_observation_times_without_statistics(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, route_sync_detail=True)
            result = export(path, no_stats=True)
            self.assertFalse(result["statistics_enabled"])
            data = json.loads((path / "dispatch.last.trace.json").read_text())
            events = data["traceEvents"]

            def named(name):
                return [e for e in events if e["name"] == name]

            self.assertEqual(len(named("route_sync")), 36)
            self.assertEqual(len(named("route_peer_flag_wait")), 32)
            self.assertEqual(len(named("route_notify_publish")), 16)
            self.assertEqual(len(named("route_remote_load")), 20)
            self.assertEqual(len(named("route_relay_load_issue")), 16)
            self.assertEqual(len(named("route_send_to_doorbell")), 1)
            observed = named("route_peer_flag_observed")
            self.assertEqual({e["tid"] for e in observed}, set(range(20, 52)))
            for e in observed:
                self.assertEqual((e["ph"], e["s"], e["args"]["round"]), ("i", "t", 59))
                self.assertAlmostEqual(e["args"]["core_entry_us"], 0.005)
                self.assertAlmostEqual(e["args"]["rank_entry_us"], e["ts"])
            self.assertEqual(len(named("route_all_peers_ready")), 20)
            upper = named("route_local_prefetch_completion_upper_bound")
            self.assertEqual(len(upper), 20)
            for e in upper:
                self.assertAlmostEqual(e["dur"], 0.003)
                self.assertIn("upper bound", e["args"]["timing"])
            self.assertEqual(data["metadata"]["route_sync_detail_version"], 1)
            self.assertFalse(list(path.glob("*.csv")))

    def test_no_stats_keeps_only_last_trace_and_correctness(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            export(path)
            # 复用已有导出目录时也不能遗留平均图、CSV或统计摘要。
            with (
                patch("export_dispatch_trace.statistics.median", side_effect=AssertionError("statistics disabled")),
                patch("export_dispatch_trace.export_average", side_effect=AssertionError("average disabled")),
            ):
                result = export(path, no_stats=True)
            self.assertFalse(result["statistics_enabled"])
            self.assertTrue(result["all_rounds_verified"])
            self.assertEqual(result["measured"], 50)
            self.assertFalse(list(path.glob("*.csv")))
            self.assertFalse(list(path.glob("*summary.json")))
            self.assertEqual([p.name for p in path.glob("*.trace.json")], ["dispatch.last.trace.json"])
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["round"], 59)
            totals = [e for e in trace["traceEvents"] if e["name"] == "core_total"]
            self.assertEqual({e["tid"] for e in totals}, set(range(56)))
            self.assertEqual({e["args"]["round"] for e in totals}, {59})
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            rows[10]["verified"] = False
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            with self.assertRaises(AssertionError):
                export(path, no_stats=True)

    def test_all_cores_and_barrier_exclusion(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            (path / "dispatch.trace.json").write_text("{}")
            result = export(path)
            self.assertEqual(result["business_core_tracks"], 56)
            self.assertEqual(result["dispatch_kernel_median_us"], 0.18)
            self.assertEqual(result["barrier_median_us"], 1.0)
            events = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            total = [event for event in events if event.get("name") == "core_total"]
            self.assertEqual(len(total), 56)
            self.assertEqual({event["tid"] for event in total}, set(range(56)))
            self.assertEqual({event["args"]["round"] for event in total}, {59})
            self.assertEqual(len(list(path.glob("*.trace.json"))), 2)
            with (path / "cores.csv").open() as source:
                row = next(csv.DictReader(source))
            # 20ns的WQE编码归准备，SQ发布/门铃14ns与完成等待10ns归发送。
            self.assertAlmostEqual(float(row["prepare_us"]), 0.062)
            self.assertAlmostEqual(float(row["wqe_encode"]), 0.02)
            self.assertAlmostEqual(float(row["send_us"]), 0.024)
            self.assertAlmostEqual(float(row["wqe_build_total"]), 0.028)
            self.assertAlmostEqual(float(row["cq_poll"]), 0.005)
            self.assertAlmostEqual(float(row["cq_retire"]), 0.003)
            self.assertEqual(int(row["cq_polls"]), 3)
            self.assertEqual(int(row["cq_snapshot_bytes"]), 192)
            self.assertEqual(int(row["wqe_tasks"]), 4)
            self.assertEqual(int(row["rdma_payload_bytes"]), 8 * 3776)
            rows_path = path / "rounds.jsonl"
            rows = [json.loads(line) for line in rows_path.read_text().splitlines()]
            for raw in rows:
                raw["payload_wire_layout"] = "field_grouped_v1"
            rows_path.write_text("".join(json.dumps(raw) + "\n" for raw in rows))
            export(path)
            with (path / "cores.csv").open() as source:
                row = next(csv.DictReader(source))
            self.assertEqual(int(row["rdma_payload_bytes"]), 8 * 3744 + 4 * 32)

    def test_sharded_role_partition(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                row["role_partition"] = [12, 8, 16, 20]
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            cores = [e for e in trace["traceEvents"] if e["name"] == "core_total"]
            roles = [e["args"]["role"] for e in cores]
            self.assertEqual(
                [roles.count(r) for r in ("remote_sender", "local_sender", "relay", "receiver")], [12, 8, 16, 20]
            )
            self.assertEqual([roles[c] for c in (19, 20, 35, 36)], ["local_sender", "relay", "relay", "receiver"])
            self.assertEqual(trace["metadata"]["role_partition"], [12, 8, 16, 20])

    def test_wqe_detail_is_nested_and_last_only(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, wqe_detail=True)
            export(path, last_only=True)
            with (path / "cores.csv").open() as source:
                row = next(csv.DictReader(source))
            self.assertAlmostEqual(float(row["qp_prefetch_issue"]), 0.002)
            self.assertAlmostEqual(float(row["qp_restore_finish"]), 0.002)
            self.assertAlmostEqual(float(row["wqe_meta_scan_issue"]), 0.002)
            self.assertAlmostEqual(float(row["wqe_meta_readback"]), 0.002)
            self.assertAlmostEqual(float(row["wqe_register_issue"]), 0.008)
            self.assertAlmostEqual(float(row["wqe_encode_drain"]), 0.006)
            self.assertAlmostEqual(float(row["wqe_body_publish"]), 0.005)
            self.assertAlmostEqual(float(row["prepare_us"]), 0.062)
            self.assertAlmostEqual(float(row["send_us"]), 0.024)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            details = [e for e in trace["traceEvents"] if e["name"] == "wqe_encode_drain"]
            self.assertEqual(len(details), 12)
            self.assertTrue(all(e["args"]["round"] == 59 for e in details))
            self.assertEqual([p.name for p in path.glob("*.trace.json")], ["dispatch.last.trace.json"])

    def test_relay_watch_partition_and_poll_counts(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, relay_watch_detail=True)
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["relay_watch_detail_version"], 1)
            for core in range(20, 36):
                events = [e for e in trace["traceEvents"] if e.get("ph") == "X" and e["tid"] == core]
                watch = next(e for e in events if e["name"] == "watch_window")
                top = [e for e in events if e["name"] in RELAY_WATCH_TOP | {"watch_loop_control"}]
                self.assertAlmostEqual(sum(e["dur"] for e in top), watch["dur"])
                self.assertTrue(all(e["args"]["stream"] == "Scalar" for e in top))
                self.assertTrue(all(e["args"]["round"] == 59 for e in events))
                children = [e for e in events if e["name"] == "watch_payload_handoff_issue"]
                self.assertEqual(len(children), int(core != 35))
                self.assertTrue(all("waits execute on Vector" in e["args"]["timing"] for e in children))
            with (path / "cores.csv").open() as source:
                row = next(row for row in csv.DictReader(source) if row["core"] == "20")
            self.assertEqual(int(row["watch_scan_count"]), 2)
            self.assertEqual(int(row["watch_sampled_flags"]), 2)
            self.assertEqual(int(row["watch_ready_tokens"]), 1)
            self.assertEqual(int(row["watch_empty_poll_batches"]), 1)
            # 新增诊断区间不改变原有搬入、Vector准备及发送的父窗口成本。
            self.assertAlmostEqual(float(row["prepare_us"]), 0.024)
            self.assertAlmostEqual(float(row["send_us"]), 0.014)

    def test_last_round_watch_detail_preserves_all_rounds(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, relay_watch_detail=True, last_watch_only=True)
            export(path)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["relay_watch_detail_rounds"], [59])
            watch = [e for e in trace["traceEvents"] if e.get("cat") == "relay_watch_detail"]
            self.assertTrue(watch)
            self.assertEqual({e["args"]["round"] for e in watch}, {59})
            with (path / "cores.csv").open() as source:
                rows = list(csv.DictReader(source))
            self.assertEqual(len(rows), 50 * 56)
            for row in rows:
                self.assertEqual(row["relay_watch_detail_enabled"], str(row["round"] == "59"))
            with (path / "average.cores.csv").open() as source:
                row = next(row for row in csv.DictReader(source) if row["core"] == "20")
            self.assertEqual(int(row["relay_watch_detail_samples"]), 1)
            self.assertEqual(float(row["watch_scan_count"]), 2)

    def test_overlapping_relay_watch_stages_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, relay_watch_detail=True)
            raw = bytearray((path / "events.bin").read_bytes())
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            item = rows[-1]["cores"][20]
            for index in range(item["profile"]["count"]):
                offset = item["event_offset"] + index * 16
                packed, tick = struct.unpack_from("<QQ", raw, offset)
                if packed & 0xFFFF == 1403:
                    # 延长active issue，使其与紧随的active readback相交。
                    struct.pack_into("<QQ", raw, offset, packed, tick + 2)
                    break
            (path / "events.bin").write_bytes(raw)
            with self.assertRaises(AssertionError):
                export(path, last_only=True)

    def test_incomplete_trace_rejected(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, overflow=True)
            with self.assertRaises(AssertionError):
                export(path)

    def test_epoch_evidence_keeps_only_last_trace(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                del row["flags_zero_verified"]
                row["flags_epoch_verified"] = True
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, last_only=True)
            self.assertEqual([p.name for p in path.glob("*.trace.json")], ["dispatch.last.trace.json"])

    def test_receiver_planning_detail_and_clear_windows(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, planning_detail=True)
            export(path, last_only=True)
            with (path / "cores.csv").open() as source:
                receiver = next(row for row in csv.DictReader(source) if row["core"] == "36")
            self.assertAlmostEqual(float(receiver["planning"]), 0.035)
            self.assertAlmostEqual(float(receiver["prepare_us"]), 0.035)
            self.assertAlmostEqual(float(receiver["plan_directory_exchange"]), 0.01)
            self.assertAlmostEqual(float(receiver["plan_directory_read"]), 0.006)
            self.assertAlmostEqual(float(receiver["plan_unattributed"]), 0.003)
            self.assertEqual(int(receiver["plan_ready_polls"]), 0x01123456)
            self.assertEqual(int(receiver["plan_route_bytes"]), 256)
            self.assertEqual(int(receiver["plan_published_records"]), 5)
            self.assertEqual(int(receiver["plan_directory_records"]), 5)
            self.assertEqual(int(receiver["plan_nonempty_segments"]), 2)
            self.assertEqual(int(receiver["plan_move_count"]), 2)
            self.assertEqual(int(receiver["clear_batches"]), 3)
            self.assertAlmostEqual(float(receiver["clear_drain_and_ready"]), 0.003)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            details = [e for e in trace if e.get("name") == "plan_ready_wait"]
            self.assertEqual(len(details), 20)
            self.assertTrue(all(e["args"]["round"] == 59 and e["args"]["polls"] == 0x01123456 for e in details))

    def test_last_only_keeps_formal_statistics(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            (path / "dispatch.average.trace.json").write_text("{}")
            (path / "dispatch.trace.json").write_text("{}")
            export(path, last_only=True)
            self.assertEqual([p.name for p in path.glob("*.trace.json")], ["dispatch.last.trace.json"])
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["round"], 59)
            total = [e for e in trace["traceEvents"] if e.get("name") == "core_total"]
            self.assertEqual(len(total), 56)
            self.assertEqual({e["args"]["round"] for e in total}, {59})
            with (path / "cores.csv").open() as source:
                cores = list(csv.DictReader(source))
            self.assertEqual(len(cores), 50 * 56)
            self.assertEqual({int(row["round"]) for row in cores}, set(range(10, 60)))

    def test_consumer_wait_trace_marks_issue_windows(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, planning_detail=True)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                row["pipeline_timing"] = "consumer_wait_v1"
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["pipeline_timing"], "consumer_wait_v1")
            directory = [e for e in trace["traceEvents"] if e["name"] == "plan_directory_read"]
            self.assertTrue(directory)
            self.assertTrue(all(e["args"]["timing"].startswith("scalar_issue") for e in directory))
            polls = [e for e in trace["traceEvents"] if e["name"] == "plan_ready_wait"]
            self.assertTrue(all("timing" not in e["args"] for e in polls))
            prepares = [e for e in trace["traceEvents"] if e["name"] == "prepare"]
            self.assertTrue(prepares)
            for event in prepares:
                self.assertEqual("timing" in event["args"], event["args"]["role"] in ("remote_sender", "relay"))

    def test_receiver_vector_tail_timing_preserves_v1(self):
        for timing in ("consumer_wait_v1", "consumer_wait_v2"):
            with self.subTest(timing=timing), tempfile.TemporaryDirectory() as temporary:
                path = Path(temporary)
                self.fixture(path)
                rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
                for row in rows:
                    row["role_partition"] = [12, 8, 16, 20]
                    row["pipeline_timing"] = timing
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                export(path, last_only=True)
                trace = json.loads((path / "dispatch.last.trace.json").read_text())
                self.assertEqual(trace["metadata"]["pipeline_timing"], timing)
                receiver = [
                    e
                    for e in trace["traceEvents"]
                    if e.get("args", {}).get("role") == "receiver" and e["name"] in ("prepare", "send_issue")
                ]
                self.assertEqual(len(receiver), 40)
                self.assertTrue(all(("timing" in e["args"]) == (timing == "consumer_wait_v2") for e in receiver))
                waits = [e for e in trace["traceEvents"] if e["name"] == "send_completion_wait"]
                self.assertTrue(all("timing" not in e["args"] for e in waits))

    def test_receiver_issue_and_finish_boundaries(self):
        for timing in ("consumer_wait_v3", "consumer_wait_v4", "consumer_wait_v5", "consumer_wait_v6"):
            with self.subTest(timing=timing), tempfile.TemporaryDirectory() as temporary:
                path = Path(temporary)
                self.fixture(path)
                rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
                raw = bytearray((path / "events.bin").read_bytes())
                for row in rows:
                    row["role_partition"] = [12, 8, 16, 20]
                    row["pipeline_timing"] = timing
                    row["ep_size"], row["bs"] = 32, 32
                    for item in row["cores"][36:]:
                        start = item["profile"]["start"]
                        # 历史格式的第二个 ready 晚写入，仍复用较早的观察时间。
                        stages = [(12, 1), (13, 10), (1004, 12)]
                        if item["core"] == 36:
                            first_task = 1031 if timing in ("consumer_wait_v5", "consumer_wait_v6") else 19
                            stages += [
                                (1140, 15),
                                (1141 | first_task << 16 | 3 << 32 | 1 << 40, 20),
                                (64 | first_task << 16, 21),
                                (65 | first_task << 16, 25),
                            ]
                            if timing != "consumer_wait_v6":
                                stages.append((1140 | 7 << 16, 15))
                            stages += [(1141 | 7 << 16 | 3 << 32 | 1 << 40, 30), (64 | 7 << 16, 31), (65 | 7 << 16, 35)]
                        if timing == "consumer_wait_v6":
                            row.update(
                                receiver_output_dma="contiguous_group4_v1",
                                receiver_ub_reuse="group4_completion_v1",
                                output_layout="receiver_segments_weights_v2",
                                output_row_bytes=4096,
                            )
                            stages = [
                                (
                                    ((event & 0xFFFF) | ((0 if tick < 30 else 1) << 16) | 1 << 32)
                                    if event & 0xFFFF in (64, 65)
                                    else event,
                                    tick,
                                )
                                for event, tick in stages
                            ]
                        stages += [(1142 | (2 if item["core"] == 36 else 0) << 16, 36), (1005, 50), (38, 51), (39, 60)]
                        item["event_offset"] = len(raw)
                        item["profile"]["count"] = len(stages)
                        for event, tick in stages:
                            raw.extend(struct.pack("<QQ", event, start + tick))
                (path / "events.bin").write_bytes(raw)
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                export(path, last_only=True)
                with (path / "cores.csv").open() as source:
                    cores = list(csv.DictReader(source))
                self.assertEqual(len(cores), 50 * 56)
                receiver = next(row for row in cores if row["round"] == "59" and row["core"] == "36")
                expected = {
                    "receiver_payload_count": 2,
                    "receiver_load_gap_count": 1,
                    "receiver_token_load_gap_mean_us": 0.01,
                    "receiver_token_load_gap_max_us": 0.01,
                    "receiver_last_output_from_watch_us": 0.023,
                    "receiver_last_output_from_core_us": 0.035,
                    "receiver_final_output_drain_us": 0.009,
                    "receiver_last_output_to_drain_complete_us": 0.025,
                    "prepare_us": 0.009,
                    "send_issue": 0.008,
                    "send_us": 0.017,
                }
                for key, value in expected.items():
                    self.assertAlmostEqual(float(receiver[key]), value, msg=key)
                empty = next(row for row in cores if row["round"] == "59" and row["core"] == "37")
                self.assertEqual(float(empty["receiver_payload_count"]), 0)
                self.assertEqual(float(empty["receiver_last_output_to_drain_complete_us"]), 0)
                self.assertAlmostEqual(float(empty["receiver_final_output_drain_us"]), 0.009)
                trace = json.loads((path / "dispatch.last.trace.json").read_text())
                events = [e for e in trace["traceEvents"] if e.get("tid") == 36]
                self.assertFalse(any(e["name"] == "ready_observed_to_load_issue" for e in events))
                (gap,) = [e for e in events if e["name"] == "token_load_issue_gap"]
                self.assertAlmostEqual(gap["dur"], 0.01)
                self.assertEqual(gap["args"]["source"], 7)
                self.assertEqual(
                    gap["args"]["previous_source"], 7 if timing in ("consumer_wait_v5", "consumer_wait_v6") else 19
                )
                if timing in ("consumer_wait_v5", "consumer_wait_v6"):
                    self.assertEqual(gap["args"]["previous_task"], 1031)
                    self.assertEqual(gap["args"]["task"], 7)
                    self.assertEqual(gap["args"]["previous_local_expert"], 1)
                    self.assertEqual(gap["args"]["local_expert"], 0)
                    self.assertIn("planned_tasks", receiver)
                    self.assertNotIn("planned_source_groups", receiver)
                    outputs = [e for e in events if e["name"] == "send_issue"]
                    if timing == "consumer_wait_v5":
                        self.assertEqual([e["args"]["source"] for e in outputs], [7, 7])
                        self.assertEqual([e["args"]["local_expert"] for e in outputs], [1, 0])
                    else:
                        self.assertEqual([e["args"]["first_local_row"] for e in outputs], [0, 1])
                        self.assertEqual([e["args"]["bytes"] for e in outputs], [4096, 4096])
                last = next(e for e in events if e["name"] == "last_output_issue")
                self.assertEqual(last["ph"], "i")
                self.assertAlmostEqual(last["args"]["from_watch_us"], 0.023)
                finish = next(e for e in events if e["name"] == "final_output_drain")
                self.assertIn("completion measurement", finish["args"]["timing"])
                self.assertAlmostEqual(finish["dur"], 0.009)
                self.assertTrue(
                    all(e["args"]["timing"].startswith("scalar_issue") for e in events if e["name"] == "send_issue")
                )
                self.assertFalse(any(e["name"] == "prepare" for e in events))
                self.assertFalse(
                    any(e["name"] == "last_output_issue" and e.get("tid") == 37 for e in trace["traceEvents"])
                )
                self.assertIn("not comparable", trace["metadata"]["receiver_cost_accounting"])
                self.assertEqual(trace["metadata"]["pipeline_timing"], timing)

    def test_send_issue_children_preserve_parent_cost_and_fragment_identity(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, send_issue_detail=True)
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            events = [e for e in trace["traceEvents"] if e.get("ph") == "X"]
            self.assertEqual({e["args"]["round"] for e in events}, {59})
            for core in (12, 20):
                parent = next(e for e in events if e["tid"] == core and e["name"] == "send_issue")
                children = [e for e in events if e["tid"] == core and e["cat"] == "send_issue_detail"]
                copies = [e for e in children if e["name"] == "send_mte3_issue"]
                self.assertEqual(len(copies), 8)
                self.assertEqual({e["args"]["fragment"] for e in copies}, set(range(8)))
                self.assertEqual({e["args"]["item"] for e in copies}, {7 if core == 12 else 17})
                self.assertEqual({e["args"]["target_index"] for e in copies}, {0 if core == 12 else 3})
                for child in children:
                    self.assertGreaterEqual(child["ts"], parent["ts"])
                    self.assertLessEqual(child["ts"] + child["dur"], parent["ts"] + parent["dur"] + 1e-9)
                    self.assertTrue(child["args"]["diagnostic_only"])
                    self.assertEqual(child["args"]["included_in"], "send_issue")
                dependency = next(
                    e for e in children if e["name"] in ("send_address_table_wait", "send_pipeline_dependency_issue")
                )
                self.assertIn("Scalar waits" if core == 12 else "consumer pipes", dependency["args"]["timing"])
                self.assertTrue(all("not DMA completion" in e["args"]["timing"] for e in copies))
            with (path / "cores.csv").open() as source:
                rows = [r for r in csv.DictReader(source) if int(r["round"]) == 59 and int(r["core"]) in (12, 20)]
            for row in rows:
                self.assertAlmostEqual(float(row["send_us"]), 0.060)
                self.assertAlmostEqual(float(row["send_mte3_issue"]), 0.024)
                self.assertAlmostEqual(float(row["send_fragment_address"]), 0.008)

    def test_slot_pipeline_marks_only_final_scalar_drain(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, send_issue_detail=True, send_issue_bytes=4096, slot_pipeline=True)
            export(path, last_only=True)
            events = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            for core in range(12, 36):
                flow = [e for e in events if e.get("tid") == core and e["name"] == "last_mte3_issue_to_completion"]
                self.assertEqual([e["ph"] for e in flow], ["s", "f"])
                issues = [e for e in events if e.get("tid") == core and e["name"] == "send_mte3_issue"]
                self.assertEqual(len(issues), 2)
                issue = max(issues, key=lambda e: e["ts"])
                finish = next(e for e in events if e.get("tid") == core and e["name"] == "send_completion_wait")
                self.assertEqual(flow[0]["id"], flow[1]["id"])
                self.assertAlmostEqual(flow[0]["ts"], issue["ts"] + issue["dur"])
                self.assertAlmostEqual(flow[1]["ts"], finish["ts"] + finish["dur"])
                self.assertIn("final MTE3_S", finish["args"]["timing"])
                self.assertEqual(finish["args"]["round"], 59)

    def test_send_issue_whole_token_is_one_command_per_target(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path, send_issue_detail=True, send_issue_bytes=4096)
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())
            self.assertEqual(trace["metadata"]["send_issue_detail_version"], 2)
            events = [e for e in trace["traceEvents"] if e.get("ph") == "X"]
            for core in (12, 20):
                children = [e for e in events if e["tid"] == core and e["cat"] == "send_issue_detail"]
                copies = [e for e in children if e["name"] == "send_mte3_issue"]
                self.assertEqual(len(copies), 1)
                self.assertEqual((copies[0]["args"]["bytes"], copies[0]["args"]["fragments"]), (4096, 8))
                self.assertFalse(any(e["name"] in ("send_fragment_loop", "send_fragment_address") for e in children))
            with (path / "cores.csv").open() as source:
                rows = [r for r in csv.DictReader(source) if int(r["round"]) == 59 and int(r["core"]) in (12, 20)]
            for row in rows:
                self.assertAlmostEqual(float(row["send_us"]), 0.060)
                self.assertAlmostEqual(float(row["send_mte3_issue"]), 0.003)
                self.assertEqual(float(row["send_fragment_address"]), 0.0)

    def test_average_excludes_warmup_and_uses_arithmetic_mean(self):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            self.fixture(path)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            for row in rows:
                # 预热极大值必须剔除，正式前25轮与后25轮的总时长不同。
                extra = 1000 if row["warmup"] else 100 if row["round"] >= 35 else 0
                for item in row["cores"]:
                    item["profile"]["end"] += extra
                row["barrier"] = [row["round"] * 10000 + 2000, row["round"] * 10000 + 3000]
                row["dispatch_kernel_us"] = 999 if row["warmup"] else 0.2 if row["round"] >= 35 else 0.1
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path)
            trace = json.loads((path / "dispatch.average.trace.json").read_text())
            total = [event for event in trace["traceEvents"] if event["name"] == "core_total_mean"]
            self.assertEqual(len(total), 56)
            self.assertAlmostEqual(total[0]["dur"], 0.15)
            self.assertEqual(total[0]["args"]["samples"], 50)
            self.assertAlmostEqual(trace["metadata"]["dispatch_kernel_mean_us"], 0.15)
            self.assertTrue(trace["metadata"]["warmup_excluded"])
            barrier = next(event for event in trace["traceEvents"] if event["name"] == "DeviceBarrier_mean")
            self.assertEqual(barrier["dur"], 1.0)
            self.assertTrue(barrier["args"]["excluded_from_operator"])
            children = [
                event for event in trace["traceEvents"] if event.get("tid") == 0 and event.get("cat") == "average_cost"
            ]
            self.assertAlmostEqual(sum(event["dur"] for event in children), total[0]["dur"])
            with (path / "average.cores.csv").open() as source:
                average = list(csv.DictReader(source))
            self.assertEqual(len(average), 56)
            self.assertAlmostEqual(float(average[0]["prepare_us"]), 0.062)
            self.assertAlmostEqual(float(average[0]["send_us"]), 0.024)

    def test_local_sender_switches_to_relay_after_its_drain(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            self.fixture(path, paired_sources=True, send_issue_detail=True, measured=1)
            rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
            raw = bytearray((path / "events.bin").read_bytes())
            item = rows[-1]["cores"][16]
            stages = [
                (64, 2),
                (1310, 3),
                (1311, 4),
                (1312, 4),
                (1313, 5),
                (65, 6),
                (1546, 7),
                (1547, 10),
                (1500, 11),
                (1501, 13),
                (12, 14),
                (13, 19),
                (1004, 20),
                (1400, 21),
                (1401, 22),
                (64, 23),
                (1310, 24),
                (1311, 25),
                (1312, 25),
                (1313, 26),
                (65, 27),
                (1005, 30),
                (1314, 31),
                (1315, 35),
            ]
            item["event_offset"] = len(raw)
            item["profile"]["count"] = len(stages)
            for event, tick in stages:
                raw.extend(struct.pack("<QQ", event, item["profile"]["start"] + tick))
            (path / "events.bin").write_bytes(raw)
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            export(path, last_only=True)
            trace = json.loads((path / "dispatch.last.trace.json").read_text())["traceEvents"]
            events = [event for event in trace if event.get("tid") == 16]
            windows = {event["name"]: event for event in events if event["ph"] == "X"}
            self.assertAlmostEqual(windows["local_sender_completion_wait"]["dur"], 0.003)
            self.assertLess(windows["local_sender_completion_wait"]["ts"], windows["route_sync"]["ts"])
            self.assertAlmostEqual(windows["send_completion_wait"]["dur"], 0.004)
            flows = [event for event in events if event["name"] == "last_mte3_issue_to_completion"]
            self.assertEqual([event["ph"] for event in flows], ["s", "f", "s", "f"])
            self.assertNotEqual(flows[0]["id"], flows[2]["id"])
            self.assertEqual([event["args"]["stage"] for event in flows], ["local_sender"] * 2 + ["relay"] * 2)
            with (path / "cores.csv").open() as source:
                summary = next(row for row in csv.DictReader(source) if row["core"] == "16")
            self.assertAlmostEqual(float(summary["watch_poll_and_control"]), 0.006)
            self.assertAlmostEqual(float(summary["send_us"]), 0.015)

    def test_offloaded_receiver_and_cq_have_distinct_drain_windows(self):
        layouts = [
            ("offloaded_local_source_v1", "receiver_source_segments_v3", "contiguous_group4_v1", 32),
            ("dense_server_segments_v1", "receiver_server_segments_v1", "planned_group4_v1", 2),
            ("dense_global_prefix_v1", "receiver_global_expert_order_v1", "planned_group4_v1", 1),
        ]
        for schedule, layout, dma, segments in layouts:
            with self.subTest(layout=layout), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                self.fixture(path, paired_sources=True)
                rows = [json.loads(line) for line in (path / "rounds.jsonl").read_text().splitlines()]
                raw = bytearray((path / "events.bin").read_bytes())
                for row in rows:
                    row.update(
                        receiver_schedule=schedule,
                        pipeline_timing="consumer_wait_v6",
                        output_layout=layout,
                        receiver_output_dma=dma,
                        ep_size=32,
                        bs=32,
                    )
                for item in rows[-1]["cores"]:
                    core = item["core"]
                    if 16 <= core < 40:
                        continue
                    stages = [(12, 12), (13, 22), (1004, 24), (1142, 26), (1005, 27), (1544, 28), (1545, 31)]
                    if core == 0:
                        stages = [
                            (34, 1),
                            (35, 4),
                            (1542, 5),
                            (1543, 8),
                            *stages[:3],
                            (1140, 24),
                            (1141, 25),
                            (64 | 1 << 32, 25),
                            (65 | 1 << 32, 26),
                            (1142 | 1 << 16, 27),
                            (1005, 28),
                            (1544, 29),
                            (1545, 31),
                            (38, 40),
                            (39, 47),
                        ]
                    item["event_offset"] = len(raw)
                    item["profile"]["count"] = len(stages)
                    for event, tick in stages:
                        raw.extend(struct.pack("<QQ", event, item["profile"]["start"] + tick))
                (path / "events.bin").write_bytes(raw)
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                export(path, last_only=True, no_stats=True)
                trace = json.loads((path / "dispatch.last.trace.json").read_text())
                self.assertEqual(trace["metadata"]["output_segments"], segments)
                sender = {event["name"]: event for event in trace["traceEvents"] if event.get("tid") == 0}
                self.assertAlmostEqual(sender["final_output_drain"]["dur"], 0.002)
                self.assertAlmostEqual(sender["send_completion_wait"]["dur"], 0.007)
                self.assertEqual(sender["first_receiver_payload_ready"]["args"]["receiver_path"], "local")
                self.assertLess(sender["local_route_ready"]["ts"], sender["first_receiver_payload_ready"]["ts"])
                if segments == 2:
                    self.assertEqual(sender["send_issue"]["args"]["first_output_ordinal"], 0)
                    self.assertEqual(sender["send_issue"]["args"]["bytes"], 4096)


class ProductionTimingTest(unittest.TestCase):
    def fixture(self, path, measured=50):
        total = 10 + measured
        route = bytes(32 * 32 * 8 * 4)
        case = {"files": {"expert_ids.bin": {"sha256": hashlib.sha256(route).hexdigest()}}}
        expected = {"ranks": [{"total_rows": 16}]}
        rows = [
            dict(
                round=r,
                epoch=r + 1,
                warmup=r < 10,
                node=0,
                rank=0,
                bs=32,
                ep_size=32,
                sender_qps=16,
                active_ranks=32,
                route_distribution="replicate4",
                route_qps=4,
                route_sync_verified=True,
                kernel_profile_enabled=False,
                kernel_symbol="ubx_dispatch",
                relay_watch_detail_enabled=False,
                route_sync_detail_enabled=False,
                verified=True,
                flags_epoch_verified=True,
                rows=16,
                role_partition=[16, 8, 16, 16],
                output_layout="receiver_source_segments_v3",
                receiver_schedule="offloaded_local_source_v1",
                output_row_bytes=4096,
                cores=[],
                dispatch_kernel_us=40.0 + r / 100,
            )
            for r in range(total)
        ]
        (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
        (path / "expert_ids.bin").write_bytes(route * total)
        (path / "rdma-queues.json").write_text(
            json.dumps(
                [dict(sender_core=q, error=0, producer=100, completed=100, cq_consumer=total) for q in range(16)]
            )
        )
        return case, expected, rows

    def verify(self, path, case, expected):
        return verify_rank(path, 0, 32, "a" * 40, case, expected, list(range(32)), no_stats=True, no_profile=True)

    def test_production_keeps_correctness_and_final_acl_time_without_trace(self):
        layouts = [
            ("offloaded_local_source_v1", "receiver_source_segments_v3"),
            ("dense_server_segments_v1", "receiver_server_segments_v1"),
            ("dense_global_prefix_v1", "receiver_global_expert_order_v1"),
        ]
        for schedule, layout in layouts:
            with self.subTest(layout=layout), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                case, expected, rows = self.fixture(path)
                for row in rows:
                    row.update(receiver_schedule=schedule, output_layout=layout)
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                with patch("run_dispatch_node.export", side_effect=AssertionError("must not export trace")):
                    result = self.verify(path, case, expected)
                self.assertEqual(result["verified_rounds"], 60)
                self.assertEqual(result["dispatch_kernel_us"], rows[-1]["dispatch_kernel_us"])
                self.assertFalse(result["kernel_profile_enabled"])
                last = json.loads((path / "last-round.json").read_text())
                self.assertEqual((last["round"], last["revision"]), (59, "a" * 40))
                self.assertFalse(list(path.glob("*.trace.json")))
                self.assertFalse((path / "summary.json").exists())

    def test_production_rejects_failed_round_or_profile_entry(self):
        for field, value in [
            ("verified", False),
            ("kernel_profile_enabled", True),
            ("kernel_symbol", "ubx_dispatch_profile"),
        ]:
            with self.subTest(field=field), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                case, expected, rows = self.fixture(path)
                rows[12][field] = value
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                with self.assertRaises(AssertionError):
                    self.verify(path, case, expected)

    def test_thirty_round_summary_excludes_ten_warmups(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            case, expected, rows = self.fixture(path, measured=30)
            for row in rows:
                row["dispatch_kernel_us"] = 9999.0 if row["warmup"] else 100.0 + row["round"] - 10
            (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            with patch("run_dispatch_node.export", side_effect=AssertionError("must not export trace")):
                result = verify_rank(
                    path, 0, 32, "a" * 40, case, expected, list(range(32)), no_profile=True, measured=30
                )
            self.assertEqual((result["verified_rounds"], result["last_round"]), (40, 39))
            summary = json.loads((path / "acl-summary.json").read_text())
            self.assertEqual(summary, result["summary"])
            self.assertEqual((summary["samples"], summary["first_round"], summary["last_round"]), (30, 10, 39))
            self.assertEqual((summary["mean_us"], summary["min_us"], summary["max_us"]), (114.5, 100.0, 129.0))
            self.assertFalse((path / "events.bin").exists())
            self.assertFalse(list(path.glob("*.trace.json")))

    def test_thirty_round_run_rejects_incomplete_rounds_or_nonfinite_time(self):
        for invalid in ["missing_round", "nonfinite_time"]:
            with self.subTest(invalid=invalid), tempfile.TemporaryDirectory() as directory:
                path = Path(directory)
                case, expected, rows = self.fixture(path, measured=30)
                if invalid == "missing_round":
                    rows.pop()
                else:
                    rows[10]["dispatch_kernel_us"] = float("nan")
                (path / "rounds.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
                with self.assertRaises(AssertionError):
                    verify_rank(path, 0, 32, "a" * 40, case, expected, list(range(32)), no_profile=True, measured=30)


if __name__ == "__main__":
    unittest.main()
