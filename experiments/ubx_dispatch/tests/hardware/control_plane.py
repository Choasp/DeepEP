"""测试控制面；只在批次边界汇合，不承担算子数据同步。"""

import json
import socketserver
import threading
import time


class Gate:
    # 测试控制面按唯一 run_id/sequence/phase 对齐，不能替代生产路径的 ready/Flag。
    def __init__(self, run_id, nodes=4):
        self.run_id = run_id
        self.nodes = nodes
        self.condition = threading.Condition()
        self.pending = {}
        self.error = None
        self.closed = False

    def abort(self, error):
        with self.condition:
            self.error = self.error or str(error)
            self.condition.notify_all()

    def arrive(self, row):
        with self.condition:
            if self.error:
                raise RuntimeError(self.error)
            if row["run_id"] != self.run_id or row["node"] not in range(self.nodes):
                raise ValueError("wrong run/node")
            state = self.pending.setdefault(row["sequence"], {"phase": row["phase"], "nodes": set(), "clocks": {}})
            if state["phase"] != row["phase"] or row["node"] in state["nodes"]:
                raise ValueError("different phases or duplicate barrier")
            if row["phase"] == "clock_target":
                cycle, frequency = row["cycle"], row["frequency"]
                if (
                    type(cycle) is not int
                    or type(frequency) is not int
                    or frequency <= 0
                    or frequency % 1000
                    or cycle < 0
                    or (row["node"] == 0) != (cycle > 0)
                ):
                    raise ValueError("invalid reference clock sample")
                state["clocks"][row["node"]] = (cycle, frequency)
            state["nodes"].add(row["node"])
            if len(state["nodes"]) == self.nodes:
                if row["phase"] == "clock_target":
                    cycle, frequency = state["clocks"][0]
                    if any(f != frequency for _, f in state["clocks"].values()):
                        raise ValueError("different clock frequencies")
                    period = frequency // 1000
                    # 每次只由rank0选共同目标；预留500ms供所有Host提交下一轮或正式批次。
                    state["response"] = str((cycle // period + 501) * period)
                self.closed = row["phase"] == "closed"
                self.condition.notify_all()
            deadline = time.monotonic() + 120
            while len(state["nodes"]) != self.nodes and not self.error:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self.error = "peer barrier timeout"
                    self.condition.notify_all()
                    break
                self.condition.wait(remaining)
            if self.error:
                raise RuntimeError(self.error)
            return state.get("response", "OK")


class Server(socketserver.ThreadingTCPServer):
    allow_reuse_address = False
    daemon_threads = True


class Handler(socketserver.StreamRequestHandler):
    def handle(self):
        self.request.settimeout(125)
        try:
            while True:
                line = self.rfile.readline(4097)
                if not line:
                    if not self.server.gate.closed:
                        self.server.gate.abort("worker disconnected before closed barrier")
                    return
                if len(line) > 4096 or not line.endswith(b"\n"):
                    raise ValueError("invalid control message")
                response = self.server.gate.arrive(json.loads(line))
                self.wfile.write((response + "\n").encode("ascii"))
                self.wfile.flush()
        except Exception as error:
            self.server.gate.abort(error)
            try:
                self.wfile.write(b"ERROR barrier failed\n")
            except OSError:
                pass
