#!/usr/bin/env python3
"""Runs an on-device test suite and writes a report with a screenshot per step.

Usage (PlatformIO's Python has pyserial):
  ~/.platformio/penv/bin/python scripts/device_test/run_suite.py smoke [--port /dev/tty.usbmodemXXXX]
  ~/.platformio/penv/bin/python scripts/device_test/run_suite.py smoke --out /tmp/run1

Output: <out>/report.md, <out>/serial.log, <out>/NN-<step>.png
The device must run a MIDAD_TEST_HOOKS build (default and RC envs).
"""

from __future__ import annotations

import argparse
import re
import sys
import time
import traceback
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from midad_device import MidadDevice  # noqa: E402
import suites  # noqa: E402

# Personal readers: destructive steps (delete/rename/settings changes) never run on these.
DAILY_USE_MACS = {"38:44:be:e1:d8:40"}  # X3

# Below this the X3/X4 start refusing chapter builds and TLS; treat as a failure.
MIN_FREE_HEAP = 30_000
MIN_MAX_ALLOC = 12_000


class Step:
    def __init__(self, runner: "Runner", index: int, name: str):
        self.runner = runner
        self.index = index
        self.name = name
        self.notes: list[str] = []


class Runner:
    def __init__(self, dev: MidadDevice, out: Path, allow_destructive: bool):
        self.dev = dev
        self.out = out
        self.allow_destructive = allow_destructive
        self.results: list[dict] = []
        self.baseline_heap: int | None = None

    def step(self, name: str, fn, expect: str | None = None, shot: bool = True) -> bool:
        index = len(self.results) + 1
        incidents_before = len(self.dev.incidents)
        result = {"n": index, "name": name, "ok": True, "notes": [], "shot": None, "state": None}
        try:
            note = fn(self.dev)
            if isinstance(note, str):
                result["notes"].append(note)
            if expect:
                self.dev.wait_for_activity(expect)
            st = self.dev.state()
            result["state"] = st
            if self.baseline_heap is None and st.activity == "Home":
                self.baseline_heap = st.free_heap
            if st.free_heap < MIN_FREE_HEAP:
                result["ok"] = False
                result["notes"].append(f"free heap {st.free_heap} < {MIN_FREE_HEAP}")
            if st.max_alloc < MIN_MAX_ALLOC:
                result["ok"] = False
                result["notes"].append(f"largest block {st.max_alloc} < {MIN_MAX_ALLOC}")
            if shot:
                safe = "".join(c if c.isalnum() else "-" for c in name.lower()).strip("-")
                result["shot"] = self.dev.screenshot(self.out / f"{index:02d}-{safe}.png").name
        except Exception as err:  # noqa: BLE001 - report every failure, keep going
            result["ok"] = False
            result["notes"].append(f"{type(err).__name__}: {err}")
            if not isinstance(err, (AssertionError, TimeoutError)):
                result["notes"].append(traceback.format_exc(limit=3))
        new_incidents = self.dev.incidents[incidents_before:]
        for inc in new_incidents:
            if inc.kind != "expected-restart":
                result["ok"] = False
            result["notes"].append(f"{inc.kind.upper()}: {inc.line}")
        self.results.append(result)
        mark = "PASS" if result["ok"] else "FAIL"
        st = result["state"]
        where = f"{st.activity} heap={st.free_heap} max={st.max_alloc}" if st else "-"
        print(f"[{mark}] {index:02d} {name}  ({where})")
        for note in result["notes"]:
            print(f"       {note}")
        return result["ok"]

    def write_report(self, suite: str) -> Path:
        passed = sum(r["ok"] for r in self.results)
        lines = [
            f"# Midad device test: {suite}",
            "",
            f"- When: {datetime.now():%Y-%m-%d %H:%M}",
            f"- Port: {self.dev.port}",
            f"- Result: {passed}/{len(self.results)} steps passed",
            "",
            "| # | Step | Result | Screen | Free heap | Largest block | Notes |",
            "|---|------|--------|--------|-----------|---------------|-------|",
        ]
        for r in self.results:
            st = r["state"]
            notes = "<br>".join(n.replace("|", "\\|").replace("\n", " ") for n in r["notes"])
            shot = f"[{st.activity if st else '-'}]({r['shot']})" if r["shot"] else (st.activity if st else "-")
            lines.append(
                f"| {r['n']} | {r['name']} | {'PASS' if r['ok'] else '**FAIL**'} | {shot} | "
                f"{st.free_heap if st else '-'} | {st.max_alloc if st else '-'} | {notes} |"
            )
        perf = getattr(self.dev, "perf", None)
        if perf:
            lines += ["", "## Timing (press to screen finished updating)", "",
                      "| Action | Median | Runs |", "|---|---|---|"]
            for label, med, samples in perf:
                lines.append(f"| {label} | {med:.0f} ms | {', '.join(f'{x:.0f}' for x in samples)} |")
        ebooks_log = getattr(self, "ebooks_log", None)
        if ebooks_log:
            lines += ["", "## Library log lines", "", "```", *ebooks_log, "```"]
        path = self.out / "report.md"
        path.write_text("\n".join(lines) + "\n", encoding="utf-8")
        return path


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("suite", choices=sorted(suites.SUITES))
    parser.add_argument("--port")
    parser.add_argument("--out", type=Path)
    parser.add_argument(
        "--allow-destructive",
        action="store_true",
        help="run steps that delete/rename files or change settings (never on the daily-use X3)",
    )
    args = parser.parse_args()

    out = args.out or Path("device-test-runs") / f"{args.suite}-{datetime.now():%Y%m%d-%H%M%S}"
    out.mkdir(parents=True, exist_ok=True)
    dev = MidadDevice(args.port, log_path=out / "serial.log")
    try:
        dev.drain(1.0)
        try:
            dev.command("AWAKE ON")  # no auto-sleep mid-run; cleared by the next restart
        except Exception as err:  # noqa: BLE001 - firmware older than AWAKE
            print(f"AWAKE not supported ({err}); device may auto-sleep")
        mac = dict(re.findall(r"(\w+)=(\S+)", dev.state().raw)).get("mac", "")
        print(f"Device {mac} on {dev.port}")
        if args.allow_destructive and mac.lower() in DAILY_USE_MACS:
            print(f"Refusing --allow-destructive on daily-use device {mac}")
            return 2
        runner = Runner(dev, out, args.allow_destructive)
        start = time.time()
        try:
            suites.SUITES[args.suite](runner)
        except Exception:  # noqa: BLE001 - a broken suite still leaves its report
            traceback.print_exc()
            runner.results.append(
                {"n": len(runner.results) + 1, "name": "suite aborted", "ok": False,
                 "notes": [traceback.format_exc(limit=2)], "shot": None, "state": None}
            )
        report = runner.write_report(args.suite)
        failed = [r for r in runner.results if not r["ok"]]
        print(f"\n{len(runner.results) - len(failed)}/{len(runner.results)} passed in {time.time() - start:.0f}s")
        print(f"Report: {report}")
        return 1 if failed else 0
    finally:
        dev.close()


if __name__ == "__main__":
    sys.exit(main())
