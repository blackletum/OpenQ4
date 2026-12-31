#!/usr/bin/env python3
"""Parallel recording, async compute and clustered lighting must draw what the plain path draws.

These Vulkan paths (VK-09) spread one frame over worker threads, a second GPU
queue or a different lighting pass. This stops the game in a real map, draws
each view with every path off, with each path alone and with all of them, and
then again through window resizes and a renderer restart. For every capture it
checks

  work      the counters of rendererVulkanMemoryInfo and
            rendererVulkanClusteredInfo: a path that is on did its work, one
            that is off did none, and nothing fell back for lack of room
  picture   the difference from the plain path, which is drawn a second time at
            the end of each view to show how still the scene really is
  layer     no validation message, with synchronization and thread checks on

with 0 and 4 samples and with mapped and stencil shadows, one client each. A GPU
without a compute queue of its own must submit nothing there, so the same script
serves an RTX card, an Intel iGPU and llvmpipe on Windows, Linux and FreeBSD.

  python tools/tests/renderer_vulkan_vk09_parity.py --basepath "/games/Quake 4"
  python tools/tests/renderer_vulkan_vk09_parity.py --self-test    # no game, no GPU

Native Wayland on Linux, with a compositor that has no screen (--driver shows
the window, because Wayland never draws a hidden one):
  weston --backend=headless --renderer=pixman --socket=openq4-test --idle-time=0 &
  WAYLAND_DISPLAY=openq4-test SDL_VIDEODRIVER=wayland python3 \\
    tools/tests/renderer_vulkan_vk09_parity.py --basepath /games/quake4 --driver wayland
Layer 1.3.275 (Ubuntu 24.04) needs --validation 1 there: once frames are
presented, its synchronization check also names work from four and more frames
back, which the fence of the frame slot has long waited for. 1.4.313 does not.
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import re
import sys
import tempfile

import renderer_auto_pbr as client

ROOT = Path(__file__).resolve().parents[2]

# x y z pitch yaw roll: open ground under a large sky light with many surfaces,
# and a hall whose 55 point lights cast shadows.
SCENES = {
    "game/airdefense1": ("10324 -6964 420 12 0 0", "9400 -6700 72 0 90 0"),
    "game/hub2": ("3568 -5780 -296 0 0 0", "4880 -8240 -240 0 90 0"),
}
SIZES = ((800, 450), (512, 384), None)			# None: back to the starting size
SHADOWS = {"mapped": 1, "stencil": 0}			# r_useShadowMap

PATHS = ("parallel", "async", "clustered")
CONFIGS: dict[str, tuple[str, ...]] = {
    "base": (), "parallel": ("parallel",), "async": ("async",), "clustered": ("clustered",), "all": PATHS,
    "control": (),								# base again
}
# 2 is "always" where clustered lighting picks views by itself, and reads as on
# where it is a plain switch.
SWITCHES = {
    "parallel": {"r_vkParallelRecord": (0, 1)},
    "async": {"r_vkAsyncCompute": (0, 1)},
    "clustered": {"r_vkClusteredForwardPlus": (0, 2)},
}
SETTINGS = {
    "bse_enabled": 0,							# effects follow the wall clock
    "r_shadows": 1, "r_shadowMapPointLights": 1, "r_shadowMapProjectedLights": 1,
    # 384 draws is where threads pay off; correctness needs no such crowd
    "r_vkParallelRecordMinDraws": 2, "r_vkParallelRecordMaxWorkers": 4,
    "r_ssao": 1, "r_vkAsyncComputeSSAO": 1, "r_vkAsyncComputeSkinning": 1, "r_vkAsyncComputeRT": 1,
    "r_vkClusteredAsyncCompute": 1, "r_rayTracing": 0, "r_motionBlur": 0, "r_volumetricLighting": 0,
}


@dataclass(frozen=True)
class Limit:
    """What a path may change: every pixel by `peak`, or the picture as a whole by `mean` and `psnr`."""
    peak: int
    mean: float = 0.0							# mean difference of a channel, of 255
    psnr: float = math.inf


# Threads and queues only reorder the same work. Clustered lighting evaluates
# the same lights in another shader, so it is held to a mean instead.
SAME = Limit(1)
CLUSTERED = Limit(1, 0.5, 38.0)
STILL = Limit(2, 0.05, 55.0)					# base against base: more, and the scene proves nothing

MARKER = "VK09_CAPTURE"
VALIDATION = re.compile(r"Vulkan: validation checks level=(\d) sync=(\w+) threads=(\w+)")
MESSAGES = ("Vulkan validation:", "SYNC-HAZARD", "UNASSIGNED-Threading", "VK_ERROR_DEVICE_LOST")
PAIR = re.compile(r"(\w+)=(\d+)")
FIELD = re.compile(r"(\w+)\(([^()]*)\)|(\w+)=(\d+)(?:\(([^()]*)\))?")


# ---------------------------------------------------------------------------
# What the client printed


def fields(line: str) -> dict[str, int]:
    """name=1 as name, group(name=1) as group.name, name=1(part=2) as name and name.part."""
    values: dict[str, int] = {}
    for group, inside, name, value, detail in FIELD.findall(line):
        if name:
            values[name] = int(value)
        values.update({f"{group or name}.{key}": int(number) for key, number in PAIR.findall(inside or detail)})
    return values


def counters(text: str) -> dict[str, dict[str, int]]:
    """The first report of each path in this part of the log."""
    found: dict[str, dict[str, int]] = {}
    lines = text.splitlines()
    for index, line in enumerate(lines):
        for name, prefix, span in (("parallel", "Vulkan parallel secondary recording:", 1),
                                   ("async", "Vulkan async compute:", 1),
                                   ("clustered", "Vulkan Clustered Forward+:", 4)):
            if prefix in line and name not in found:
                found[name] = fields("\n".join([line.split(prefix, 1)[1], *lines[index + 1:index + span]]))
    return found


def captures(text: str) -> dict[str, dict[str, dict[str, int]]]:
    parts = re.split(rf"^.*{MARKER} (\S+)\s*$", text, flags=re.M)
    return {label: counters(body) for label, body in zip(parts[1::2], parts[2::2])}


# ---------------------------------------------------------------------------
# Pictures, without a library: this has to run on a bare FreeBSD or CI host


def read_picture(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    if len(data) < 18 or data[1] != 0 or data[2] != 2 or data[16] not in (24, 32):
        raise ValueError(f"{path.name}: not an uncompressed TGA picture")
    width, height, step = data[12] | data[13] << 8, data[14] | data[15] << 8, data[16] // 8
    start = 18 + data[0]
    body = data[start:start + width * height * step]
    if len(body) != width * height * step or not body:
        raise ValueError(f"{path.name}: truncated picture")
    if step == 4:
        body = b"".join(body[i:i + 3] for i in range(0, len(body), 4))
    return width, height, body


def difference(a: tuple[int, int, bytes], b: tuple[int, int, bytes]) -> dict[str, float]:
    if a[:2] != b[:2]:
        return {"max": 255, "mean": 255.0, "psnr": 0.0, "over2": a[0] * a[1]}
    if a[2] == b[2]:
        return {"max": 0, "mean": 0.0, "psnr": math.inf, "over2": 0}
    delta = bytes(abs(x - y) for x, y in zip(a[2], b[2]))
    levels = Counter(delta)
    square = sum(level * level * count for level, count in levels.items()) / len(delta)
    return {"max": max(levels), "mean": round(sum(level * count for level, count in levels.items()) / len(delta), 4),
            "psnr": round(10 * math.log10(255 * 255 / square), 2),
            "over2": sum(1 for i in range(0, len(delta), 3) if max(delta[i:i + 3]) > 2)}


def within(limit: Limit, measured: dict[str, float], noise: dict[str, float] | None = None) -> bool:
    """Inside the limit, or no further off than twice what the scene does by itself."""
    if measured["max"] <= limit.peak or measured["mean"] <= limit.mean and measured["psnr"] >= limit.psnr:
        return True
    return noise is not None and noise["max"] > 0 and measured["max"] <= 2 * noise["max"] \
        and measured["mean"] <= 2 * noise["mean"] and measured["over2"] <= 2 * noise["over2"]


# ---------------------------------------------------------------------------
# Judgement


def judge_work(label: str, paths: tuple[str, ...], found: dict[str, dict[str, int]], notes: set[str]) -> list[str]:
    missing = [name for name in PATHS if name not in found]
    if missing:
        return [f"{label}: no counters for {', '.join(missing)}"]
    parallel, compute, clustered = (found[name] for name in PATHS)
    problems = []

    def check(passed: bool, text: str) -> None:
        if not passed:
            problems.append(f"{label}: {text}")

    if "parallel" in paths:
        check(parallel["secCmds"] > 0, f"parallel recording made no secondary command buffer (active={parallel['active']}, "
              f"pools={parallel['pools']})")
        check(parallel["fallbacks.cap"] == 0, f"{parallel['fallbacks.cap']} passes found no free command buffer")
    else:
        check(parallel["secCmds"] == 0, f"parallel recording is off and made {parallel['secCmds']} command buffers")
    if "async" in paths and compute["dedicatedQueue"]:
        check(compute["submits"] > 0, "the compute queue got no work")
        check(compute["ssao"] > 0, "ambient occlusion did not run on the compute queue")
        check(compute["ssao.dirty"] * 10 <= compute["ssao"],
              f"{compute['ssao.dirty']} of {compute['ssao']} ambient occlusion results came too late")
        # A forgotten wait rarely shows: the other queue is mostly done in time, and
        # the layer cannot order timeline semaphores. Each signal has its one wait.
        check(compute["timeline.wait"] >= compute["timeline.sig"] > 0, f"the queues signalled each other "
              f"{compute['timeline.sig']} times and waited {compute['timeline.wait']} times")
    else:
        if "async" in paths:
            notes.add("no compute queue of its own: async compute must fall back to the graphics queue")
        check(compute["submits"] == 0, f"{compute['submits']} submits to the compute queue, wanted none")
    if "clustered" not in paths:
        check(clustered["views.clustered"] == 0, f"clustered lighting is off and drew {clustered['views.clustered']} views")
    elif clustered["available"]:
        check(clustered["enabled"] > 0 and clustered["views.clustered"] > 0, "clustered lighting drew no view")
    else:
        notes.add("clustered lighting is unavailable on this device")
        check(clustered["views.clustered"] == 0, "clustered lighting is unavailable and drew views")
    return problems


def limit_for(paths: tuple[str, ...]) -> Limit:
    return CLUSTERED if "clustered" in paths else SAME


def judge_pictures(label: str, shots: dict[str, tuple[int, int, bytes]], report: dict[str, object]) -> list[str]:
    """`shots` holds base, control when it was taken, and the configurations of one view."""
    problems = []
    base = shots["base"]
    if max(base[2]) < 24:
        problems.append(f"{label}: the picture is black")
    noise = difference(base, shots["control"]) if "control" in shots else None
    if "clustered" in shots and "all" in shots:
        # the same lighting with threads and queues added, so nothing may move
        measured = report[f"{label}/all against clustered"] = difference(shots["clustered"], shots["all"])
        if not within(SAME, measured, noise):
            problems.append(f"{label}/all: draws something else than clustered lighting alone: {measured}")
    for name, picture in shots.items():
        if name == "base":
            continue
        measured = noise if name == "control" else difference(base, picture)
        report[f"{label}/{name}"] = measured
        limit = STILL if name == "control" else limit_for(CONFIGS[name])
        if not within(limit, measured, None if name == "control" else noise):
            problems.append(f"{label}/{name}: " + ("the scene does not hold still" if name == "control"
                                                 else "draws something else than the plain path") + f": {measured}")
    return problems


def judge_layer(level: int, text: str) -> list[str]:
    problems = [f"validation: {line.strip()[:240]}" for line in text.splitlines()
                if any(token in line for token in MESSAGES)][:8]
    if level:
        states = VALIDATION.findall(text)
        if not states:
            problems.append("validation was asked for and did not start; install the Khronos layer or pass --validation 0")
        elif any(int(found) != level or level > 1 and sync != "on" for found, sync, _ in states):
            problems.append(f"validation did not run the checks of level {level}: {states}")
    return problems


# ---------------------------------------------------------------------------
# Running


def switch(paths: tuple[str, ...]) -> list[str]:
    return [f"set {name} {values[path in paths]}" for path, cvars in SWITCHES.items() for name, values in cvars.items()]


def capture(label: str, config: str, settle: int) -> list[str]:
    name = f"{label}-{config}"
    # quoted, or the console splits the name at its dash
    return [*switch(CONFIGS[config]), f"wait {settle}", "rendererVulkanMemoryInfo reset", "rendererVulkanClusteredInfo reset",
            "wait 8", f'screenshot "screenshots/{name}.tga"', "wait 3", f'echo "{MARKER} {name}"',
            "rendererVulkanMemoryInfo", "rendererVulkanClusteredInfo"]


def plan(poses: list[str]) -> dict[str, tuple[str, ...]]:
    """The views of one client and the configurations drawn in each."""
    views = {f"view{index}": tuple(CONFIGS) for index in range(len(poses))}
    views.update({f"size{index}": ("base", "all") for index in range(len(SIZES))})
    return {**views, "restarted": ("all", "base")}


def script(poses: list[str], args: argparse.Namespace) -> list[str]:
    # One tic a frame: every client stops at the same moment.
    lines = ["god", "notarget", "noclip", "wait 200", "g_stopTime 1", "wait 20"]
    views = plan(poses)
    for index, pose in enumerate(poses):
        lines += [f"setviewpos {pose}", f"wait {args.settle}"]
        for config in views[f"view{index}"]:
            lines += capture(f"view{index}", config, args.settle)
    for index, size in enumerate(SIZES):
        width, height = size or (args.width, args.height)
        # resized with every path busy, so frames in flight meet the new targets
        lines += [*switch(PATHS), "wait 5", f"set r_customWidth {width}", f"set r_customHeight {height}",
                  f"set r_windowWidth {width}", f"set r_windowHeight {height}", "vid_restart partial", f"wait {args.settle}"]
        for config in views[f"size{index}"]:
            lines += capture(f"size{index}", config, args.settle)
    lines += [*switch(PATHS), "wait 5", "vid_restart", "wait 60"]
    for config in views["restarted"]:
        lines += capture("restarted", config, args.settle)
    return lines + ["echo VK09_COMPLETE", "wait 3", "quit"]


def run(args: argparse.Namespace, map_name: str, samples: int, shadows: str, report: dict[str, object]) -> list[str]:
    label = f"{map_name.split('/')[-1]}-{samples}x-{shadows}"
    out = args.output / label
    poses = args.pose or list(SCENES.get(map_name, ()))
    settings = {**SETTINGS, "r_multiSamples": samples, "r_useShadowMap": SHADOWS[shadows], "r_vkValidation": args.validation,
                "r_hiddenWindow": int(not args.driver), **({"r_vkDevice": args.device} if args.device is not None else {}),
                **dict(pair.split("=", 1) for pair in args.set)}
    code, text = client.run_client(args, out, "vk", map_name, script(poses, args), cvars=settings)
    problems = judge_layer(args.validation, text)
    problems += [line for line in client.bad_lines(text) if not any(token in line for token in MESSAGES)][:8]
    if code != 0 or "VK09_COMPLETE" not in text:
        problems.append(f"the client did not finish (exit {code})")
    driver = re.search(r"current video driver: (\S+)", text)
    if args.driver and (driver is None or driver.group(1) != args.driver):
        problems.append(f"SDL used {driver.group(1) if driver else 'no driver'}, not {args.driver}")
    device = re.search(r"^Vulkan selected device: (.+?)\s*$", text, re.M)
    found, notes, pictures = captures(text), set(), {}
    for view, configs in plan(poses).items():
        shots = {}
        for config in configs:
            name = f"{view}-{config}"
            problems += judge_work(name, CONFIGS[config], found.get(name, {}), notes)
            try:
                shots[config] = read_picture(out / "baseoq4/screenshots" / f"{name}.tga")
            except (OSError, ValueError) as error:
                problems.append(f"{name}: no picture: {error}")
        if "base" in shots:
            problems += judge_pictures(view, shots, pictures)
    report[label] = {"exit": code, "device": device.group(1) if device else None, "notes": sorted(notes),
                     "pictures": pictures, "work": found, "problems": problems}
    print(f"{'FAIL' if problems else 'ok  '} {label} on {device.group(1) if device else 'no device'}" + "".join(f"\n       {line}" for line in [*sorted(notes), *problems]), flush=True)
    return [f"{label}: {line}" for line in problems]


# ---------------------------------------------------------------------------
# Self-test


def printed(source: str, start: str, values: dict[str, int]) -> str:
    """The engine's own format string, filled in: `values` by the name before the conversion, the rest 0."""
    begin = source.index(f'"{start}')
    literal = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', source[begin:source.index(",\n", begin)])).replace("\\n", "\n")

    def number(match: re.Match[str]) -> str:
        return f"{match[1]}={values.pop(match[1], 0)}"

    text = re.sub(r"(\w+)=%(?:llu|u|d)", number, literal)
    if values:
        raise AssertionError(f"{start} no longer prints {sorted(values)}")
    return re.sub(r"%(?:llu|u|d)", "0", text).replace("%.2f", "1.00")


