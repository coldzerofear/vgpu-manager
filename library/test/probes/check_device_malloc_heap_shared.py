# Copyright 2026 The vgpu-manager Authors.
# SPDX-License-Identifier: Apache-2.0

"""Check the shared quota view from a process that does not use the target heap."""

import argparse
import os
import queue
import re
import subprocess
import threading
from contextlib import ExitStack


def equal(label, actual, expected):
    if actual != expected:
        raise RuntimeError(f"{label}: expected {expected}, got {actual}")
    print(f"{label}: {actual}", flush=True)


class Probe:
    def __init__(self, command, env, label):
        self.label = label
        self.lines = queue.Queue()
        self.process = subprocess.Popen(
            command, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT, text=True,
        )
        self.reader = threading.Thread(target=self.read_lines, daemon=True)
        self.reader.start()

    def read_lines(self):
        for line in self.process.stdout:
            line = line.rstrip()
            print(f"{self.label}: {line}", flush=True)
            self.lines.put(line)
        self.lines.put(None)

    def until(self, marker):
        samples = []
        while True:
            try:
                line = self.lines.get(timeout=15)
            except queue.Empty as exc:
                raise RuntimeError(f"{self.label}: timed out waiting for {marker}") from exc
            if line is None:
                raise RuntimeError(f"{self.label}: exited before {marker}")
            if line == marker:
                return samples
            samples.append(line)

    def command(self, text):
        self.process.stdin.write(text + "\n")
        self.process.stdin.flush()

    def checkpoint(self, stage):
        return self.until("checkpoint: " + stage)

    def view(self, stage):
        self.command("view")
        lines = self.until("view complete")
        record = "\n".join(lines)
        used = re.search(rf"^{stage}: pid_bytes=(\d+)$", record, re.MULTILINE)
        space = re.search(rf"^{stage}: room=(\d+) quota=(\d+)$", record, re.MULTILINE)
        if not used or not space:
            raise RuntimeError(f"{self.label}: incomplete view at {stage}")
        return int(used[1]), int(space[1]), int(space[2])

    def finish(self):
        self.command("next")
        equal(f"{self.label} exit", self.process.wait(timeout=15), 0)

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=5)
        self.reader.join(timeout=5)
        self.process.stdin.close()
        self.process.stdout.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probe")
    parser.add_argument("cubin")
    parser.add_argument("uuid")
    parser.add_argument("--graph", action="store_true")
    parser.add_argument("--unused", action="store_true")
    parser.add_argument("--heap-bytes", type=int)
    parser.add_argument("--max-backing-overhead-bytes", type=int)
    parser.add_argument("--quota-bytes", type=int, required=True)
    parser.add_argument("--reservation-bytes", type=int, required=True)
    args = parser.parse_args()
    if args.quota_bytes <= 0 or not 0 <= args.reservation_bytes < args.quota_bytes:
        parser.error("invalid quota or reservation")
    if args.heap_bytes is not None and args.heap_bytes <= 0:
        parser.error("invalid heap size")
    if args.max_backing_overhead_bytes is not None and args.max_backing_overhead_bytes < 0:
        parser.error("invalid backing overhead")

    env = os.environ.copy()
    for name in (
        "VGPU_PROBE_HEAP_DEFAULT", "VGPU_PROBE_HEAP_BYTES",
        "VGPU_PROBE_HEAP_GRAPH", "VGPU_PROBE_HEAP_PEER",
        "VGPU_PROBE_HEAP_SAME_LIMIT",
    ):
        env.pop(name, None)
    env["VGPU_PROBE_HEAP_CHECKPOINTS"] = "1"
    observer_env = dict(env, VGPU_PROBE_HEAP_DEFAULT="1")
    target_env = dict(env, VGPU_PROBE_HEAP_GRAPH="1") if args.graph else env
    if args.heap_bytes is not None:
        target_env["VGPU_PROBE_HEAP_BYTES"] = str(args.heap_bytes)
    common = [args.probe, args.cubin]
    initial = "before setter"
    with ExitStack() as stack:
        observer = Probe(common + ["unused", args.uuid, "within"], observer_env, "observer")
        stack.callback(observer.close)
        observer.checkpoint(initial)
        observer_used, idle_room, quota = observer.view(initial)
        equal("configured quota", quota, args.quota_bytes)
        target = Probe(
            common + ["unused" if args.unused else "used64", args.uuid, "within"],
            target_env, "target",
        )
        stack.callback(target.close)

        def shared_view(stage):
            lines = target.checkpoint(stage)
            used, room, quota = target.view(stage)
            equal(f"{stage} target quota", quota, args.quota_bytes)
            observer_now, observer_room, _ = observer.view(initial)
            equal(f"{stage} observer residency", observer_now, observer_used)
            equal(f"{stage} shared headroom", observer_room, room)
            return used, room, lines

        base, room, _ = shared_view(initial)
        equal("second process charge", idle_room - room, base)
        target.command("next")
        after_set, set_room, setter_log = shared_view("after setter")
        limit = re.search(r"^heap limit:.* effective=(\d+)$", "\n".join(setter_log), re.MULTILINE)
        if not limit:
            raise RuntimeError("missing effective heap size")
        effective = int(limit[1])
        equal("setter real growth", after_set, base)
        equal("setter reservation", room - set_room, args.reservation_bytes)
        target.command("next")
        before_use, use_room, _ = shared_view("before first use")
        equal("module and capture charge", set_room - use_room, before_use - after_set)
        target.command("next")
        used, backed_room, _ = shared_view("after first use")
        growth = used - before_use
        equal("first use increased residency", growth > 0, not args.unused)
        if args.max_backing_overhead_bytes is not None and not args.unused:
            ceiling = effective + args.max_backing_overhead_bytes
            if growth > ceiling:
                raise RuntimeError(f"first backing {growth} exceeds measured ceiling {ceiling}")
            print(f"first backing: {growth}, effective limit: {effective}, ceiling: {ceiling}")
        consumed = 0 if args.unused else args.reservation_bytes
        equal("first-use net charge", use_room - backed_room, growth - consumed)
        target.finish()
        _, restored, _ = observer.view(initial)
        equal("headroom after target exit", restored, idle_room)
        for stage in ("after setter", "before first use", "after first use"):
            observer.command("next")
            observer.checkpoint(stage)
        observer.finish()


if __name__ == "__main__":
    main()
