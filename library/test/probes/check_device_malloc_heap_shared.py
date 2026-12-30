# Copyright 2026 The vgpu-manager Authors.
# SPDX-License-Identifier: Apache-2.0

"""Check the shared quota view from a process that does not use the target heap."""

import argparse
import os
import queue
import re
import subprocess
import threading
import time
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

    def allocate(self, size):
        self.command(f"alloc {size}")
        return self.allocation_result(size)

    def allocation_result(self, size):
        lines = self.until("allocation complete")
        result = re.search(rf"^allocation: bytes={size} rc=(\d+)$", "\n".join(lines), re.MULTILINE)
        if not result:
            raise RuntimeError(f"{self.label}: missing allocation result")
        return int(result[1])

    def expect_blocked(self):
        try:
            line = self.lines.get(timeout=0.15)
        except queue.Empty:
            return
        raise RuntimeError(f"{self.label}: unexpected output before publication: {line!r}")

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
    parser.add_argument("--real-ledger", action="store_true", help="exercise the experimental library ledger")
    parser.add_argument("--kill-owner", choices=("reserved", "uncertain"))
    parser.add_argument("--vulkan-peer", help="path to vk_free_lock_probe")
    parser.add_argument("--heap-bytes", type=int)
    parser.add_argument("--max-backing-overhead-bytes", type=int)
    parser.add_argument(
        "--interleave-backing-bytes", type=int,
        help="expected real growth for the competing admission checks",
    )
    parser.add_argument(
        "--pause-handoff", choices=("large", "small"),
        help="pause the test interposer before publishing and queue this admission",
    )
    parser.add_argument(
        "--lose-backing-sample", action="store_true",
        help="simulate an unavailable post-driver sample in the test interposer",
    )
    parser.add_argument("--quota-bytes", type=int, required=True)
    parser.add_argument("--reservation-bytes", type=int, required=True)
    args = parser.parse_args()
    if args.quota_bytes <= 0 or not 0 <= args.reservation_bytes < args.quota_bytes:
        parser.error("invalid quota or reservation")
    if args.heap_bytes is not None and args.heap_bytes <= 0:
        parser.error("invalid heap size")
    if args.max_backing_overhead_bytes is not None and args.max_backing_overhead_bytes < 0:
        parser.error("invalid backing overhead")
    if args.interleave_backing_bytes is not None and (args.interleave_backing_bytes <= 0 or args.unused):
        parser.error("interleaved allocation needs a positive backing size and a heap-using target")
    if args.pause_handoff and not (args.interleave_backing_bytes and args.reservation_bytes):
        parser.error("handoff pause needs an interleaved allocation and reservation")
    if args.lose_backing_sample and (
        args.pause_handoff or not args.interleave_backing_bytes or not args.reservation_bytes
    ):
        parser.error("sample loss needs an interleaved allocation and reservation without a publish pause")
    if args.kill_owner and (
        not args.real_ledger or not args.reservation_bytes or
        (args.kill_owner == "uncertain" and not args.lose_backing_sample)
    ):
        parser.error("owner death needs the experimental ledger and an active reservation")
    if args.vulkan_peer and not (args.real_ledger and args.pause_handoff):
        parser.error("the Vulkan peer needs a paused real-ledger handoff")

    env = os.environ.copy()
    for name in (
        "VGPU_PROBE_HEAP_DEFAULT", "VGPU_PROBE_HEAP_BYTES",
        "VGPU_PROBE_HEAP_GRAPH", "VGPU_PROBE_HEAP_PEER",
        "VGPU_PROBE_HEAP_SAME_LIMIT",
    ):
        env.pop(name, None)
    env["VGPU_PROBE_HEAP_CHECKPOINTS"] = "1"
    observer_env = dict(env, VGPU_PROBE_HEAP_DEFAULT="1")
    target_env = env.copy()
    if args.graph:
        target_env["VGPU_PROBE_HEAP_GRAPH"] = "1"
    if args.pause_handoff:
        target_env["VGPU_TEST_HEAP_HANDOFF_PAUSE"] = "1"
    if args.lose_backing_sample:
        target_env["VGPU_TEST_HEAP_HANDOFF_SAMPLE_LOSS"] = "1"
    if args.heap_bytes is not None:
        target_env["VGPU_PROBE_HEAP_BYTES"] = str(args.heap_bytes)
    common = [args.probe, args.cubin]
    initial = "before setter"
    with ExitStack() as stack:
        vulkan = None
        if args.vulkan_peer:
            vulkan = Probe([args.vulkan_peer, "-", "mixed"], env, "vulkan")
            stack.callback(vulkan.close)
            vulkan.until("mixed: ready")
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

        def shared_view(stage, already_paused=False):
            lines = [] if already_paused else target.checkpoint(stage)
            used, room, quota = target.view(stage)
            equal(f"{stage} target quota", quota, args.quota_bytes)
            observer_now, observer_room, _ = observer.view(initial)
            equal(f"{stage} observer residency", observer_now, observer_used)
            equal(f"{stage} shared headroom", observer_room, room)
            return used, room, lines

        def check_admission(label, size, expected):
            before = observer.view(initial)
            equal(label, observer.allocate(size), expected)
            equal(f"{label} restored observer view", observer.view(initial), before)

        def kill_and_recover():
            target.process.kill()
            deadline = time.monotonic() + 5
            while True:
                restored = observer.view(initial)[1]
                if restored == idle_room or time.monotonic() >= deadline:
                    equal("headroom recovered after owner SIGKILL", restored, idle_room)
                    break
                time.sleep(0.01)
            equal("owner killed without context teardown", target.process.wait(timeout=5), -9)
            check_admission("allocation after owner death", idle_room - (32 << 20), 0)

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
        if args.kill_owner == "reserved":
            kill_and_recover()
            return
        target.command("next")
        before_use, use_room, _ = shared_view("before first use")
        equal("module and capture charge", set_room - use_room, before_use - after_set)
        external_release = 0
        if args.interleave_backing_bytes is not None:
            # Keep a margin for the competing allocation's own driver overhead.
            margin = 32 << 20
            unreserved_room = use_room + args.reservation_bytes
            expected_room = unreserved_room - args.interleave_backing_bytes
            if expected_room <= margin or args.interleave_backing_bytes <= 2 * margin:
                raise RuntimeError("insufficient headroom to distinguish the admission outcomes")
            larger = expected_room + margin
            smaller = expected_room - margin
            if abs(use_room - larger) < margin:
                raise RuntimeError("pre-use reservation is too close to the competing admission boundary")
            check_admission("competing large allocation before use", larger, 0 if larger < use_room else 2)
            if vulkan:
                vulkan.command(f"deny {larger}")
                vulkan.until("mixed: rejected")
        target.command("next")
        if args.pause_handoff:
            target.until("handoff: driver returned")
            if vulkan:
                vulkan.command("free")
                vulkan.until("mixed: entering release")
                vulkan.expect_blocked()
            waiting_size = larger if args.pause_handoff == "large" else smaller
            observer.command(f"alloc {waiting_size}")
            observer.until("admission: entering" if args.real_ledger else "handoff: allocation waiting")
            observer.expect_blocked()
            target.command("publish")
            target.until("handoff: published")
            if vulkan:
                vulkan.until("mixed: released")
                external_release = 16 << 20
            equal(
                f"queued {args.pause_handoff} allocation after publication",
                observer.allocation_result(waiting_size),
                2 if args.pause_handoff == "large" else 0,
            )
        if args.interleave_backing_bytes is not None:
            if args.lose_backing_sample:
                target.until("handoff: backing sample unavailable")
            target.checkpoint("after first use")
            check_admission("competing large allocation after backing", larger, 2)
            check_admission(
                "competing small allocation after backing",
                smaller,
                2 if args.lose_backing_sample else 0,
            )
        used, backed_room, _ = shared_view(
            "after first use", already_paused=args.interleave_backing_bytes is not None
        )
        growth = used - before_use
        equal("first use increased residency", growth > 0, not args.unused)
        if args.interleave_backing_bytes is not None:
            equal("backing growth used for competing admissions", growth, args.interleave_backing_bytes)
        if args.max_backing_overhead_bytes is not None and not args.unused:
            ceiling = effective + args.max_backing_overhead_bytes
            if growth > ceiling:
                raise RuntimeError(f"first backing {growth} exceeds measured ceiling {ceiling}")
            print(f"first backing: {growth}, effective limit: {effective}, ceiling: {ceiling}")
        consumed = 0 if args.unused or args.lose_backing_sample else args.reservation_bytes
        if args.real_ledger and args.lose_backing_sample:
            equal("uncertain ledger reports no available room", backed_room, 0)
        else:
            equal("first-use net charge", use_room - backed_room, growth - consumed - external_release)
        if args.lose_backing_sample:
            if args.kill_owner == "uncertain":
                kill_and_recover()
                return
            target.command("retry sample")
            target.until("retry complete")
            recovered_used, recovered_room, _ = shared_view("after first use", already_paused=True)
            equal("recovery residency", recovered_used, used)
            if args.real_ledger:
                equal("recovered room reflects only backing", recovered_room, use_room + args.reservation_bytes - growth)
            else:
                equal("recovered reservation exactly once", recovered_room - backed_room, args.reservation_bytes)
            check_admission("competing large allocation after recovery", larger, 2)
            check_admission("competing small allocation after recovery", smaller, 0)
            target.command("retry sample")
            target.until("retry complete")
            equal("second recovery unchanged headroom", observer.view(initial)[1], recovered_room)
        target.command("next")
        target.checkpoint("after context destroy")
        _, restored, _ = observer.view(initial)
        equal("headroom after target context destroy", restored, idle_room + external_release)
        target.finish()
        _, restored, _ = observer.view(initial)
        equal("headroom after target exit", restored, idle_room + external_release)
        for stage in ("after setter", "before first use", "after first use", "after context destroy"):
            observer.command("next")
            observer.checkpoint(stage)
        observer.finish()
        if vulkan:
            vulkan.finish()


if __name__ == "__main__":
    main()
