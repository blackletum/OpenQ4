#!/usr/bin/env python3
"""Load a level into a window that shows nothing, lose its textures during play, and require every one back.

The fault this guards against (#259) left a whole level black: a level loaded
while the window was minimized skipped its textures, and no draw asked for them
later. Each case is one staged client on retail maps. It loads --first, minimizes
the window, and changes to --map; the textures the level uses must all be
resident then, while the window is still minimized. It then freezes the scene and

- throws every level texture away (imagePurgeTest all): the draws must get back
  what they need from the queue, not from loads inside a draw, and the picture
  must be the one from before;
- does it again while the next uploads get no staging memory
  (r_vkStagingFailureTest): a failed texture must not count as loaded, and must
  be back once its retry time has passed.

--texture-limit MIB instead loads --map after --first twice under
r_vkTextureMemoryLimit, once with textures kept from the first level and once
without. The kept ones must cost the second level no detail, and neither must the
memory blocks the first level left partly empty: a level that really uses less
than 80% of the limit has no reduced texture. Choose a limit a little above what
the level uses for the first check, and one 30% above it for the second.

Cases cover r_vkRenderThread 0, 1 and 2, no retained textures and the default
amount, textures that have to be decoded again because their generated files are
gone (decode, which must use the workers), and OpenGL, which loads a missing texture when it binds it, as the
control. The window is hidden by default, with its frames going through the
swapchain (r_vkHiddenWindowPresent 1); --visible uses an ordinary one.
Needs the retail game, a GPU and a staged build, so it is not part of CI.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
REPORT = re.compile(r"Image residency: referenced=(\d+) missing=(\d+) wantedByDraws=(\d+) failedUploads=(\d+) reducedToFit=(\d+)")
QUEUE = re.compile(r"Image demand queue: requests=(\d+) served=(\d+) decodedByWorker=(\d+) dropped=\d+ failed=(\d+) refused=(\d+) pending=(\d+)")
FRAMES = re.compile(r"Image demand frames: frames=\d+ workMsec=[\d.]+ longestFrameMsec=([\d.]+) longestWaitMsec=(\d+)")
INSIDE = re.compile(r"Image loads inside a draw: loads=(\d+) msec=([\d.]+) longestMsec=([\d.]+)")
BUDGET = re.compile(r"Vulkan textures: device-local ([\d.]+) \(([\d.]+) free in its blocks\) of ([\d.]+) MiB limit")
FAULT = re.compile(r"VUID-|Validation Error|SYNC-HAZARD|DEVICE_LOST|ERROR:|unknown command", re.I)
CASES = {
    "inline": ("vulkan", {"r_vkRenderThread": 0}),
    "joined": ("vulkan", {"r_vkRenderThread": 1}),
    "overlap": ("vulkan", {"r_vkRenderThread": 2}),
    "overlap-noretention": ("vulkan", {"r_vkRenderThread": 2, "com_levelLoadAssetRetentionMB": 0}),
    "inline-noretention": ("vulkan", {"r_vkRenderThread": 0, "com_levelLoadAssetRetentionMB": 0}),
    "decode": ("vulkan", {"r_vkRenderThread": 2}),
    "opengl": ("gl", {}),
}


def pixels(path: Path) -> tuple[int, int, bytes]:
    """An uncompressed 24 or 32 bit TGA as the engine writes them."""
    data = path.read_bytes()
    assert data[2] == 2 and data[16] in (24, 32), f"{path}: not an uncompressed true-colour TGA"
    width, height, step = data[12] | data[13] << 8, data[14] | data[15] << 8, data[16] // 8
    start = 18 + data[0]
    body = data[start:start + width * height * step]
    return width, height, body if step == 3 else b"".join(body[i:i + 3] for i in range(0, len(body), 4))


def changed_share(first: Path, second: Path, threshold: int = 8) -> float:
    a, b = pixels(first), pixels(second)
    assert a[:2] == b[:2], "captures differ in size"
    if a[2] == b[2]:
        return 0.0
    return sum(abs(x - y) > threshold for x, y in zip(a[2], b[2])) / len(a[2])


def launch(name: str, args: argparse.Namespace, api: str, cvars: dict, first_map: str, scripts: dict[str, list[str]], drop_generated_after: str = "") -> tuple[Path, str, list[str]]:
    """Run one client through the scripts; the one called first.cfg starts with the first map.

    Once the file drop_generated_after exists, the generated textures of the run are deleted.
    """
    save = (args.output / name).resolve()
    shutil.rmtree(save, ignore_errors=True)
    game = save / "baseoq4"
    (game / "logs").mkdir(parents=True)
    for script, lines in scripts.items():
        (game / script).write_text("\n".join(lines) + "\n")
    settings = {
        "fs_savepath": save, "fs_devpath": save, "fs_basepath": args.basepath, "logFile": 2, "logFileName": "logs/openq4.log",
        "r_renderApi": api, "r_hiddenWindow": 0 if args.visible else 1, "r_vkHiddenWindowPresent": 1, "com_hiddenWindowCap": 0,
        "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0, "r_borderlessDefaultMigrated": 1, "r_mode": -1,
        "r_customWidth": 1280, "r_customHeight": 720, "r_windowWidth": 1280, "r_windowHeight": 720, "r_swapInterval": 0,
        "com_maxfps": 0, "net_ip": "127.0.0.1", "net_enableIPv6": 0, "in_mouse": 0, "in_joystick": 0, "in_nograb": 1, "s_noSound": 1,
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": 1, "com_skipLoadingContinue": 1,
        "com_loadingContinueAutoAdvance": 1, "com_allowConsole": 1, "g_autoSkipCinematics": 1, "g_autoScreenshot": 0,
        "sv_cheats": 1, "net_allowCheats": 1, "si_pure": 0, "developer": 1, "g_autoExecAfterMapLoadDelayMs": 0,
        "g_autoExecAfterMapLoad": "first.cfg", "ui_autoJoin": 1, **({"r_vkValidation": 1} if args.validation and api == "vulkan" else {}), **cvars}
    executable = next(path for path in args.runtime.resolve().glob("openQ4-client_x64*") if path.suffix in (".exe", ""))
    command = [str(executable)]
    for key, value in settings.items():
        command += ["+set", key, str(value)]
    problems = []
    with open(save / "stdout.txt", "wb") as output:
        process = subprocess.Popen(command + ["+map", first_map], cwd=executable.parent, stdout=output, stderr=subprocess.STDOUT)
        try:
            if drop_generated_after:
                deadline = time.monotonic() + args.timeout
                while not (game / drop_generated_after).exists() and process.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.5)
                shutil.rmtree(game / "generated", ignore_errors=True)
            code = process.wait(args.timeout)
            if code:
                problems.append(f"exit code {code}")
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            problems.append(f"no exit within {args.timeout} s")
    log_path = game / "logs/openq4.log"
    log = log_path.read_text(encoding="utf-8", errors="replace") if log_path.exists() else ""
    problems += [f"log: {line[:200]}" for line in dict.fromkeys(line for line in log.splitlines() if FAULT.search(line))][:10]
    # an unknown r_renderApi value falls back to the platform's default
    active = re.search(r"^Renderer API: (\w+)", log, re.M)
    if active is None or active[1] != api:
        problems.append(f"ran on {active[1] if active else 'no renderer'}, not {api}")
    if args.validation and "Vulkan: validation enabled" not in log:
        problems.append("the validation layer was not active")
    if "MARK end" not in log:
        problems.append("the scripted session did not finish; see " + str(log_path))
    return game, log, problems


def run_pressure(args: argparse.Namespace) -> list[str]:
    end = ["wait 60", "echo MARK second", "imageResidencyReport", "rendererVulkanMemoryInfo", "listAssetResidency", "echo MARK end", "wait 5", "quit"]
    scripts = {"first.cfg": ["wait 60", "rendererVulkanMemoryInfo", "g_autoExecAfterMapLoad second.cfg", f"map {args.map}"], "second.cfg": end}
    reduced, problems = {}, []
    for name, retention in (("pressure-none-kept", 0), ("pressure-kept", args.retention)):
        cvars = {"r_vkTextureMemoryLimit": args.texture_limit, "com_levelLoadAssetRetentionMB": retention}
        _, log, found = launch(name, args, "vulkan", cvars, args.first, scripts)
        problems += found
        after = log.split("MARK second", 1)[-1]
        report, budget = REPORT.search(after), BUDGET.search(after)
        if report is None or budget is None:
            return problems + [f"{name}: no residency report"]
        reduced[name] = int(report[5])
        used, spare, limit = (float(value) for value in budget.groups())
        print(f"  {name}: {report[5]} of {report[1]} textures reduced to fit, {report[2]} missing; "
              f"{used - spare:.0f} of {limit:.0f} MiB used, and {spare:.0f} MiB free in the blocks held")
        if int(report[2]):
            problems.append(f"{name}: {report[2]} textures missing")
        if reduced[name] and used - spare < 0.8 * limit:
            problems.append(f"{name}: {reduced[name]} textures reduced though {100 * (used - spare) / limit:.0f}% of the limit is used")
    if reduced["pressure-kept"] > reduced["pressure-none-kept"]:
        problems.append(f"{reduced['pressure-kept']} textures reduced with textures kept from {args.first}, {reduced['pressure-none-kept']} without")
    return problems


def run_case(name: str, args: argparse.Namespace) -> list[str]:
    api, cvars = CASES[name]
    vulkan = api == "vulkan"
    first_script = ["wait 30", "echo MARK first", "imageResidencyReport", "g_autoExecAfterMapLoad second.cfg",
                    "windowMinimizeTest", f"map {args.map}"]
    second = ["echo MARK second", "imageResidencyReport", "god", "notarget", "noclip", "g_showHud 0", "waitMsec 3000", "g_stopTime 1", "wait 30",
              "screenshot screenshots/before.tga", "wait 3", "screenshot screenshots/again.tga", "wait 3",
              *(["waitMsec 8000"] if name == "decode" else []),
              "imageDemandStats reset", "echo MARK purge", "imagePurgeTest all", "waitMsec 10000", "wait 60",
              "imageResidencyReport", "imageDemandStats", "screenshot screenshots/purged.tga", "wait 3"]
    if vulkan:
        second += [f"r_vkStagingFailureTest {args.staging_failures}", "imageDemandStats reset", "echo MARK staging", "imagePurgeTest all",
                   "waitMsec 15000", "wait 60", "imageResidencyReport", "imageDemandStats", "r_vkStagingFailureTest",
                   "screenshot screenshots/staging.tga", "wait 3"]
    game, log, problems = launch(name, args, api, cvars, args.first,
                                 {"first.cfg": first_script, "second.cfg": second + ["echo MARK end", "wait 5", "quit"]},
                                 "screenshots/again.tga" if name == "decode" else "")
    if "MARK second" not in log:
        return problems
    loaded, played = log.split("MARK second", 1)
    first, second_report = REPORT.search(loaded), REPORT.search(played)
    if first is None or second_report is None:
        return problems + ["no residency report"]
    minimized = re.search(r"windowMinimizeTest: (.*)", loaded)
    print(f"  {name}: {second_report[1]} textures referenced, {second_report[2]} missing after the load; {minimized[1] if minimized else 'window not minimized'}")
    if int(first[2]) or int(second_report[2]):
        problems.append(f"textures missing after a level load: {first[2]} on {args.first}, {second_report[2]} on {args.map}")
    for phase, capture in (("purge", "purged"), ("staging", "staging")) if vulkan else (("purge", "purged"),):
        if f"MARK {phase}" not in played or not (game / f"screenshots/{capture}.tga").exists():
            problems.append(f"{phase}: not reached")
            continue
        text = played.split(f"MARK {phase}", 1)[1].split("MARK", 1)[0]
        purged = re.search(r"imagePurgeTest: purged (\d+)", text)
        report, queue, frames, inside = REPORT.search(text), QUEUE.search(text), FRAMES.search(text), INSIDE.search(text)
        if purged is None or report is None or queue is None or frames is None or inside is None:
            problems.append(f"{phase}: no report")
            continue
        noise = changed_share(game / "screenshots/before.tga", game / "screenshots/again.tga")
        share = changed_share(game / "screenshots/before.tga", game / f"screenshots/{capture}.tga")
        print(f"    {phase}: purged {purged[1]}, {queue[2]} loaded between frames ({queue[3]} decoded by a worker, {queue[4]} failed attempts, "
              f"longest frame {frames[1]} ms, longest wait {frames[2]} ms), {inside[1]} inside a draw (longest {inside[3]} ms); "
              f"{100 * share:.4f}% of the picture changed ({100 * noise:.4f}% between two captures)")
        if int(purged[1]) == 0:
            problems.append(f"{phase}: nothing was purged")
        if int(report[3]) or int(report[4]) or int(queue[6]):
            problems.append(f"{phase}: {report[3]} textures a draw wants are missing, {report[4]} hold no data, {queue[6]} still queued")
        if share > noise + 0.001:
            problems.append(f"{phase}: {100 * share:.3f}% of the picture did not come back")
        # menus, fonts and skies are still loaded where they are drawn
        if vulkan and int(queue[2]) <= int(inside[1]):
            problems.append(f"{phase}: {inside[1]} textures loaded inside a draw, {queue[2]} between frames")
        if name == "decode" and phase == "purge" and not int(queue[3]):
            problems.append("purge: no texture was decoded by a worker")
        if phase == "staging" and not int(queue[4]):
            problems.append("staging: no upload failed, so nothing was tested")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runtime", type=Path, default=ROOT / ".install")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/image-residency-runtime")
    parser.add_argument("--basepath", default=os.environ.get("OPENQ4_BASEPATH", r"E:\SteamLibrary\steamapps\common\Quake 4"))
    parser.add_argument("--case", action="append", choices=tuple(CASES), help="default: all")
    parser.add_argument("--first", default="game/convoy1")
    parser.add_argument("--map", default="game/building_b")
    parser.add_argument("--staging-failures", type=int, default=40)
    parser.add_argument("--texture-limit", type=int, help="check what is reduced under this many MiB of video memory instead")
    parser.add_argument("--retention", type=int, default=128, help="com_levelLoadAssetRetentionMB for --texture-limit")
    parser.add_argument("--validation", action="store_true", help="run Vulkan with its validation layer")
    parser.add_argument("--visible", action="store_true", help="use a window that is shown until it is minimized")
    parser.add_argument("--timeout", type=int, default=420)
    args = parser.parse_args()
    if args.texture_limit:
        problems = run_pressure(args)
        print("\n".join(f"FAIL {problem}" for problem in problems) or "ok   pressure")
        return 1 if problems else 0
    failed = 0
    for name in args.case or CASES:
        problems = run_case(name, args)
        failed += bool(problems)
        print(f"{'FAIL' if problems else 'ok'}   {name}")
        for problem in problems:
            print(f"     {problem}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
