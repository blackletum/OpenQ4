#!/usr/bin/env python3
"""The Vulkan render thread (r_vkRenderThread 1 and 2) has to draw what mode 0 draws.

One client per mode stops the game at the same tic, takes captures, changes the
window size several times and restarts the renderer. Every capture must be the
same bytes in all modes, the thread must have carried the frames it claims, and
validation must stay silent.

Native Wayland on Linux, with a compositor that has no screen:
  weston --backend=headless --renderer=pixman --socket=openq4-test --idle-time=0 &
  WAYLAND_DISPLAY=openq4-test SDL_VIDEODRIVER=wayland python3 \\
    tools/tests/renderer_render_thread_parity.py --binary .install/openQ4-client_x64 \\
    --basepath /games/quake4 --driver wayland
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

import renderer_auto_pbr as client

ROOT = Path(__file__).resolve().parents[2]
SIZES = ((800, 450), (512, 384), (960, 540), None)  # None: back to the starting size
STATS = re.compile(r"Render thread: enabled=(\d) running=(\d) threaded=(\d+) inline=(\d+) .*?completed=(\d+)\s*\n"
                   r"Render thread overlap: mode=(\d) frontEndsWhileBusy=(\d+)")


def shots(poses: list[str]) -> list[str]:
    return [f"view{i}" for i in range(len(poses))] + [f"size{i}" for i in range(len(SIZES))] + ["restarted"]


def script(poses: list[str], args: argparse.Namespace) -> list[str]:
    # The game runs one tic a frame, so every mode stops at the same moment.
    lines = ["god", "notarget", "noclip", "wait 200", "g_stopTime 1", "wait 20", "renderThreadStats reset"]
    for index, pose in enumerate(poses):
        lines += [f"setviewpos {pose}", "wait 60", *client.shot(f"view{index}")]
    for index, size in enumerate(SIZES):
        width, height = size or (args.width, args.height)
        lines += [f"set r_customWidth {width}", f"set r_customHeight {height}", f"set r_windowWidth {width}",
                  f"set r_windowHeight {height}", "vid_restart partial", "wait 40", *client.shot(f"size{index}")]
    return lines + ["renderThreadStats", "vid_restart", "wait 60", *client.shot("restarted"),
                    "renderThreadStats", "echo PARITY_COMPLETE", "wait 3", "quit"]


def picture_size(path: Path) -> tuple[int, int]:
    header = path.read_bytes()[:24]
    return int.from_bytes(header[16:20], "big"), int.from_bytes(header[20:24], "big")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--basepath")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/render-thread-parity")
    parser.add_argument("--map", default="game/hangar1")
    parser.add_argument("--pose", action="append", metavar="'X Y Z PITCH YAW ROLL'")
    parser.add_argument("--modes", type=int, nargs="+", default=[0, 1, 2])
    parser.add_argument("--driver", help="fail unless SDL reports this video driver, and show the window (Wayland never draws a hidden one)")
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--height", type=int, default=360)
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--timeout", type=int, default=900)
    args = parser.parse_args()
    args.output = args.output.resolve()  # the client runs in its own folder
    poses = args.pose or list(client.SCENES.get(args.map, {}).values())
    if not poses:
        parser.error("this map needs a --pose")
    report: dict = {}
    failures: list[str] = []
    for mode in args.modes:
        out = args.output / f"mode{mode}"
        cvars = {"bse_enabled": 0, "r_vkRenderThread": mode, "r_hiddenWindow": int(not args.driver),
                 **dict(pair.split("=", 1) for pair in args.set)}
        code, text = client.run_client(args, out, "vk", args.map, script(poses, args), cvars=cvars)
        driver = re.search(r"current video driver: (\S+)", text)
        stats = [[int(value) for value in found] for found in STATS.findall(text)]
        entry = report[f"mode{mode}"] = {
            "exit": code, "driver": driver.group(1) if driver else None, "stats": stats,
            "device": next(iter(re.findall(r"^.*(?:llvmpipe|GeForce|Radeon|Intel).*$", text, re.M)), "").strip()[:120],
            "shots": {name: client.digest(client.picture(out, name)) for name in shots(poses)}}
        failures += [f"mode {mode}: {line}" for line in client.bad_lines(text)[:8]]
        if code != 0 or "PARITY_COMPLETE" not in text:
            failures.append(f"mode {mode}: the client did not finish (exit {code})")
        if args.driver and entry["driver"] != args.driver:
            failures.append(f"mode {mode}: SDL used {entry['driver']}, not {args.driver}")
        if len(stats) != 2 or any(row[5] != mode for row in stats):
            failures.append(f"mode {mode}: the status command did not report twice: {stats}")
        elif mode and any(row[2] == 0 or row[2] < row[3] for row in stats):
            failures.append(f"mode {mode}: the thread did not carry most frames: {stats}")
        elif mode == 2 and stats[0][6] == 0:
            failures.append(f"mode 2: no front end overlapped the thread: {stats}")
        for index, size in enumerate(SIZES):
            path = client.picture(out, f"size{index}")
            if path.is_file() and picture_size(path) != (size or (args.width, args.height)):
                failures.append(f"mode {mode}: size{index} is {picture_size(path)}, asked for {size}")
    first = report[f"mode{args.modes[0]}"]["shots"]
    failures += [f"mode {args.modes[0]}: no capture {name}" for name, value in first.items() if value == "missing"]
    if len({first[f"view{i}"] for i in range(len(poses))}) < len(poses):
        failures.append("the views draw the same picture")
    for mode in args.modes[1:]:
        for name, value in report[f"mode{mode}"]["shots"].items():
            if value != first[name]:
                reference, other = (client.picture(args.output / f"mode{m}", name) for m in (args.modes[0], mode))
                detail = client.difference(reference, other) if reference.is_file() and other.is_file() else value
                failures.append(f"mode {mode}: {name} differs from mode {args.modes[0]}: {detail}")
    print(json.dumps({"modes": report, "failures": failures}, indent=2))
    print(f"renderer_render_thread_parity: {'FAIL' if failures else 'PASS'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