def self_test() -> None:
    device = (ROOT / "src/renderer/Vulkan/VulkanDevice.cpp").read_text(encoding="utf-8")
    lighting = (ROOT / "src/renderer/Vulkan/vk_ClusteredLighting.cpp").read_text(encoding="utf-8")

    def report(paths: tuple[str, ...], queue: int = 1, available: int = 1, **changed: int) -> dict[str, dict[str, int]]:
        parallel, compute, clustered = (name in paths for name in PATHS)
        values = {"secCmds": 48 * parallel, "cap": 0, "submits": 9 * compute * queue, "dirty": 0,
                  "sig": 18 * compute * queue, "wait": 18 * compute * queue, "clustered": 8 * clustered * available,
                  **changed}
        text = printed(device, "Vulkan parallel secondary recording:", {"active": int(parallel), "pools": 4, "secCmds": values["secCmds"],
                                                                      "cap": values["cap"]})
        text += printed(device, "Vulkan async compute:", {"active": int(compute), "dedicatedQueue": queue, "submits": values["submits"],
                                                        "dirty": values["dirty"], "sig": values["sig"], "wait": values["wait"]})
        # "ssao" and "clustered" name a switch or a total as well as the count that matters
        text = re.sub(r"ssao=0\(", f"ssao={values.get('ssao', values['submits'])}(", text)
        text += printed(lighting, "Vulkan Clustered Forward+:", {"enabled": 2 * clustered, "available": available})
        text = text.replace("views(clustered=0", f"views(clustered={values['clustered']}")
        return captures(f"start\nPrinted by an echo: {MARKER} x\n{text}")["x"]

    def problems(paths: tuple[str, ...], found: dict[str, dict[str, int]]) -> list[str]:
        return judge_work("x", paths, found, set())

    def expect(count: int, got: list[str], what: str) -> None:
        if len(got) != count:
            raise AssertionError(f"self-test: {what}: wanted {count} problem(s), got {got}")

    for paths in {tuple(paths) for paths in CONFIGS.values()}:
        expect(0, problems(paths, report(paths)), f"{paths} at work")
        expect(0, problems(paths, report(paths, queue=0)), f"{paths} without a compute queue")
        expect(0, problems(paths, report(paths, available=0)), f"{paths} without clustered lighting")
    expect(1, problems(("parallel",), report(("parallel",), secCmds=0)), "parallel recording that never started")
    expect(1, problems(("parallel",), report(("parallel",), cap=3)), "parallel recording out of command buffers")
    expect(1, problems((), report((), secCmds=5)), "parallel recording that cannot be switched off")
    expect(2, problems(("async",), report(("async",), submits=0)), "an idle compute queue")
    expect(1, problems(("async",), report(("async",), ssao=0)), "a compute queue without ambient occlusion")
    expect(1, problems(("async",), report(("async",), dirty=4)), "late ambient occlusion")
    expect(1, problems(("async",), report(("async",), wait=9)), "a queue that does not wait for the other")
    expect(1, problems(("async",), report(("async",), queue=0, submits=2)), "submits without a queue")
    expect(1, problems((), report((), submits=2)), "async compute that cannot be switched off")
    expect(1, problems(("clustered",), report(("clustered",), clustered=0)), "clustered lighting that drew nothing")
    expect(1, problems((), report((), clustered=2)), "clustered lighting that cannot be switched off")
    expect(1, problems((), {}), "a client that printed nothing")

    checks = printed(device, "Vulkan: validation checks", {"level": 3}).replace("sync=%s threads=%s", "sync=on threads=on")
    expect(0, judge_layer(3, checks), "a layer at work")
    expect(1, judge_layer(2, checks), "a layer at another level")
    expect(1, judge_layer(3, checks.replace("sync=on", "sync=unavailable")), "a layer without synchronization checks")
    expect(1, judge_layer(3, ""), "a missing layer")
    expect(0, judge_layer(0, ""), "a run without the layer")
    expect(1, judge_layer(0, "WARNING: Vulkan validation: SYNC-HAZARD-WRITE-AFTER-READ"), "a message")

    with tempfile.TemporaryDirectory() as folder:
        def picture(change=lambda pixels: None, step: int = 3) -> tuple[int, int, bytes]:
            pixels = bytearray((x * 7 + y * 3 + channel * 40) % 200 + 20 for y in range(45) for x in range(80) for channel in range(3))
            change(pixels)
            body = bytes(pixels) if step == 3 else b"".join(bytes(pixels[i:i + 3]) + b"\xff" for i in range(0, len(pixels), 3))
            path = Path(folder) / "picture.tga"
            path.write_bytes(bytes((0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 80, 0, 45, 0, 8 * step, 0)) + body)
            return read_picture(path)

        def one(pixels: bytearray) -> None:
            pixels[300] += 1

        def spot(pixels: bytearray) -> None:		# one object missing
            for y in range(20, 24):
                pixels[y * 240 + 30:y * 240 + 42] = bytes(12)

        def shade(pixels: bytearray) -> None:		# a light evaluated a little differently
            for index in range(0, len(pixels), 6):
                pixels[index] += 2

        def black(pixels: bytearray) -> None:
            pixels[:] = bytes(len(pixels))

        base = picture()
        if picture(step=4) != base:
            raise AssertionError("self-test: a picture with alpha reads differently")
        for what, shots, count in (
                ("identical", {"parallel": base, "all": base}, 0), ("one step on one pixel", {"parallel": picture(one)}, 0),
                ("an object missing", {"parallel": picture(spot), "async": picture(spot), "clustered": picture(spot)}, 3),
                ("a light shaded otherwise", {"clustered": picture(shade)}, 0), ("and by threads", {"parallel": picture(shade)}, 1),
                ("threads that change clustered lighting", {"clustered": base, "all": picture(shade)}, 1),
                ("another size", {"async": (45, 80, base[2])}, 1)):
            expect(count, judge_pictures("x", {"base": base, "control": base, **shots}, {}), what)
        expect(2, judge_pictures("x", {"base": base, "control": picture(spot), "parallel": picture(lambda p: p.reverse())}, {}), "a moving scene")
        expect(1, judge_pictures("x", {"base": picture(black), "all": picture(black)}, {}), "a black screen")

    lines = script(["0 0 0 0 0 0"], argparse.Namespace(width=640, height=360, settle=1))
    wanted = [f"{view}-{config}" for view, configs in plan(["0 0 0 0 0 0"]).items() for config in configs]
    # what the console prints of the quoted echo lines, read back as from a log
    log = "\n".join(line.split('"')[1] for line in lines if line.startswith(f'echo "{MARKER}'))
    if list(captures(log)) != wanted or len(set(wanted)) != len(wanted):
        raise AssertionError("self-test: the script does not take the captures that are judged")
    for path, cvars in SWITCHES.items():
        for name in cvars:
            if f'idCVar {name}( "{name}"' not in device + lighting:
                raise AssertionError(f"self-test: {path} is switched by {name}, which the renderer does not have")
    print(f"renderer_vulkan_vk09_parity: self-test ok ({len(wanted)} captures for each view)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--self-test", action="store_true", help="check the parser, the limits and the judgement; needs no game")
    parser.add_argument("--binary", type=Path, help="client executable (default: the one staged in .install)")
    parser.add_argument("--basepath", default=os.environ.get("OPENQ4_QUAKE4_BASEPATH"), help="Quake 4 installation")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/vk09-parity")
    parser.add_argument("--map", action="append", dest="maps", metavar="MAP")
    parser.add_argument("--pose", action="append", metavar="'X Y Z PITCH YAW ROLL'", help="replaces the views of the map")
    parser.add_argument("--samples", type=int, nargs="+", default=[0, 4], choices=(0, 2, 4, 8))
    parser.add_argument("--shadows", nargs="+", default=list(SHADOWS), choices=tuple(SHADOWS))
    parser.add_argument("--validation", type=int, default=3, choices=(0, 1, 2, 3), help="r_vkValidation")
    parser.add_argument("--device", type=int, help="r_vkDevice, for a machine with more than one GPU")
    parser.add_argument("--driver", help="fail unless SDL reports this video driver, and show the window")
    parser.add_argument("--settle", type=int, default=30, help="frames after a change, before its capture")
    parser.add_argument("--width", type=int, default=960)
    parser.add_argument("--height", type=int, default=540)
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--timeout", type=int, default=900, help="seconds for one client")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    maps = args.maps or list(SCENES)
    if not args.pose and any(name not in SCENES for name in maps):
        parser.error("this map needs a --pose")
    if args.binary is None:
        from renderer_gameplay_benchmark import find_client_executable
        args.binary = find_client_executable(ROOT / ".install")
    args.output = args.output.resolve()				# the client runs in its own folder
    report: dict[str, object] = {}
    problems = [line for name in maps for samples in args.samples for shadows in args.shadows
                for line in run(args, name, samples, shadows, report)]
    (args.output / "report.json").write_text(json.dumps(report, indent=1), encoding="utf-8")
    print(f"renderer_vulkan_vk09_parity: {'FAIL' if problems else 'PASS'} ({len(report)} clients, report in {args.output})")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
