#!/usr/bin/env python3
"""REN-31 validation: the parallel renderer front end draws what one thread draws.

Launches a staged client hidden and windowed into stock Quake 4 maps, with its
writable files under .tmp/, and checks in each mode:

  toggle  One process with game time stopped. The view is drawn serially, with
          every parallel stage forced on (no minimum cost) and serially again,
          and every interaction is made anew for each. The three captures must
          have one SHA-256, and the draw lists and counters of the front end
          (r_showFrontEndDigest) must agree. That goes for a frame in which the
          monsters stand still and for the very frame that poses them, the only
          one drawn from the vertex streams that workers wrote.
  jobs    Two processes, jobs_enable 0 and jobs_enable 1 with every stage
          forced on, play the same fixed-step game and stop its time at the
          same moments, where every interaction is made anew. The draw lists of
          those views, with their geometry and order, the front end's counters
          and the captures must be the same, bit for bit. Effects, parallel
          physics and the shadow LOD are off, so that the renderer sees one game
          (see SAME_GAME). A weapon's screen still starts its pulse a tic sooner or
          later, by the wall clock, so two processes of one kind can already
          differ: the pair is repeated, up to --tries times, until each moment
          has been seen the same with and without jobs. With --running the
          clock is never stopped. The time a view is drawn at then follows the
          wall clock to the millisecond, and material registers with it, so the
          draw lists are compared without either, and a capture that serial
          processes do not repeat among themselves is listed as undecided.
  verify  One process with the clock running and every result worked out again,
          for what no two processes repeat. --case wounds shoots monsters whose
          wounds take light, which stock ones do not: a wound is cut from the new
          pose after the worker that skinned it is done, so it may use none of
          what was prepared from the last pose.
  horde   A dedicated Horde server (mp_horde_smoke.py) and one client. Network
          play cannot be stopped, so the client works out every shared result
          again on the main thread and compares it.
  soak    Several maps, vid_restarts and window sizes in one process, with the
          stages forced on and checked, for the lifetime of the workers' frame
          memory.
  perf    Times the front end (UpdateScreen with r_skipBackEnd 1) over a
          turning view of the scene, taking turns between --baseline, this
          build, and this build with the stages off. Run it on a quiet machine.

  pair    Times two settings (--pair) against each other in one process, each
          on every other frame of the same turning view, and prints the
          median and mean of the differences between neighbouring frames.
          What else the machine does falls on both sides alike.

r_parallelFrontEndVerify repeats each shared light-interaction result on the
main thread in all of them; any difference fails the run, as do Vulkan
validation messages, OpenGL errors and a forced stage that never ran.

    python tools/tests/renderer_parallel_frontend.py --binary .install/openQ4-client_x64.exe \\
        --mode toggle --case hub2 --api vulkan --render-thread 2
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/tests"))
sys.path.insert(0, str(ROOT / "tools/validation"))

FAILURE_TOKENS = (
    "VUID-", "Validation Error", "Unknown command", "GL_INVALID_", "GL_OUT_OF_MEMORY", "bad dimensions",
    "frame geometry ring overflow", "FRAME_ALLOC", "R_FrameAlloc ran out", "Unhandled", "ERROR:", "the capture failed",
)

DIGEST = re.compile(r"FRONTEND_DIGEST (.*)")
STATUS = re.compile(r"frontEndPrep (\w+): (.*)")

FORCED = ("r_parallelFrontEnd 1", "r_parallelFrontEndStages 3", "r_parallelFrontEndMinCost 0",
          "r_parallelFrontEndVerify 1", "bse_parallelMinCost 0")
SERIAL = ("r_parallelFrontEnd 0", "bse_parallelMinCost 100000")
# what players run: each view decides by its cost which waves are worth it
SHIPPED = ("reset r_parallelFrontEnd", "reset r_parallelFrontEndStages", "reset r_parallelFrontEndMinCost",
           "r_parallelFrontEndVerify 1", "reset bse_parallelMinCost")

# What makes one process's game differ from the next one's, apart from the
# renderer: effects and interpolation follow the wall clock, and physics solved
# in parallel leaves some monsters in a slightly different place. How long the
# shadow LOD holds a shadow depends on the frames drawn since the start, which
# loading screens draw by the wall clock.
SAME_GAME = {"bse_enabled": 0, "g_presentationInterpolation": 0, "g_parallelPhysics": 0, "r_lod_shadows": 0}


def combat_wave() -> list[str]:
    from performance_suite import AD1_ARENA_VIEW, _combat_wave
    return ["killMonsters", "killRagdolls", "killMoveables", "wait 10", AD1_ARENA_VIEW, *_combat_wave("fe")]


def crowd() -> list[str]:
    from performance_suite import AD1_ARENA, AD1_ARENA_VIEW, _ring, _spawn
    kinds = ("monster_strogg_marine", "monster_grunt", "monster_strogg_marine_mgun", "monster_gunner")
    places = [place for ring in range(4) for place in _ring(AD1_ARENA, 220.0 + 110.0 * ring, 16, 11.0 * ring)]
    return ["killMonsters", "killRagdolls", "killMoveables", "wait 10", AD1_ARENA_VIEW,
            *[_spawn(kinds[i % len(kinds)], f"fe_c{i}", place, 360.0 * i / 16) for i, place in enumerate(places)]]


def subview_screens() -> list[str]:
    from openxr_vr_stereo_share_smoke import EYE, YAW, screen_spawns
    return [f"setviewpos {EYE[0]} {EYE[1]} {EYE[2]} {YAW}", *screen_spawns()]


def decals() -> list[str]:
    # Large splats on uneven ground: many triangles, colors that fade with the
    # slope, and materials of one and two stages.
    from performance_suite import AD1_ARENA, AD1_ARENA_VIEW, _ring
    materials = ("wallbullets1", "dsplat11", "blasterscorch", "dsplat7")
    places = [place for ring in range(3) for place in _ring((AD1_ARENA[0], AD1_ARENA[1] + 260.0, AD1_ARENA[2]), 60.0 + 90.0 * ring, 8, 15.0 * ring)]
    return ["killMonsters", "killRagdolls", "killMoveables", "wait 10", AD1_ARENA_VIEW,
            *[f'spawn func_splat name fe_d{i} origin "{x:.0f} {y:.0f} {z + 24:.0f}" rotation "1 0 0 0 -1 0 0 0 -1" splatSize 160 splatDistance 96 '
              f'splatAngle {1 + i % 6} splatDelay 0 mtr_splat textures/decals/{materials[i % len(materials)]}' for i, (x, y, z) in enumerate(places)],
            "wait 5", *[f"trigger fe_d{i}" for i in range(len(places))]]


WOUND = "textures/openq4_frontend/wound"


def wounds() -> list[str]:
    return [*(f"{line} mtr_wound {WOUND} mtr_wound_flesh {WOUND}" if line.startswith("spawn ") else line for line in crowd()),
            "give weapon_machinegun", "wait 60", *[line for i in (3, 7, 11, 15) for line in (f"openq4_testInput 500 attack aim fe_c{i}", "wait 40")]]


# map, console lines that set the scene, frames to let it play, views to look at
CASES = {
    "airdefense1": ("game/airdefense1", lambda: ["noclip"], 60,
                    ["setviewpos 10324 -6964 420 12 0 0", "setviewpos 10324 -6964 60 0 170 0"]),
    "combat_airdefense1": ("game/airdefense1", combat_wave, 90,
                           ["setviewpos 9400 -6700 72 0 90 0", "setviewpos 9400 -6700 72 0 270 0"]),
    "crowd_airdefense1": ("game/airdefense1", crowd, 90,
                          ["setviewpos 9400 -6700 72 0 90 0", "setviewpos 9400 -6700 72 0 270 0"]),
    "hub2": ("game/hub2", lambda: ["noclip"], 60,
             ["setviewpos 3568 -5780 -296 0 0 0", "setviewpos 3568 -5780 -296 0 180 0"]),
    "q4dm1": ("mp/q4dm1", lambda: ["noclip"], 60, []),
    "subviews": ("game/airdefense1", subview_screens, 60, []),
    "wounds": ("game/airdefense1", wounds, 30, ["setviewpos 9400 -6700 72 0 90 0", "setviewpos 9400 -6700 72 0 270 0"]),
    "decals": ("game/airdefense1", decals, 30, ["setviewpos 9400 -6700 72 20 90 0", "setviewpos 9400 -6640 72 35 40 0"]),
}
SUBVIEW_CASE = "subviews"
SKINNED_CASES = ("combat_airdefense1", "crowd_airdefense1", "wounds")
DECAL_CASE = "decals"
WOUND_CASE = "wounds"
CROWD_CASE = "crowd_airdefense1"


def write_subview_fixtures(game: Path) -> None:
    from generate_pbr_validation_map import backface_plane_ase
    from openxr_vr_stereo_share_smoke import GUI, MATERIALS, MODEL, PREFIX
    fixtures = {"materials/openq4_vr_share.mtr": MATERIALS, "guis/openq4_vr_share.gui": GUI,
                "materials/openq4_frontend.mtr": f"{WOUND}\n{{\n\tDECAL_MACRO\n\t{{\n\t\tblend diffusemap\n\t\tmap textures/decals/hurt02.tga\n\t\tclamp\n\t}}\n}}\n",
                MODEL: backface_plane_ase().replace("textures/openq4/pbr_lab/neutral", f"{PREFIX}/remote")}
    for name, content in fixtures.items():
        path = game / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def launch_args(options: argparse.Namespace, profile: Path, extra: dict[str, object]) -> list[str]:
    configurations = json.loads((ROOT / ".vscode/launch.json").read_text(encoding="utf-8"))["configurations"]
    launch = next(c for c in configurations if c["name"] == "(SP) Main menu — GL")
    args = [a.replace("${workspaceFolder}", str(ROOT)) for a in launch["args"]]
    settings: dict[str, object] = {
        "fs_savepath": profile, "fs_devpath": profile, "logFile": 2, "logFileName": "logs/openq4.log",
        "r_renderApi": options.api, "r_vkRenderThread": options.render_thread,
        "r_vkValidation": 0 if options.no_validation else 1, "r_ignoreGLErrors": 0,
        "r_hiddenWindow": 1, "r_fullscreen": 0, "r_borderless": 0, "r_borderlessDefaultMigrated": 1,
        "r_mode": -1, "r_customWidth": options.width, "r_customHeight": options.height,
        "r_windowWidth": options.width, "r_windowHeight": options.height,
        "r_swapInterval": 0, "com_maxfps": 0, "com_hiddenWindowCap": 0, "com_fixedTic": 1,
        "in_mouse": 0, "in_nograb": 1, "in_joystick": 0,
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": 1,
        "com_skipLoadingContinue": 1, "com_loadingContinueAutoAdvance": 1, "com_allowConsole": 1,
        "g_showHud": 0, "g_autoSkipCinematics": 1, "g_autoScreenshot": 0, "sv_cheats": 1, "ui_autoJoin": 1,
        # no audio device; sound-reactive shaders hold one level
        "s_noSound": 1, "s_constantAmplitude": 1,
        "r_shadows": 1, "r_temporalAA": 0, "r_multiSamples": 0,
    }
    if options.basepath:
        settings["fs_basepath"] = options.basepath
    settings.update(extra)
    settings.update(pair.split("=", 1) for pair in options.set)
    for key, value in settings.items():
        if key in args:
            args[args.index(key) + 1] = str(value)
        else:
            args = ["+set", key, str(value), *args]
    return args


def run_client(options: argparse.Namespace, binary: Path, name: str, map_name: str, script: list[str],
               extra: dict[str, object] | None = None) -> tuple[Path, str, list[str]]:
    """Runs one process to the end of its script; returns its game directory, log and failures."""
    profile = (options.output / name).resolve()
    game = profile / "baseoq4"
    (game / "logs").mkdir(parents=True, exist_ok=True)
    (game / "logs/openq4.log").unlink(missing_ok=True)
    for stale in (game / "screenshots").glob("fe_*"):
        stale.unlink()
    write_subview_fixtures(game)
    (game / "frontend.cfg").write_text("\n".join([*script, "echo FRONTEND_COMPLETE", "quit"]) + "\n", encoding="utf-8")
    args = launch_args(options, profile, extra or {}) + ["+devmap" if options.devmap else "+map", map_name, "+exec", "frontend.cfg"]
    (profile / "command.json").write_text(json.dumps([str(binary), *args], indent=2), encoding="utf-8")
    failures: list[str] = []
    with (profile / "process.log").open("w", encoding="utf-8") as console:
        process = subprocess.Popen([str(binary), *args], cwd=binary.parent, stdout=console, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: object = process.wait(timeout=options.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = "timeout"
    log = game / "logs/openq4.log"
    text = re.sub(r"\^\d", "", log.read_text(encoding="utf-8", errors="replace")) if log.is_file() else ""
    if code != 0 or "FRONTEND_COMPLETE" not in text:
        failures.append(f"{name}: the client did not finish its script (exit {code})")
    if f"Renderer API: {options.api} (module)" not in text:
        failures.append(f"{name}: the {options.api} renderer did not start")
    problems = [line.strip() for line in text.splitlines() if any(token in line for token in FAILURE_TOKENS)]
    failures += [f"{name}: {line}" for line in dict.fromkeys(problems)][:20]
    return game, text, failures


def fields(text: str) -> dict[str, str]:
    return dict(pair.split("=", 1) for pair in text.split() if "=" in pair)


def digests(text: str) -> list[dict[str, str]]:
    return [fields(line) for line in DIGEST.findall(text)]


def drawn(row: dict[str, str]) -> str:
    # Heap calls are not compared: the job service has its own.
    return " ".join(f"{key}={value}" for key, value in row.items() if key not in ("alloc", "free"))


def drawn_running(row: dict[str, str]) -> str:
    # surfaces, geometry and placement of each list; its last hash is of the materials
    kept = {key: value.rpartition(":")[0] if key in ("ambient", "lit", "shadows") else value for key, value in row.items() if key != "time"}
    return drawn(kept)


def last_status(text: str) -> dict[str, dict[str, int]]:
    return {stage: {k: int(v) for k, v in fields(line).items()} for stage, line in STATUS.findall(text)}


def check_status(name: str, text: str, need: tuple[str, ...] = ("interactions",)) -> tuple[dict, list[str]]:
    status = last_status(text)
    failures = []
    for stage in need:
        if status.get(stage, {}).get("waves", 0) <= 0 or status.get(stage, {}).get("used", 0) <= 0:
            failures.append(f"{name}: the {stage} stage was forced on and gave the view nothing: {status.get(stage)}")
    for stage, values in status.items():
        if values.get("mismatched", 0) != 0:
            failures.append(f"{name}: {values['mismatched']} {stage} results differ from the main thread's")
    if status.get("interactions", {}).get("verified", 0) <= 0 and "interactions" in need:
        failures.append(f"{name}: no result was checked")
    return status, failures


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compare_images(a: Path, b: Path) -> str:
    try:
        from PIL import Image, ImageChops
    except ImportError:
        return "differ"
    with Image.open(a) as first, Image.open(b) as second:
        if first.size != second.size:
            return f"sizes {first.size} and {second.size}"
        difference = ImageChops.difference(first.convert("RGB"), second.convert("RGB"))
        changed = sum(1 for pixel in difference.getdata() if pixel != (0, 0, 0))
        return f"{changed} pixels differ, largest step {max(high for _, high in difference.getextrema())}, box {difference.getbbox()}"


def scene_script(options: argparse.Namespace) -> tuple[str, list[str], list[str]]:
    map_name, setup, frames, views = CASES[options.case]
    script = ["wait 30", "god", "notarget", *setup(), f"wait {frames}"]
    return map_name, script, views or [""]


def regenerate(options: argparse.Namespace) -> list[str]:
    # Interactions are worked out again after this. It also takes the decals off the
    # world, which are built for every frame anyway.
    return [] if options.case == DECAL_CASE else ["regenerateWorld"]


def capture(options: argparse.Namespace, name: str) -> list[str]:
    # A screenshot draws a frame of its own. Right after the models are gone it is
    # the frame that poses them, drawn from the vertex streams the workers wrote; a
    # frame later a monster that stands still has streams the main thread made.
    return [*regenerate(options), f"screenshot screenshots/{name}.tga"]


def needed_stages(options: argparse.Namespace) -> tuple[str, ...]:
    if options.case == DECAL_CASE:
        return ("surfaces",)
    if options.shipped and options.case != CROWD_CASE:
        return ()
    # monsters are posed anew, and with that their vertex streams written
    skinning = ("skinning",) if options.case in SKINNED_CASES else ()
    return ("interactions", *skinning, "surfaces") if options.need_surfaces else ("interactions", *skinning)


def check_decals(options: argparse.Namespace, name: str, rows: list[dict[str, str]]) -> list[str]:
    if options.case == DECAL_CASE and not any(int(row.get("decals", 0)) > 0 for row in rows):
        return [f"{name}: the scene has no decals"]
    return []


def mode_toggle(options: argparse.Namespace) -> tuple[dict, list[str]]:
    map_name, script, views = scene_script(options)
    # A shadow map draws a caster that moved within the last quarter second from its
    # list of live casters, by the wall clock; after the wait all of them are still.
    script += ["g_stopTime 1", "waitMsec 500", "wait 20", "rendererFrontEndPrepStatus reset"]
    passes = (("serial", SERIAL), ("parallel", SERIAL if options.control else SHIPPED if options.shipped else FORCED), ("serial2", SERIAL))
    for index, view in enumerate(views):
        script += [view] if view else []
        # The shadow LOD keeps the shadow of a far monster for up to SHADOW_LOD_MAX_FRAME_DELAY
        # (Interaction.cpp) frames, which must not end between two passes.
        script += ["wait 1005" if options.case in SKINNED_CASES else "wait 5"]
        for label, settings in passes:
            script += [*settings, *regenerate(options), "wait 4", *regenerate(options),
                       f"echo FRONTEND_PASS {index} {label}", f"r_showFrontEndDigest {options.digest}", "wait 1", "r_showFrontEndDigest 0",
                       f"screenshot screenshots/fe_{index}_{label}.tga", "wait 2", *capture(options, f"fe_{index}_{label}_posed"), "wait 2"]
        script += [line for ask in options.ask for line in ("echo FRONTEND_PASS ask", ask, "echo FRONTEND_PASS end")]
    script += ["rendererFrontEndPrepStatus"]
    game, text, failures = run_client(options, options.binary, f"toggle-{tag(options)}", map_name, script)
    status, more = (last_status(text), []) if options.control else check_status("toggle", text, needed_stages(options))
    failures += more
    report: dict = {"control": options.control, "status": status, "views": []}
    if options.ask:
        report["asked"] = [line.strip() for part in re.findall(r"FRONTEND_PASS ask\s*\n(.*?)FRONTEND_PASS end", text, re.S) for line in part.splitlines() if line.strip()]
    for index in range(len(views)):
        view: dict = {"captures": {}}
        report["views"].append(view)
        for moment, suffix in (("standing", ""), ("posed", "_posed")):
            shots = {label: game / f"screenshots/fe_{index}_{label}{suffix}.tga" for label, _ in passes}
            missing = [label for label, path in shots.items() if not path.is_file()]
            if missing:
                failures.append(f"view {index} {moment}: no capture from {missing}")
                continue
            hashes = view["captures"][moment] = {label: sha256(path) for label, path in shots.items()}
            if hashes["serial"] != hashes["serial2"]:
                view[f"{moment} control"] = compare_images(shots["serial"], shots["serial2"])
                failures.append(f"view {index} {moment}: the serial front end does not repeat its own capture ({view[f'{moment} control']})")
            if hashes["serial"] != hashes["parallel"]:
                view[f"{moment} difference"] = compare_images(shots["serial"], shots["parallel"])
                failures.append(f"view {index} {moment}: the parallel capture differs ({view[f'{moment} difference']})")
        sections = {}
        for label, _ in passes:
            section = re.search(rf"FRONTEND_PASS {index} {label}\s*\n(.*?)(?=FRONTEND_PASS|\Z)", text, re.S)
            sections[label] = digests(section.group(1)) if section else []
            failures += check_decals(options, f"view {index} {label}", sections[label])
        first = {label: [drawn(row) for row in rows] for label, rows in sections.items()}
        view["digest"] = {label: rows[-1] if rows else None for label, rows in sections.items()}
        if first["serial"] != first["serial2"]:
            failures.append(f"view {index}: the serial front end does not repeat its own draw lists: {first['serial']} and {first['serial2']}")
        if not first["serial"] or first["serial"] != first["parallel"]:
            failures.append(f"view {index}: the draw lists differ: {first['serial']} and {first['parallel']}")
    return report, failures


def jobs_script(options: argparse.Namespace, settings: tuple[str, ...]) -> tuple[str, list[str], int]:
    map_name, script, views = scene_script(options)
    script = [*settings, *(pair.replace("=", " ", 1) for pair in options.set), *script, "rendererFrontEndPrepStatus reset"]
    shots = 0
    for view in views:
        script += [view] if view else []
        for _ in range(options.shots):
            still = ["g_stopTime 1", "wait 4", *regenerate(options)] if not options.running else []
            script += [f"wait {options.frames}", *still, f"r_showFrontEndDigest {options.digest}", f"wait {8 if options.running else 2}",
                       "r_showFrontEndDigest 0", *capture(options, f"fe_{shots}"), *(["g_stopTime 0"] if still else [])]
            shots += 1
    return map_name, script + ["wait 1", "rendererFrontEndPrepStatus"], shots


def mode_jobs(options: argparse.Namespace) -> tuple[dict, list[str]]:
    failures: list[str] = []
    status: dict = {}
    seen: dict[int, list[tuple[Path, list[str], list[str]]]] = {0: [], 1: []}
    views = shots = 0
    open_views: list[int] = []
    open_shots: list[int] = []
    for enable in (0, 1) * options.tries:
        map_name, script, shots = jobs_script(options, FORCED if enable else SERIAL)
        name = f"jobs-{tag(options)}-{'jobs' if enable else 'serial'}{len(seen[enable]) + 1}"
        game, text, more = run_client(options, options.binary, name, map_name, script,
                                      {"jobs_enable": enable, "r_stableViewOrder": 1, **SAME_GAME})
        failures += more
        if enable:
            status, more = check_status(name, text, needed_stages(options))
            failures += more
        captures = [game / f"screenshots/fe_{index}.tga" for index in range(shots)]
        missing = [path.name for path in captures if not path.is_file()]
        rows = [drawn_running(row) if options.running else drawn(row) for row in digests(text)]
        failures += check_decals(options, name, digests(text))
        if missing or not rows:
            failures.append(f"{name}: {len(rows)} views and no {missing}")
            break
        seen[enable].append((game, rows, [sha256(path) for path in captures]))
        if not enable:
            continue
        views = max(len(rows) for runs in seen.values() for _, rows, _ in runs)

        def unmatched(count: int, column: int) -> list[int]:
            values = [[{run[column][index] for run in seen[kind] if index < len(run[column])} for kind in (0, 1)] for index in range(count)]
            return [index for index in range(count) if not values[index][0] & values[index][1]]

        open_views, open_shots = unmatched(views, 1), unmatched(shots, 2)
        if failures or not (open_views or open_shots):
            break
    report: dict = {"status": status, "processes": {"serial": len(seen[0]), "jobs": len(seen[1])}, "views": views,
                    "views_the_same": views - len(open_views), "captures": shots, "captures_the_same": shots - len(open_shots),
                    "sha256": {("jobs" if kind else "serial"): [run[2] for run in seen[kind]] for kind in seen}}
    if options.running:
        undecided = [index for index in open_shots if len({run[2][index] for run in seen[0]}) > 1]
        report["captures_undecided"] = undecided
        open_shots = [index for index in open_shots if index not in undecided]
        if len(undecided) * 2 > shots:
            failures.append(f"captures {undecided} of {shots} do not repeat with jobs_enable 0: nothing is proven")
    if open_views:
        first = open_views[0]
        failures.append(f"{len(open_views)} of {views} views are never the same with jobs_enable 0 and 1, first {first}: "
                        f"{[run[1][first:first + 1] for kind in seen for run in seen[kind]]}")
    for index in open_shots:
        paths = [seen[kind][0][0] / f"screenshots/fe_{index}.tga" for kind in (0, 1)]
        failures.append(f"capture {index} is never the same with jobs_enable 0 and 1 ({compare_images(*paths)})")
    return report, failures


def mode_verify(options: argparse.Namespace) -> tuple[dict, list[str]]:
    map_name, script, views = scene_script(options)
    script = [*FORCED, *script, "rendererFrontEndPrepStatus reset", "r_showFrontEndDigest 2"]
    for index, view in enumerate(views):
        script += [*([view] if view else []), f"wait {options.frames}", f"screenshot screenshots/fe_{index}.tga", "wait 2"]
    game, text, failures = run_client(options, options.binary, f"verify-{tag(options)}", map_name, [*script, "rendererFrontEndPrepStatus"])
    status, more = check_status("verify", text, needed_stages(options))
    lit = len(re.findall(rf"FRONTEND_SURF \w+Interactions \d+ entity=\d+ material={WOUND} ", text))
    if options.case == WOUND_CASE and not lit:
        more.append("verify: no light reaches a wound")
    return {"status": status, "lit_wounds": lit, "views": len(digests(text))}, failures + more


def window_size(width: int, height: int) -> list[str]:
    return [f"r_customWidth {width}", f"r_customHeight {height}", f"r_windowWidth {width}", f"r_windowHeight {height}", "vid_restart partial"]


def mode_soak(options: argparse.Namespace) -> tuple[dict, list[str]]:
    maps = ("game/airdefense1", "game/hub2", "mp/q4dm1")
    other = (options.width - 160, options.height + 60)
    script = [*FORCED, "wait 30"]
    for lap in range(options.laps):
        for name in maps:
            if lap or name != maps[0]:
                script += [f"map {name}", "wait 40"]
            script += ["god", "notarget", *(combat_wave() if name == maps[0] else []), "wait 60",
                       "vid_restart", "wait 40", "regenerateWorld", "wait 20",
                       *window_size(*other), "wait 20", f"screenshot screenshots/fe_{lap}_{maps.index(name)}.tga", "wait 2",
                       *window_size(options.width, options.height), "wait 20", f"echo FRONTEND_LAP {lap} {name}",
                       "rendererFrontEndPrepStatus"]
    game, text, failures = run_client(options, options.binary, f"soak-{tag(options)}", maps[0], script)
    status, more = check_status("soak", text, ("interactions", "skinning"))
    failures += more
    laps = text.count("FRONTEND_LAP ")
    if laps < options.laps * len(maps):
        failures.append(f"only {laps} of {options.laps * len(maps)} map visits finished")
    shots = [game / f"screenshots/fe_{lap}_{index}.tga" for lap in range(options.laps) for index in range(len(maps))]
    sizes = [struct.unpack("<HH", path.read_bytes()[12:16]) if path.is_file() else None for path in shots]
    if set(sizes) != {other}:
        failures.append(f"the captures of the resized window measure {sizes}, not {other}")
    return {"status": status, "visits": laps}, failures


def mode_horde(options: argparse.Namespace) -> tuple[dict, list[str]]:
    output = (options.output / f"horde-{tag(options)}").resolve()
    if not options.basepath:
        return {}, ["--basepath is needed for Horde mode"]
    command = [sys.executable, str(ROOT / "tools/tests/mp_horde_smoke.py"), "--runtime-dir", str(options.binary.parent),
               "--basepath", str(options.basepath), "--output-dir", str(output), "--client", "--bots", "2", "--waves", "3",
               "--start-wave", str(options.start_wave), "--wave-seconds", str(options.wave_seconds),
               "--server-set", "net_allowCheats=1", "--server-set", "g_hordeTestTarget=1"]
    settings = {line.split()[0]: line.split()[1] for line in FORCED}
    settings.update({"r_renderApi": options.api, "r_vkRenderThread": options.render_thread, "r_ignoreGLErrors": 0,
                     "r_vkValidation": 0 if options.no_validation else 1, "r_customWidth": options.width,
                     "r_customHeight": options.height, "com_hiddenWindowCap": 0})
    settings.update(pair.split("=", 1) for pair in options.set)
    for key, value in settings.items():
        command += ["--client-set", f"{key}={value}"]
    for line in ("wait 200", "rendererFrontEndPrepStatus reset", "r_showFrontEndDigest 1",
                 *(line for shot in range(6) for line in ("waitMsec 9000", f"screenshot screenshots/fe_{shot}.tga", "rendererFrontEndPrepStatus", "hordeStatus"))):
        command += ["--client-cmd", line]
    result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=options.timeout)
    log = output / "client/baseoq4/logs/openq4.log"
    text = re.sub(r"\^\d", "", log.read_text(encoding="utf-8", errors="replace")) if log.is_file() else ""
    failures = [f"horde: {line}" for line in dict.fromkeys(line.strip() for line in text.splitlines()
                if any(token in line for token in FAILURE_TOKENS))][:20]
    if result.returncode != 0:
        failures.append(f"horde: the match failed: {result.stdout[-800:]}")
    status, more = check_status("horde", text)
    failures += more
    rows = digests(text)
    largest = max((int(row["entities"]) for row in rows), default=0)
    monsters = re.search(r'"max_client_replicas": (\d+)', result.stdout)
    return {"status": status, "views": len(rows), "most_entities": largest,
            "monsters": int(monsters.group(1)) if monsters else 0}, failures


def percentile(values: list[float], fraction: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(fraction * len(ordered)))]


def mode_perf(options: argparse.Namespace) -> tuple[dict, list[str]]:
    map_name, script, views = scene_script(options)
    script += [views[0]] if views[0] else []
    script += ["wait 60", f"benchmarkViewSweep 720 {options.sweep_msec}",
               f"profileFrameWork {options.frames} diagnostics/frontend.csv", f"wait {options.frames + 20}"]
    variants: list[tuple[str, Path, dict[str, object]]] = [("candidate", options.binary, {})]
    if options.baseline:
        variants.insert(0, ("baseline", options.baseline.resolve(), {}))
    variants.append(("stages-off", options.binary, {"r_parallelFrontEndStages": 0, "bse_parallelMinCost": 1000000}))
    for text in options.variant:
        name, _, pairs = text.partition(":")
        variants.append((name, options.binary, dict(pair.split("=", 1) for pair in pairs.split(","))))
    samples: dict[str, list[float]] = {name: [] for name, _, _ in variants}
    rounds: dict[str, list[dict[str, float]]] = {name: [] for name, _, _ in variants}
    failures: list[str] = []
    for index in range(options.rounds):
        for name, binary, extra in (variants if index % 2 == 0 else variants[::-1]):
            lines = script + (["rendererFrontEndPrepStatus"] if name != "baseline" else [])
            settings: dict[str, object] = {"r_skipBackEnd": 0 if options.whole_frame else 1, "r_vkValidation": 0, "logFile": 1,
                                           "r_ignoreGLErrors": 1, "g_showHud": 1}
            settings.update(extra)
            game, text, more = run_client(options, binary, f"perf-{tag(options)}-{name}", map_name, lines, settings)
            failures += more
            path = game / "diagnostics/frontend.csv"
            rows = path.read_text(encoding="utf-8").splitlines() if path.is_file() else []
            if len(rows) < 3:
                failures.append(f"{name}: no frame times")
                continue
            column = rows[0].split(",").index("drawMs")
            times = [float(row.split(",")[column]) * 1000.0 for row in rows[2:]]
            path.unlink()
            samples[name] += times
            rounds[name].append({"p50": round(percentile(times, 0.5)), "p99": round(percentile(times, 0.99)),
                                 "status": last_status(text)})
    summary = {name: {"frames": len(values), "p50_us": round(percentile(values, 0.5)), "p95_us": round(percentile(values, 0.95)),
                      "p99_us": round(percentile(values, 0.99)), "mean_us": round(sum(values) / len(values)), "rounds": rounds[name]}
               for name, values in samples.items() if values}
    return {"front_end" if not options.whole_frame else "draw": summary}, failures


PAIR_MARKS = 12


def pair_lines(first: str, second: str, pairs: int) -> list[str]:
    """Times a frame with each of two console lines, by turns.

    The buffer runs up to each wait once a frame, before the frame draws. The
    profile does not say which setting a frame had, so the pairs at both ends
    skip the front end in the first setting's place, which cannot be missed.
    """
    mark = ["r_skipFrontEnd 1", "wait 1", "r_skipFrontEnd 0", "wait 1"] * PAIR_MARKS
    turns = [line for _ in range(pairs) for line in (first, "wait 1", second, "wait 1")]
    return [f"profileFrameWork {(pairs + 2 * PAIR_MARKS) * 2 + 8} diagnostics/frontend.csv", *mark, *turns, *mark]


def pair_times(path: Path, pairs: int) -> tuple[list[float], list[float], str]:
    """The microseconds of the frames of each line, and what is wrong with the profile."""
    rows = path.read_text(encoding="utf-8").splitlines() if path.is_file() else []
    if len(rows) < 4 * PAIR_MARKS:
        return [], [], "no frame times"
    column = rows[0].split(",").index("drawMs")
    path.unlink()
    times = [float(row.split(",")[column]) * 1000.0 for row in rows[1:]]
    # The profile may start after the first mark, and a frame may be held up.
    # Between the skipped frames and the quickest others, whatever those draw.
    ordered = sorted(times)
    limit = math.sqrt(max(ordered[PAIR_MARKS], 0.1) * ordered[3 * PAIR_MARKS])
    skipped = {i for i, time in enumerate(times) if time < limit}

    def marked(start: int) -> set[int]:
        places = (start + 2 * i for i in range(2 * PAIR_MARKS + pairs) if i < PAIR_MARKS or i >= PAIR_MARKS + pairs)
        return {i for i in places if 0 <= i < len(times)}

    # A network game has frames that take long without a front end, so some marks
    # may be missing. They must not fit half as well one frame on or back, which
    # would exchange the two sides.
    start = min(range(-4, 9), key=lambda s: len(marked(s) ^ skipped))
    fits = [len(marked(s) & skipped) for s in (start, start - 1, start + 1)]
    if fits[0] < PAIR_MARKS or 2 * max(fits[1:]) > fits[0]:
        return [], [], f"the marked frames are not where they belong: {sorted(skipped)[:40]}"
    begin, end = start + 2 * PAIR_MARKS, start + 2 * (PAIR_MARKS + pairs)
    return times[begin:end:2], times[begin + 1:end:2], ""


def pair_report(rounds: list[tuple[list[float], list[float]]]) -> dict:
    def middle_mean(values: list[float]) -> float:
        middle = sorted(values)[len(values) // 10: -max(1, len(values) // 10)]
        return round(sum(middle) / len(middle), 1)

    def side(values: list[float]) -> dict:
        return {"mean": round(sum(values) / len(values)), **{f"p{int(q * 100)}": round(percentile(values, q)) for q in (0.5, 0.95, 0.99)}}

    differences = [[b - a for a, b in zip(*turn)] for turn in rounds]
    every = [value for turn in differences for value in turn]
    return {"pairs": len(every),
            "first_us": side([value for turn in rounds for value in turn[0]]),
            "second_us": side([value for turn in rounds for value in turn[1]]),
            "difference_us": {"median": round(percentile(every, 0.5), 1), "trimmed_mean": middle_mean(every)},
            # how far the answer moves from one run to the next
            "round_medians_us": [round(percentile(turn, 0.5), 1) for turn in differences]}


def mode_pair(options: argparse.Namespace) -> tuple[dict, list[str]]:
    first, _, second = options.pair.partition("|")
    if not second:
        return {}, ["--pair needs two console lines separated by |"]
    map_name, script, views = scene_script(options)
    script += [views[0]] if views[0] else []
    pairs = options.frames // 2
    settings: dict[str, object] = {"r_skipBackEnd": 0 if options.whole_frame else 1, "r_vkValidation": 0, "r_ignoreGLErrors": 1}
    rounds = []
    failures: list[str] = []
    status = []
    for index in range(options.rounds):
        lines = [*script, "wait 60", f"benchmarkViewSweep 720 {options.sweep_msec}", "rendererFrontEndPrepStatus reset",
                 *pair_lines(first, second, pairs), "wait 20", "rendererFrontEndPrepStatus"]
        game, text, more = run_client(options, options.binary, f"pair-{tag(options)}-{index + 1}", map_name, lines, settings)
        failures.extend(more)
        status.append(last_status(text))
        *turn, problem = pair_times(game / "diagnostics/frontend.csv", pairs)
        if problem:
            failures.append(f"round {index + 1}: {problem}")
        else:
            rounds.append(tuple(turn))
    report = {"first": first, "second": second, "status": status}
    return {**report, **(pair_report(rounds) if rounds else {})}, failures


MODES = {"perf": mode_perf, "pair": mode_pair, "verify": mode_verify, "toggle": mode_toggle, "jobs": mode_jobs, "soak": mode_soak, "horde": mode_horde}


def tag(options: argparse.Namespace) -> str:
    name = f"{options.case}-{options.api}{options.render_thread if options.api == 'vulkan' else ''}"
    return name + (f"-{options.label}" if options.label else "")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, default=ROOT / ".install" / ("openQ4-client_x64.exe" if os.name == "nt" else "openQ4-client_x64"))
    parser.add_argument("--basepath", type=Path, help="Quake 4 install holding q4base (default: found by the engine)")
    parser.add_argument("--mode", choices=sorted(MODES), default="toggle")
    parser.add_argument("--case", choices=sorted(CASES), default="hub2")
    parser.add_argument("--api", choices=("gl", "vulkan"), default="gl")
    parser.add_argument("--render-thread", type=int, choices=(0, 1, 2), default=0)
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE", help="extra client cvar (repeatable)")
    parser.add_argument("--label", default="", help="name for a run with extra cvars")
    parser.add_argument("--need-surfaces", action="store_true", help="the scene must also share deforms or decals")
    parser.add_argument("--no-validation", action="store_true", help="run Vulkan without its validation layer")
    parser.add_argument("--devmap", action="store_true")
    parser.add_argument("--frames", type=int, default=40, help="jobs: frames before each capture; perf: frames timed")
    parser.add_argument("--shots", type=int, default=2,
                        help="jobs: captures of each view; hub2 opens a mission notice, on the wall clock, during a third")
    parser.add_argument("--baseline", type=Path, help="perf: the client to compare with")
    parser.add_argument("--variant", action="append", default=[], metavar="NAME:CVAR=VALUE,...", help="perf: this build with other cvars (repeatable)")
    parser.add_argument("--pair", default="r_parallelFrontEndStages 0|r_parallelFrontEndStages 3", metavar="LINE|LINE",
                        help="pair: the two console lines to compare")
    parser.add_argument("--rounds", type=int, default=3, help="perf, pair: runs of each build")
    parser.add_argument("--sweep-msec", type=int, default=8000, help="perf: how long two turns of the view take")
    parser.add_argument("--whole-frame", action="store_true", help="perf: time the back end too")
    parser.add_argument("--tries", type=int, default=4, help="jobs: pairs of processes to find the same moments in")
    parser.add_argument("--digest", type=int, default=1, help="jobs, toggle: 2 also lists every surface")
    parser.add_argument("--control", action="store_true", help="toggle: draw the parallel pass serially as well, to see what the scene does by itself")
    parser.add_argument("--shipped", action="store_true",
                        help="toggle: the parallel pass runs with the default settings, where only a crowd has to use the waves")
    parser.add_argument("--running", action="store_true", help="jobs: leave the game clock running, so that the captures show monsters in mid step")
    parser.add_argument("--ask", action="append", default=[], metavar="LINE",
                        help="toggle: a console line to run after each view, whose output goes into the report (repeatable)")
    parser.add_argument("--laps", type=int, default=2, help="soak: times through the maps")
    parser.add_argument("--start-wave", type=int, default=12, help="horde: first wave")
    parser.add_argument("--wave-seconds", type=int, default=30)
    parser.add_argument("--width", type=int, default=960)
    parser.add_argument("--height", type=int, default=540)
    parser.add_argument("--timeout", type=int, default=240)
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/parallel-frontend")
    options = parser.parse_args()
    options.binary = options.binary.resolve()
    if not options.binary.is_file():
        parser.error(f"no client at {options.binary}")
    if options.case == WOUND_CASE and options.mode in ("toggle", "jobs"):
        parser.error("regenerateWorld takes the wounds off the monsters: use --mode verify")

    report, failures = MODES[options.mode](options)
    report = {"mode": options.mode, "run": tag(options), "set": options.set, **report, "failures": failures}
    path = options.output / f"{options.mode}-{tag(options)}.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    print(f"renderer_parallel_frontend {options.mode} {tag(options)}: {'FAIL' if failures else 'PASS'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
