"""测试控制器调用独立校准进程；新 diagnostics 的库路径只传给校准子进程。"""

import os
import subprocess
import time


def wait_group(commands, directory, environment, timeout):
    processes, logs = [], []
    try:
        for name, command in commands:
            log = (directory / f"{name}.log").open("wb")
            logs.append(log)
            processes.append(subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, env=environment))
        deadline = time.monotonic() + timeout
        while any(p.poll() is None for p in processes):
            if any(p.poll() not in (None, 0) for p in processes):
                raise RuntimeError("clock calibration failed; inspect clock-calibration/*.log")
            if time.monotonic() >= deadline:
                raise TimeoutError("clock calibration process deadline exceeded")
            time.sleep(0.2)
        if any(p.returncode != 0 for p in processes):
            raise RuntimeError("clock calibration failed")
    finally:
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


def calibrate(args, nics):
    directory = args.output / "clock-calibration"
    directory.mkdir()
    worker = args.build / "ubx_clock_calibrate"
    kernel = args.build / "ubx_clock_wait.o"
    assert worker.is_file() and kernel.is_file()
    environment = os.environ.copy()
    install = args.clock_install.resolve()
    libraries = [str(install / "lib"), str(install / "lib64")]
    environment["LD_LIBRARY_PATH"] = ":".join(libraries + [environment.get("LD_LIBRARY_PATH", "")])
    commands = []
    for lane, (device, nic) in enumerate(zip(args.devices, nics)):
        command = [
            str(worker),
            str(device),
            str(lane),
            str(args.local_ranks),
            "mte",
            f"127.0.0.1:{args.port + 208}",
            nic,
            str(directory / f"local{lane}.model"),
        ]
        commands.append((f"local{lane}", command))
    wait_group(commands, directory, environment, 200)
    command = [
        str(worker),
        str(args.devices[0]),
        str(args.host_index),
        "2",
        "rdma",
        f"{args.coordinator}:{args.port + 212}",
        nics[0],
        str(directory / "bridge.model"),
    ]
    wait_group([("bridge", command)], directory, environment, 200)
    args.clock_models = directory
    args.clock_kernel = kernel
