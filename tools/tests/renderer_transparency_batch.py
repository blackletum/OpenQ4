#!/usr/bin/env python3
"""Live checks of transparency batching and overdraw capping (REN-29).

Every run enters a real map with a hidden, muted client and freezes game time
once the scene is set up, so two captures differ only by what was changed.

  off      the default is byte-identical to a baseline build, also after the
           features were switched on and off again
  parity   the capped pictures equal a baseline build's, which holds whenever only
           the speed of capping changed, and merging draws does not change them
  jumps    in a moving scene merged draws show the exact depth order in every
           frame, so runs that merge or split leave no jump
  fade     with r_transparencyCapSkip a cap that comes in changes no more per frame
           than the moving scene does on average, in even steps between both ends of
           the fade, and a mirror fades along with the view that decides
  skip     a view that is not worth the work is byte-identical to the features off
  stress   render thread modes, resize, vid_restart, map change, stereo and the
           overlay, with Vulkan validation or OpenGL error checks on
  capture  writes the scenes' primitives for openq4-transparency-batch-benchmark
  cost     CPU microseconds of the feature, baseline against candidate
  timing   whole-frame OFF-ON-ON-OFF timings of the frozen scenes
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys

try:
    import numpy as np
    from PIL import Image
except ImportError:
    np = Image = None

ROOT = Path(__file__).resolve().parents[2]
CASES = ("off", "parity", "jumps", "fade", "skip", "stress", "capture", "cost", "timing")
CFG = "transparency_batch.cfg"
LOG = "logs/transparency_batch.log"

FAILURE_TOKENS = (
    "VUID-", "Validation Error", "Vulkan validation:", "GL_CheckErrors", "type=error", "type=undefined", "SYNC-HAZARD", "Unknown command", "GL_INVALID_", "GL error",
    "tracked texture unit", "frame geometry ring overflow", "failed to resume the main rendering scope",
    "shader compile", "program link", "ERROR:",
)
# Printed once error checking is on. A run without it proves nothing about errors.
CHECKING_TOKENS = {"vulkan": "validation enabled (VK_LAYER_KHRONOS_validation", "gl": "OpenGL debug output callback enabled"}

ARENA = (9400.0, -6700.0, 24.0)
ARENA_VIEW = "setviewpos 9400 -6700 72 0 90 0"
BEHIND_VIEW = "setviewpos 9400 -7250 72 0 270 0"
DISTANT_VIEW = "setviewpos 10324 -6964 420 12 0 0"
FIRES = ("effects/fire/column_128.fx", "effects/smoke/slowsmoke_256.fx", "effects/fire/wall_128.fx",
         "effects/smoke/air_defense_smokecolumn.fx", "effects/fire/columnshort_64.fx", "effects/smoke/slowsmoke_64.fx")

# Lightning seeds the particles' shared random numbers from the clock, and effects
# out of view skip frames by the global frame number. Comparing two processes
# needs a run without either. The filter is a substring of the effect name:
# "effects/fire/..." and "effects/smoke/..." share "e/".
#
# Every effect takes from the same random numbers, and how many frames pass before
# a scene is set up depends on the load of the machine. So a scene that brings its
# own effects starts with all others silent. Combat then keeps the blasts and
# leaves out the weapons, whose lightning takes its random numbers from the clock.
# On dirt the barrels play effects/openq4_terrain_barrel_explosion_dirt. Its
# pictures still differ a little between two runs of one build. Give that build
# as both --binary and --baseline to see by how much.
def repeatable(scene: str) -> dict[str, object]:
    return {"bse_singleEffect": "e/" if scene == "ordinary" else "none/", "bse_skipCulledLoopService": 0}


def repeatable_lines(scene: str) -> list[str]:
    lines = scene_lines(scene)
    if scene != "ordinary":
        first = next(i for i, line in enumerate(lines) if line.startswith("spawn "))
        lines.insert(first, "bse_singleEffect barrel" if scene == "combat" else "bse_singleEffect e/")
    return lines


# `spawn` turns an entity by the player's yaw. The mirror's front faces south at angle 0.
def mirror(x: float) -> str:
    return spawn("func_static", "tb_mirror", x, ARENA[1] + 130.0, f'model "{MIRROR_MODEL}" solid 0 angle 0', ARENA[2] + 55.0)


BARREL = ("model models/mapobjects/strogg/barrels/medium1_low.lwo burn 0 health 5 "
          "fx_explode effects/explosions/barrel.fx def_splash_damage damage_explosion")

MIRROR_MODEL = "models/tb_mirror.ase"
RENDER_THREAD_TOKEN = "Render thread started"

RESET = ("r_transparencyBatching 0", "r_transparencyOverdrawCap 0", "r_showTransparencyOverdraw 0",
         "r_transparencyMaxLayers 8", "r_transparencyTileSize 64")


def spawn(cls: str, name: str, x: float, y: float, extra: str = "", z: float = ARENA[2]) -> str:
    return f"spawn {cls} name {name} origin \"{x:.0f} {y:.0f} {z:.0f}\" {extra}".rstrip()


def effects_scene() -> list[str]:
    """Eighteen overlapping fires and smoke columns in front of the camera."""
    lines = ["killMonsters", "killMoveables", "wait 10", ARENA_VIEW]
    for i in range(18):
        x = ARENA[0] + (i % 6 - 2.5) * 70.0
        y = ARENA[1] + 230.0 + (i // 6) * 110.0
        lines.append(spawn("func_fx", f"tb_fx{i}", x, y, f"fx {FIRES[i % len(FIRES)]} loop 1 start_on 1"))
    return lines + ["wait 420"]


def distant_scene() -> list[str]:
    """Twice as many fires farther away: many sprites that fill little of the screen."""
    lines = ["killMonsters", "killMoveables", "wait 10", ARENA_VIEW]
    for i in range(36):
        lines.append(spawn("func_fx", f"tb_fx{i}", ARENA[0] + (i % 12 - 5.5) * 80.0, ARENA[1] + 560.0 + (i // 12) * 70.0,
                           f"fx {FIRES[i % 3 * 2]} loop 1 start_on 1"))
    return lines + ["wait 420"]


def combat_scene() -> list[str]:
    """Exploding barrels among fighting Strogg and marines, stopped in mid-blast."""
    lines = ["killMonsters", "killMoveables", "wait 10", ARENA_VIEW]
    for i in range(4):
        lines.append(spawn("monster_gunner", f"tb_g{i}", ARENA[0] - 300 + 200 * i, ARENA[1] + 620))
        lines.append(spawn("char_marine_hyperblaster", f"tb_m{i}", ARENA[0] - 240 + 160 * i, ARENA[1] + 330))
    for i in range(12):
        lines.append(spawn("moveable_explodingbarrel", f"tb_b{i}", ARENA[0] + (i % 4 - 1.5) * 110.0,
                           ARENA[1] + 260.0 + (i // 4) * 90.0, BARREL))
    lines.append("wait 90")
    for i in range(12):
        lines += [f"damage tb_b{i} 1 damage_explosion", "wait 3"]
    # A barrel hit by a blast goes off 400 ms later.
    return lines + ["wait 34"]


def mirror_scene() -> list[str]:
    """Fires in front of the camera and others behind it, which a mirror shows."""
    lines = ["killMonsters", "killMoveables", "wait 10", ARENA_VIEW]
    for i in range(18):
        ahead = i < 9
        lines.append(spawn("func_fx", f"tb_fx{i}", ARENA[0] + (i % 3 - 1) * 90.0 + (-130.0 if ahead else 60.0),
                           ARENA[1] + (260.0 + i // 3 * 90.0 if ahead else -170.0 - (i // 3 - 3) * 80.0),
                           f"fx {FIRES[i % len(FIRES)]} loop 1 start_on 1"))
    return [*lines, mirror(ARENA[0] + 75.0), "wait 420"]


def behind_scene() -> list[str]:
    """Fires behind the arena view, which shows them only in a mirror."""
    lines = ["killMonsters", "killMoveables", "wait 10", BEHIND_VIEW, "bse_singleEffect e/"]
    for i in range(18):
        lines.append(spawn("func_fx", f"tb_fx{i}", ARENA[0] + (i % 6 - 2.5) * 60.0, ARENA[1] - 780.0 - (i // 6) * 70.0,
                           f"fx {FIRES[i % len(FIRES)]} loop 1 start_on 1"))
    return [*lines, mirror(ARENA[0] + 20.0), "wait 420"]


def ordinary_scene() -> list[str]:
    """The map's own opening battle with its few smoke columns."""
    return [DISTANT_VIEW, "wait 240"]


def hall_scene() -> list[str]:
    """Fires and their smoke in an indoor hall."""
    lines = ["killMonsters", "wait 10", "setviewpos 3568 -5780 -296 0 0 0"]
    for i in range(12):
        lines.append(spawn("func_fx", f"tb_fx{i}", 3568 + 200 + (i // 4) * 90, -5780 + (i % 4 - 1.5) * 80,
                           f"fx {FIRES[i % len(FIRES)]} loop 1 start_on 1", -340))
    return lines + ["wait 300"]


SCENES = {"effects": ("game/airdefense1", effects_scene), "distant": ("game/airdefense1", distant_scene),
          "combat": ("game/airdefense1", combat_scene), "ordinary": ("game/airdefense1", ordinary_scene),
          "mirror": ("game/airdefense1", mirror_scene), "hall": ("game/hub2", hall_scene)}


def frozen(scene: list[str]) -> list[str]:
    return ["noclip", "notarget", "god", "g_showHud 0", "ui_showGun 0", *RESET, "wait 30", *scene, "g_stopTime 1", "wait 20"]


def scene_lines(scene: str) -> list[str]:
    return frozen(SCENES[scene][1]())


def shot(name: str) -> str:
    return f"screenshot screenshots/{name}.png"


def set_cvar(args: list[str], key: str, value: object) -> None:
    if key in args:
        args[args.index(key) + 1] = str(value)
    else:
        args[:0] = ["+set", key, str(value)]


def launch_args(map_name: str) -> list[str]:
    configs = json.loads((ROOT / ".vscode/launch.json").read_text(encoding="utf-8"))["configurations"]
    for cfg in configs:
        args = [a.replace("${workspaceFolder}", str(ROOT)) for a in cfg.get("args", [])]
        if "+map" in args and args[args.index("+map") + 1].startswith("game/") and "r_renderApi" in args:
            args[args.index("+map") + 1] = map_name
            return args
    raise SystemExit("no single-player launch configuration found")


# Set from the command line: where the game data is, and how much longer a slow (software) driver may take.
BASEPATH: str | None = None
SLOWER = 1.0


def run_client(binary: Path, api: str, out: Path, lines: list[str], *, size=(1280, 720), validation=1,
               cvars: dict[str, object] | None = None, timeout=300, map_name="game/airdefense1") -> str:
    """Runs one client to completion and returns its log."""
    out = out.resolve()
    game = out / "baseoq4"
    for folder, pattern in (("screenshots", "*.png"), ("traces", "*.csv"), ("transparency", "*.tbq"), ("logs", "*.log")):
        (game / folder).mkdir(parents=True, exist_ok=True)
        for stale in (game / folder).glob(pattern):
            stale.unlink()
    (game / CFG).write_text("\n".join([*lines, "quit"]) + "\n", encoding="utf-8")
    if any(MIRROR_MODEL in line for line in lines):
        from renderer_vulkan_hdr_combinations import ase_quad

        (game / MIRROR_MODEL).parent.mkdir(exist_ok=True)
        (game / MIRROR_MODEL).write_text(ase_quad("textures/common/mirror", 70.0, 55.0), encoding="ascii")
    args = launch_args(map_name)
    settings: dict[str, object] = {
        "fs_savepath": out, "fs_devpath": out, "logFile": 2, "logFileName": LOG,
        "r_renderApi": api, "r_vkValidation": validation if api == "vulkan" else 0, "r_ignoreGLErrors": 0,
        "r_hiddenWindow": 1, "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0,
        "r_borderlessDefaultMigrated": 1, "r_mode": -1, "r_customWidth": size[0], "r_customHeight": size[1],
        "r_windowWidth": size[0], "r_windowHeight": size[1], "in_mouse": 0, "in_nograb": 1,
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": 1, "com_skipLoadingContinue": 1, "com_allowConsole": 1, "com_maxfps": 0,
        "com_hiddenWindowCap": 0, "com_fixedTic": 1, "r_swapInterval": 0, "g_autoScreenshot": 0,
        "g_autoSkipCinematics": 1, "r_multiSamples": 0, "r_postAA": 0, "r_temporalAA": 0, "r_hdrAutoExposure": 0,
        "sv_cheats": 1, "s_noSound": 1, "ui_retained": 0, "r_transparencyCapSkip": 0,
        "r_transparencyBatching": 0, "r_transparencyOverdrawCap": 0,
    }
    if api == "gl" and validation:
        settings |= {"r_glDebugContext": 1, "r_glDebugOutput": 1}
    if BASEPATH:
        settings["fs_basepath"] = BASEPATH
    settings |= cvars or {}
    for key, value in settings.items():
        set_cvar(args, key, value)
    args += ["+exec", CFG]
    with (out / "stdout.txt").open("w") as stdout, (out / "stderr.txt").open("w") as stderr:
        proc = subprocess.Popen([str(binary.resolve()), *args], cwd=binary.resolve().parent, stdout=stdout, stderr=stderr,
                                creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: object = proc.wait(timeout=timeout * SLOWER)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            code = "timeout"
    path = game / LOG
    text = re.sub(r"\^\d", "", path.read_text(errors="replace")) if path.exists() else ""
    if code != 0:
        raise RuntimeError(f"{out.name}: client exit {code}")
    if validation and CHECKING_TOKENS[api] not in text:
        raise RuntimeError(f"{out.name}: error checking was not active")
    return text


def log_errors(text: str, label: str) -> list[str]:
    found = []
    for line in text.splitlines():
        if any(token in line for token in FAILURE_TOKENS):
            found.append(f"{label}: {line.strip()[:220]}")
    return found[:8]


def statuses(text: str) -> dict[str, dict[str, str]]:
    """The last rendererTransparencyStatus output after each `echo TB_<tag>`."""
    out: dict[str, dict[str, str]] = {}
    tag = None
    for line in text.splitlines():
        match = re.match(r"^TB_(\S+)$", line.strip())
        if match:
            tag = match[1]
        elif tag and "=" in line and ("transparency" in line.lower() or "cpuUs" in line):
            out.setdefault(tag, {}).update(re.findall(r"(\w+)=([^\s,()]+)", line))
    return out


def picture(out: Path, name: str) -> Path:
    path = out / "baseoq4" / "screenshots" / f"{name}.png"
    if not path.exists():
        raise RuntimeError(f"{out.name}: no capture {name}")
    return path


def sha(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def difference(a: Path, b: Path) -> dict[str, float]:
    x = np.asarray(Image.open(a).convert("RGB"), dtype=np.int16)
    y = np.asarray(Image.open(b).convert("RGB"), dtype=np.int16)
    if x.shape != y.shape:
        raise RuntimeError(f"{a.name} and {b.name} differ in size")
    delta = np.abs(x - y)
    return {"changed": int(np.count_nonzero(delta.max(axis=2))), "max": int(delta.max()),
            "mean": round(float(delta.mean()), 5)}


def outside(path: Path, a: Path, b: Path) -> float:
    """How far a picture lies outside of two others, for example by a flash that neither of them shows."""
    image, x, y = (np.asarray(Image.open(p).convert("RGB"), dtype=np.int16) for p in (path, a, b))
    return round(float(np.maximum(0, np.maximum(np.minimum(x, y) - image, image - np.maximum(x, y))).mean()), 5)


def both_runtimes(args, api: str, name: str, scene: str, lines: list[str], errors: list[str], cvars=None,
                  **kw) -> dict[str, Path]:
    dirs = {}
    for label, binary in (("base", args.baseline), ("new", args.binary)):
        out = args.out / f"{name}_{api}_{label}"
        text = run_client(binary, api, out, lines, cvars={**args.device, **(cvars or {})}, map_name=SCENES[scene][0], **kw)
        errors += log_errors(text, out.name)
        dirs[label] = out
    return dirs


def same_in_some_run(args, api: str, name: str, scene: str, lines: list[str], names: tuple[str, ...],
                     errors: list[str]) -> tuple[dict[str, Path], dict[str, list[list[str]]], bool]:
    """Runs both builds until one run of each gives the same bytes for every capture.

    Even an unmodified build does not end every run of a scene in the same state,
    but the same picture cannot come out by chance.
    """
    hashes: dict[str, list[list[str]]] = {"base": [], "new": []}
    dirs: dict[str, Path] = {}
    for _ in range(args.attempts):
        dirs = both_runtimes(args, api, name, scene, lines, errors, repeatable(scene))
        for label, out in dirs.items():
            hashes[label].append([sha(picture(out, n)) for n in names])
        if any(run in hashes["base"] for run in hashes["new"]):
            return dirs, hashes, True
    return dirs, hashes, False


def particles(out: Path, tag: str, label: str, errors: list[str]) -> int:
    """How many particles the feature worked on. Without any, two equal pictures prove nothing."""
    info = statuses((out / "baseoq4" / LOG).read_text(errors="replace"))
    count = int(info.get(tag, {}).get("inputPrims", 0))
    if count == 0:
        errors.append(f"{label}: the scene shows no particles, so nothing was compared")
    return count


def case_off(args, api: str, errors: list[str]) -> dict:
    report = {}
    for scene in args.scenes:
        lines = [*repeatable_lines(scene), shot("off"), "r_transparencyBatching 1", "r_transparencyOverdrawCap 1", "wait 30",
                 "echo TB_on", "rendererTransparencyStatus", *RESET, "wait 6", shot("off_again")]
        dirs, hashes, same = same_in_some_run(args, api, f"off_{scene}", scene, lines, ("off", "off_again"), errors)
        report[scene] = {"identical": same, "hashes": hashes,
                         "particles": particles(dirs["new"], "on", f"off {api} {scene}", errors)}
        for label, runs in hashes.items():
            if any(off != again for off, again in runs):
                errors.append(f"off {api} {scene} {label}: switching the features on and off again changed the picture")
        if not same:
            report[scene]["difference"] = difference(picture(dirs["base"], "off"), picture(dirs["new"], "off"))
            errors.append(f"off {api} {scene}: not byte-identical to the baseline {report[scene]['difference']}")
    return report


MODES = {
    "batch": ("r_transparencyBatching 1",),
    "cap": ("r_transparencyOverdrawCap 1",),
    "both": ("r_transparencyBatching 1", "r_transparencyOverdrawCap 1"),
    "cap2": ("r_transparencyOverdrawCap 1", "r_transparencyMaxLayers 2"),
    "both2": ("r_transparencyBatching 1", "r_transparencyOverdrawCap 1", "r_transparencyMaxLayers 2"),
    "cap24": ("r_transparencyOverdrawCap 1", "r_transparencyTileSize 24", "r_transparencyMaxLayers 3"),
    "both24": ("r_transparencyBatching 1", "r_transparencyOverdrawCap 1", "r_transparencyTileSize 24",
               "r_transparencyMaxLayers 3"),
}
# The same layers in the same order, in fewer draws. Merging moves the colour of a
# stage into the vertices, whose 8 bits may round a layer differently.
MERGED = {"both": "cap", "both2": "cap2", "both24": "cap24"}
ROUNDING_MEAN = 0.05


def case_parity(args, api: str, errors: list[str]) -> dict:
    report = {}
    unmerged = ("off", *MERGED.values())
    for scene in args.scenes:
        lines = repeatable_lines(scene) + [shot("off")]
        for mode, cvars in MODES.items():
            lines += [*RESET, *cvars, "wait 6", f"echo TB_{mode}", "rendererTransparencyStatus", shot(mode)]
        dirs, hashes, same = same_in_some_run(args, api, f"parity_{scene}", scene, lines, unmerged, errors)
        info = statuses((dirs["new"] / "baseoq4" / LOG).read_text(errors="replace"))
        rows: dict[str, object] = {"identical": same, "hashes": hashes,
                                   "particles": particles(dirs["new"], "both", f"parity {api} {scene}", errors)}
        for mode in ("off", *MODES):
            row = {"status": info.get(mode, {})}
            if mode in unmerged and not same:
                row["difference"] = difference(picture(dirs["base"], mode), picture(dirs["new"], mode))
                errors.append(f"parity {api} {scene} {mode}: differs from the baseline {row['difference']}")
            if mode in MERGED:
                for label, out in dirs.items():
                    row[f"merging_changes_{label}"] = difference(picture(out, MERGED[mode]), picture(out, mode))
                if row["merging_changes_new"]["mean"] > ROUNDING_MEAN:
                    errors.append(f"parity {api} {scene} {mode}: merging changes the picture {row['merging_changes_new']}")
            if mode != "off":
                row["against_off"] = difference(picture(dirs["new"], "off"), picture(dirs["new"], mode))
            rows[mode] = row
        report[scene] = rows
    return report


def case_jumps(args, api: str, errors: list[str]) -> dict:
    return {name: measure_jumps(args, api, name, cvars, errors)
            for name, cvars in {"plain": {}, "smoke_lit": {"r_smokeLighting": 1}}.items()}


def measure_jumps(args, api: str, name: str, cvars: dict[str, object], errors: list[str]) -> dict:
    """Stops a moving scene in every frame and draws it with and without merging.

    The capped picture without merging is the exact depth order. What merging
    changes in it may come and go as draws merge and split. The change of that
    error between two frames is the jump it adds to the scene's own motion.
    Smoke lighting lights every draw as a whole, so it must not see the merging.
    The picture with merging alone is that order without the cap. It tells which
    steps of the capped picture come from the order and which from the cap.
    """
    frames = 48
    modes = ("off", "batch", "cap", "both")
    lines = scene_lines("effects")
    for i in range(frames):
        lines += ["g_stopTime 0", f"setviewpos {ARENA[0] + 2 * i:.0f} {ARENA[1] + 3 * i:.0f} 72 0 90 0", "wait 1", "g_stopTime 1", "wait 1"]
        for mode in modes:
            lines += [*RESET, *MODES.get(mode, ()), "wait 1", shot(f"{mode}_{i:02d}")]
        lines += [f"echo TB_{i}", "rendererTransparencyStatus"]
    lines.append("rendererSmokeLightingStatus")
    label = f"jumps {api} {name}"
    out = args.out / f"jumps_{name}_{api}"
    text = run_client(args.binary, api, out, lines, cvars=args.device | cvars)
    errors += log_errors(text, out.name)
    if cvars and not int((re.findall(r"litSurfs=(\d+)", text) or ["0"])[-1]):
        errors.append(f"{label}: no smoke was lit, so nothing was measured")
    info = statuses(text)
    draws = [int(info.get(str(i), {}).get("emittedSurfs", 0)) for i in range(frames)]

    def blocks(delta) -> float:
        """The mean of the 32 x 32 block that changed most."""
        height, width = (n // 32 * 32 for n in delta.shape[:2])
        return float(delta[:height, :width].reshape(height // 32, 32, width // 32, 32, 3).mean(axis=(1, 3, 4)).max())

    last: dict[str, object] = {}
    steps: dict[str, list[float]] = {mode: [] for mode in modes}
    errors_seen, jumps, local = [], [], []
    for i in range(frames):
        now = {mode: np.asarray(Image.open(picture(out, f"{mode}_{i:02d}")).convert("RGB"), dtype=np.int16) for mode in modes}
        now["error"] = now["both"] - now["cap"]
        errors_seen.append(float(np.abs(now["error"]).mean()))
        if last:
            for mode in modes:
                steps[mode].append(float(np.abs(now[mode] - last[mode]).mean()))
            jump = np.abs(now["error"] - last["error"])
            jumps.append(float(jump.mean()))
            local.append(blocks(jump))
        last = now
    report = {"frames": frames, "draws": {"fewest": min(draws), "most": max(draws)},
              "merging_error": {"average": round(statistics.mean(errors_seen), 5), "largest": round(max(errors_seen), 5)},
              "jump": {"average": round(statistics.mean(jumps), 5), "largest": round(max(jumps), 5), "largest_block": round(max(local), 3),
                       "frame": jumps.index(max(jumps)) + 1},
              "scene_step": {mode: {"average": round(statistics.mean(s), 4), "largest": round(max(s), 4)} for mode, s in steps.items()},
              "steps": {mode: [round(v, 4) for v in s] for mode, s in steps.items()}}
    if not min(steps["off"]) or max(draws) == min(draws):
        errors.append(f"{label}: the scene did not move, or no draw merged or split, so nothing was measured")
    if max(jumps) > ROUNDING_MEAN:
        errors.append(f"{label}: merging adds a jump of {max(jumps):.3f} to frame {report['jump']['frame']}")
    if not args.keep:
        shown = {report["jump"]["frame"], steps["cap"].index(max(steps["cap"])) + 1}
        for path in (out / "baseoq4" / "screenshots").glob("*.png"):
            if not {int(path.stem.rsplit("_", 1)[1]), int(path.stem.rsplit("_", 1)[1]) + 1} & shown:
                path.unlink()
    return report


FADE_FRAMES = 128    # CAP_FADE_STEPS in TransparencyBatchCore.h
FADES = {"both": ("r_transparencyBatching 1",), "cap": ("r_transparencyBatching 0",)}


def fade_jumps(step: float, path: float, motion: float) -> list[str]:
    """Why one step of a fade is too large.

    Smoke goes and the fire behind it comes, so the way can be ten times as long as the distance between
    both ends. A share of that distance says nothing about a step; a share of the way does. The scene's
    average motion is steady from run to run, its largest single frame is not."""
    found = []
    if step > 4.0 * path / FADE_FRAMES:
        found.append("one step goes further than four even steps of the fade")
    if step > 2.0 * motion:
        found.append("a step is more than twice the moving scene's average")
    return found


def case_fade(args, api: str, errors: list[str]) -> dict:
    """Captures every frame while the cap comes in, next to the frames of the moving scene."""
    frames, moving = FADE_FRAMES + 16, 65
    lines = scene_lines("effects") + [shot("classic")]
    for name, cvars in FADES.items():
        lines += [*RESET, *cvars, "r_transparencyOverdrawCap 1", "r_transparencyCapSkip 0", "wait 4", shot(f"{name}_capped"),
                  "r_transparencyCapSkip 2", "wait 4", shot(f"{name}_uncapped"), "r_transparencyCapSkip 1"]
        lines += [shot(f"{name}_{i:02d}") for i in range(frames)]
        lines += [f"echo TB_{name}", "rendererTransparencyStatus"]
    for name, cvars in FADES.items():
        for cap in (0, 1):
            lines += [*RESET, *cvars, "r_transparencyOverdrawCap 1", f"r_transparencyCapSkip {0 if cap else 2}", "g_stopTime 0"]
            for i in range(moving):
                lines += ["wait 1", shot(f"moving_{name}_{cap}_{i}")]
    # Capping holds on for a while after the camera left the smoke, then it lets go.
    for name, cvars in FADES.items():
        lines += [*RESET, *cvars, "r_transparencyOverdrawCap 1", "r_transparencyCapSkip 1", "g_stopTime 0", ARENA_VIEW, "wait 170",
                  f"echo TB_{name}_capping", "rendererTransparencyStatus", DISTANT_VIEW, "wait 2", "g_stopTime 1", "wait 4", f"echo TB_{name}_holds", "rendererTransparencyStatus",
                  "wait 260", f"echo TB_{name}_released", "rendererTransparencyStatus", shot(f"{name}_released"),
                  "r_transparencyOverdrawCap 0", "wait 4", shot(f"{name}_without")]
    out = args.out / f"fade_{api}"
    text = run_client(args.binary, api, out, lines, size=args.fade_size, cvars=args.device)
    errors += log_errors(text, out.name)
    report: dict[str, object] = {}
    # How much the classic picture of the running scene changes per frame. It is the same picture for
    # every way to fade, so all stretches count: one may be much calmer than the next.
    classic = [difference(picture(out, f"moving_{name}_0_{i}"), picture(out, f"moving_{name}_0_{i + 1}"))["mean"]
               for name in FADES for i in range(moving - 1)]
    report["motion_classic"] = {"average": statistics.mean(classic), "largest": max(classic)}
    for name in FADES:
        uncapped, capped = (picture(out, f"{name}_{kind}") for kind in ("uncapped", "capped"))
        shots = [uncapped] + [picture(out, f"{name}_{i:02d}") for i in range(frames)]
        steps = [difference(a, b) for a, b in zip(shots, shots[1:])]
        motion, travel = {}, {}
        for cap in (0, 1):
            names = [f"moving_{name}_{cap}_{i}" for i in range(moving)]
            travel[cap] = difference(picture(out, names[0]), picture(out, names[-1]))["mean"]
            motion[cap] = [difference(picture(out, a), picture(out, b))["mean"] for a, b in zip(names, names[1:])]
        fading = [step["mean"] for step in steps if step["mean"] > 0.0] or [0.0]
        row = {"frames": len(shots), "one_step": difference(uncapped, capped),
               "ends_capped": sha(shots[-1]) == sha(capped),
               "released": sha(picture(out, f"{name}_released")) == sha(picture(out, f"{name}_without")),
               "release": [statuses(text).get(f"{name}_{when}", {}).get("capRan") for when in ("capping", "holds", "released")],
               "end_difference": difference(shots[-1], capped),
               "strays": max(outside(frame, uncapped, capped) for frame in shots), "scene_travel": travel,
               "average_step": statistics.mean(fading), "largest_step": max(fading), "path": sum(fading),
               "fade_top": sorted(fading)[-6:],
               **{f"motion_{kind}": {"average": statistics.mean(motion[cap]), "largest": max(motion[cap]),
                                     "top": sorted(motion[cap])[-6:]} for cap, kind in enumerate(("uncapped", "capped"))},
               "steps": [[step["changed"], step["max"], step["mean"]] for step in steps],
               "status": statuses(text).get(name, {})}
        # The same fade four times as fast, which the check has to notice.
        busy = [i for i, step in enumerate(steps) if step["mean"] > 0.0] or [0]
        sparse = shots[busy[0]:busy[-1] + 2:4]
        fast = [difference(a, b)["mean"] for a, b in zip(sparse, sparse[1:])] or [0.0]
        row["fast_step"], row["fast_path"] = max(fast), sum(fast)
        report[name] = row
        if row["status"].get("capRan") != "1" or not any(step["changed"] for step in steps):
            errors.append(f"fade {api} {name}: the cap did not fade in, so nothing was measured")
            continue
        if not row["ends_capped"]:
            errors.append(f"fade {api} {name}: the fade does not end on the capped picture")
        if row["average_step"] > report["motion_classic"]["average"]:
            errors.append(f"fade {api} {name}: the fade changes more than the moving scene does")
        motion_average = report["motion_classic"]["average"]
        errors += [f"fade {api} {name}: {why}" for why in fade_jumps(row["largest_step"], row["path"], motion_average)]
        if not fade_jumps(row["fast_step"], row["fast_path"], motion_average):
            errors.append(f"fade {api} {name}: the check does not notice a fade that is four times as fast")
        if row["strays"] > max(row["one_step"]["mean"], *travel.values()):
            errors.append(f"fade {api} {name}: a frame lies far outside of both ends of the fade")
        if row["release"] != ["1", "1", "0"]:
            errors.append(f"fade {api} {name}: the cap did not run, hold on and let go, so that was not measured")
        elif not row["released"]:
            errors.append(f"fade {api} {name}: a cap that let go does not leave the uncapped picture")

    report["starts_classic"] = all(sha(picture(out, "classic")) == sha(picture(out, f"{name}_uncapped")) for name in FADES)
    if not report["starts_classic"]:
        errors.append(f"fade {api}: the uncapped picture is not the classic one")

    # A mirror follows the main view. Once that has nothing left to cap, the mirror gives up the cap in steps too.
    lines = frozen(behind_scene()) + ["r_transparencyMaxLayers 3"]
    shots_after = 54    # four frames each: 60 until the cap lets go, and the fade
    for name, cvars in FADES.items():
        lines += [*cvars, "r_transparencyOverdrawCap 1", ARENA_VIEW, "r_transparencyCapSkip 2", "wait 4", shot(f"{name}_uncapped"),
                  "r_transparencyCapSkip 0", "wait 4", shot(f"{name}_capped"), "r_transparencyCapSkip 1", BEHIND_VIEW, "wait 170",
                  f"echo TB_{name}_capping", "rendererTransparencyStatus", ARENA_VIEW, "wait 2",
                  f"echo TB_{name}_turned", "rendererTransparencyStatus"]
        for i in range(shots_after):
            lines += [shot(f"{name}_{i:02d}"), "wait 3"]
    out = args.out / f"follow_{api}"
    text = run_client(args.binary, api, out, lines, cvars={**args.device, "bse_singleEffect": "none/", "bse_skipCulledLoopService": 0})
    errors += log_errors(text, out.name)
    for name in FADES:
        uncapped, capped = (picture(out, f"{name}_{kind}") for kind in ("uncapped", "capped"))
        shots = [picture(out, f"{name}_{i:02d}") for i in range(shots_after)]
        steps = [difference(a, b)["mean"] for a, b in zip(shots, shots[1:])]
        info = {when: statuses(text).get(f"{name}_{when}", {}) for when in ("capping", "turned")}
        row = {"one_step": difference(uncapped, capped), "steps": steps, "status": info,
               "starts_capped": sha(shots[0]) == sha(capped), "ends_uncapped": sha(shots[-1]) == sha(uncapped)}
        report[f"follow_{name}"] = row
        if info["capping"].get("capRan") != "1" or int(info["turned"].get("dropped", 0)) != 0 or not row["one_step"]["changed"]:
            errors.append(f"fade {api} {name}: the mirror had no cap to give up, so nothing was measured")
        elif not row["starts_capped"] or not row["ends_uncapped"]:
            errors.append(f"fade {api} {name}: the mirror does not go from the capped to the uncapped picture")
        elif max(steps) > 0.5 * row["one_step"]["mean"]:
            errors.append(f"fade {api} {name}: the mirror gives up its cap in one step")

    return report


def case_skip(args, api: str, errors: list[str]) -> dict:
    """Which scenes are left to the classic path, and that these are exactly the picture without the features."""
    report = {}
    for scene in args.scenes:
        lines = scene_lines(scene) + ["wait 20", shot("off")]
        for mode in ("batch", "cap", "both"):
            lines += [*RESET, *MODES[mode], "r_transparencyCapSkip 1", "wait 200", f"echo TB_{mode}", "rendererTransparencyStatus", shot(mode)]
        out = args.out / f"skip_{scene}_{api}"
        text = run_client(args.binary, api, out, lines, cvars=args.device, map_name=SCENES[scene][0])
        errors += log_errors(text, out.name)
        rows = {}
        for mode in ("batch", "cap", "both"):
            info = statuses(text).get(mode, {})
            skipped = info.get("capRan") == "0" and info.get("emittedSurfs") == "0"
            rows[mode] = {"skipped": skipped, "identical": sha(picture(out, "off")) == sha(picture(out, mode)),
                          **{k: info.get(k) for k in ("translucentSurfs", "savedEstUs", "costEstUs", "cpuUs")}}
            if skipped and not rows[mode]["identical"]:
                errors.append(f"skip {api} {scene} {mode}: a skipped view is not the picture without the feature")
            if scene == "effects" and mode != "batch" and info.get("capRan") != "1":
                errors.append(f"skip {api} {scene} {mode}: the dense scene was not capped, so the decision was not measured")
            if not info or not skipped and (scene == "ordinary" or mode == "batch"):
                errors.append(f"skip {api} {scene} {mode}: was not left to the classic path")
        report[scene] = rows
    return report


def case_stress(args, api: str, errors: list[str]) -> dict:
    """Error checking on, features on, through everything that rebuilds renderer state."""
    on = ["r_transparencyBatching 1", "r_transparencyOverdrawCap 1", "r_transparencyMaxLayers 3"]
    report = {}
    threads = (0, 1, 2) if api == "vulkan" else (0,)
    for thread in threads:
        lines = scene_lines("effects") + on + [
            "wait 20", "echo TB_on", "rendererTransparencyStatus", shot("on"),
            "r_showTransparencyOverdraw 1", "wait 6", shot("heat"), "r_showTransparencyOverdraw 0",
            "r_transparencyCapSkip 1", "wait 40", "r_transparencyOverdrawCap 0", "wait 4", "r_transparencyOverdrawCap 1", "wait 40",
            "r_customWidth 1600", "r_customHeight 900", "r_windowWidth 1600", "r_windowHeight 900", "vid_restart", "wait 40",
            shot("resized"), "echo TB_resized", "rendererTransparencyStatus",
            "r_customWidth 1280", "r_customHeight 720", "r_windowWidth 1280", "r_windowHeight 720", "vid_restart", "wait 40",
            "g_stopTime 0", "wait 60", "r_stereo3D 1", "wait 30", "echo TB_stereo", "rendererTransparencyStatus",
            "r_stereo3D 0", "wait 10", "map game/hub2", "wait 120", "echo TB_map", "rendererTransparencyStatus", shot("map"),
        ]
        out = args.out / f"stress_{api}_{thread}"
        text = run_client(args.binary, api, out, lines, cvars={**args.device, "r_vkRenderThread": thread}, timeout=420)
        errors += log_errors(text, out.name)
        info = statuses(text)
        report[f"render_thread_{thread}"] = {"status": info}
        for tag, grid in {"on": "20x12", "resized": "25x15", "stereo": "10x12"}.items():
            seen = info.get(tag, {})
            if seen.get("grid") != grid or seen.get("capRan") != "1" or int(seen.get("dropped", 0)) == 0:
                errors.append(f"{out.name} {tag}: the cap did not run on a {grid} grid")
        if int(info.get("map", {}).get("translucentSurfs", 0)) == 0:
            errors.append(f"{out.name}: the second map shows no translucent surface")
        if thread and RENDER_THREAD_TOKEN not in text:
            errors.append(f"{out.name}: the render thread did not start")

    out = args.out / f"mirror_{api}"
    text = run_client(args.binary, api, out, scene_lines("mirror") + [shot("off"), *on, "wait 6", shot("on"), "echo TB_mirror",
                      "rendererTransparencyStatus", *RESET, "wait 6", shot("again")], cvars=args.device)
    errors += log_errors(text, out.name)
    report["mirror"] = {"status": statuses(text), "changed": difference(picture(out, "off"), picture(out, "on"))}
    if not report["mirror"]["changed"]["changed"]:
        errors.append(f"stress {api}: the features change nothing in the mirror scene")
    if sha(picture(out, "off")) != sha(picture(out, "again")):
        errors.append(f"stress {api}: the mirror scene does not come back when the features go off")

    if api == "vulkan":
        # The same frozen frame in every mode of one process.
        lines = scene_lines("effects")
        for thread in threads:
            lines += [f"r_vkRenderThread {thread}", *RESET, "wait 20", shot(f"off_{thread}"), *on, "wait 20", shot(f"on_{thread}")]
        out = args.out / f"threads_{api}"
        text = run_client(args.binary, api, out, lines, cvars=args.device)
        errors += log_errors(text, out.name)
        report["pictures"] = {state: [sha(picture(out, f"{state}_{thread}")) for thread in threads] for state in ("off", "on")}
        if any(len(set(found)) != 1 for found in report["pictures"].values()):
            errors.append(f"stress {api}: the picture depends on r_vkRenderThread")
        if set(report["pictures"]["off"]) & set(report["pictures"]["on"]) or RENDER_THREAD_TOKEN not in text:
            errors.append(f"stress {api}: the features or the render thread did not run")
    return report


def case_capture(args, api: str, errors: list[str]) -> dict:
    report = {}
    for scene in args.scenes:
        lines = scene_lines(scene) + ["r_transparencyBatching 1", "r_transparencyOverdrawCap 1", "wait 4", "echo TB_scene",
                                      "rendererTransparencyStatus", "rendererTransparencyStatus capture", "wait 4", shot("scene")]
        out = args.out / f"capture_{scene}_{api}"
        text = run_client(args.binary, api, out, lines, validation=0, cvars=args.device, size=args.size, map_name=SCENES[scene][0])
        errors += log_errors(text, out.name)
        files = sorted((out / "baseoq4" / "transparency").glob("*.tbq"))
        report[scene] = {"files": [str(f) for f in files], "status": statuses(text).get("scene", {})}
        if not files:
            errors.append(f"capture {scene}: nothing was written")
    return report


def case_cost(args, api: str, errors: list[str]) -> dict:
    """What the feature costs the front end, sampled over many frames of the same frozen scene."""
    report = {}
    for scene in args.scenes:
        lines = scene_lines(scene)
        for mode in ("batch", "cap", "both"):
            lines += [*RESET, *MODES[mode], "wait 30"]
            for i in range(24):
                lines += [f"echo TB_{mode}.{i}", "rendererTransparencyStatus", "wait 3"]
        dirs = both_runtimes(args, api, f"cost_{scene}", scene, lines, errors, validation=0, size=args.size)
        rows = {}
        for label, out in dirs.items():
            info = statuses((out / "baseoq4" / LOG).read_text(errors="replace"))
            for mode in ("batch", "cap", "both"):
                samples = [float(v["cpuUs"]) for k, v in info.items() if k.startswith(mode + ".") and "cpuUs" in v]
                if not samples:
                    errors.append(f"cost {scene} {label} {mode}: no samples")
                    continue
                rows[f"{mode}_{label}"] = {"median": statistics.median(samples), "min": min(samples), "n": len(samples),
                                           "prims": info[f"{mode}.0"].get("prims", info[f"{mode}.0"].get("inputPrims"))}
        report[scene] = rows
    return report


def read_trace(path: Path, keep: int) -> dict[str, list[float]]:
    rows = list(csv.DictReader(path.open()))[-keep:]
    return {"cpu": [float(r["cpuUs"]) for r in rows if float(r["cpuUs"]) > 0],
            "gpu": [float(r["gpuUs"]) for r in rows if r["gpuValid"] == "1" and float(r["gpuUs"]) > 0]}


def case_timing(args, api: str, errors: list[str]) -> dict:
    """Short blocks in turn. Only blocks of one round are compared, as the load of the machine drifts."""
    report = {}
    on = [f"r_transparencyBatching {int('batch' in args.timed or 'both' in args.timed)}",
          f"r_transparencyOverdrawCap {int('cap' in args.timed or 'both' in args.timed)}",
          f"r_transparencyCapSkip {args.cap_skip}"]
    keep = args.leg - FADE_FRAMES - 2
    for scene in args.scenes:
        lines = scene_lines(scene) + ["r_rendererMetrics 1", "wait 60"]
        order = ["off", "on", "on", "off"] * args.rounds
        for i, state in enumerate(order):
            lines += [*(on if state == "on" else RESET), f"wait {args.leg}", f"echo TB_{state}.{i}", "rendererTransparencyStatus",
                      f"rendererBenchmarkCapture traces/{i:02d}_{state}.csv"]
        out = args.out / f"timing_{scene}_{api}_{args.size[1]}_{args.timed}_{args.label}"
        text = run_client(args.binary, api, out, lines, validation=0, size=args.size, map_name=SCENES[scene][0],
                          cvars={**args.device, "r_rendererGpuTimers": 1})
        errors += log_errors(text, out.name)
        info = statuses(text)
        blocks = []
        for i, state in enumerate(order):
            trace = read_trace(out / "baseoq4" / "traces" / f"{i:02d}_{state}.csv", keep)
            blocks.append({"state": state, **{k: statistics.median(v) if v else None for k, v in trace.items()}})
        row: dict[str, object] = {"blocks": blocks, "status": info.get("on.1", {})}
        for kind in ("cpu", "gpu"):
            values = [b[kind] for b in blocks]
            if not all(values):
                continue
            changes, drifts = [], []
            for i in range(0, len(values), 4):
                off_a, on_a, on_b, off_b = values[i:i + 4]
                changes.append(100.0 * (on_a + on_b - off_a - off_b) / (off_a + off_b))
                drifts.append(100.0 * abs(off_b - off_a) / (0.5 * (off_a + off_b)))
            row[kind] = {f"{state}_us": round(statistics.median(b[kind] for b in blocks if b["state"] == state), 1) for state in ("off", "on")}
            row[kind] |= {"change_pct": round(statistics.median(changes), 2), "changes_pct": [round(v, 2) for v in changes],
                          "off_against_off_pct": round(statistics.median(drifts), 2), "off_against_off_worst_pct": round(max(drifts), 2)}
        report[scene] = row
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, required=True, help="client of the build under test")
    parser.add_argument("--baseline", type=Path, help="client of an unmodified build (off, parity and cost)")
    parser.add_argument("--out", type=Path, default=ROOT / ".tmp" / "transparency_batch")
    parser.add_argument("--case", nargs="+", choices=CASES, default=["jumps", "fade", "skip", "stress"])
    parser.add_argument("--api", nargs="+", choices=("gl", "vulkan"), default=["vulkan", "gl"])
    parser.add_argument("--scenes", nargs="+", choices=tuple(SCENES), default=list(SCENES))
    parser.add_argument("--size", default="1280x720", help="for capture, cost and timing")
    parser.add_argument("--fade-size", default="1280x720")
    parser.add_argument("--vk-device", help="r_vkDevice index of the GPU to use")
    parser.add_argument("--timed", choices=("batch", "cap", "both"), default="both")
    parser.add_argument("--cap-skip", type=int, choices=(0, 1), default=1)
    parser.add_argument("--rounds", type=int, default=6, help="OFF-ON-ON-OFF rounds of the timing case")
    parser.add_argument("--leg", type=int, default=270, help="frames of a timing block; all but the first 130, which hold the fade, count")
    parser.add_argument("--attempts", type=int, default=4, help="runs of each build for off and parity")
    parser.add_argument("--keep", action="store_true", help="keep every picture of the jumps case, not only its worst frames")
    parser.add_argument("--label", default="run")
    parser.add_argument("--basepath", help="Quake 4 installation, when the client cannot find it")
    parser.add_argument("--slower", type=float, default=1.0, help="multiplies the time limits, for software drivers")
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE", help="another setting for every run")
    args = parser.parse_args()
    global BASEPATH, SLOWER
    BASEPATH, SLOWER = args.basepath, args.slower
    if np is None:
        parser.error("Pillow and NumPy are required")
    if args.baseline is None and {"off", "parity", "cost"} & set(args.case):
        parser.error("--baseline is required for off, parity and cost")
    args.size = tuple(int(v) for v in args.size.split("x"))
    args.fade_size = tuple(int(v) for v in args.fade_size.split("x"))
    args.device = dict(pair.split("=", 1) for pair in args.set)
    if args.vk_device is not None:
        args.device["r_vkDevice"] = args.vk_device
    args.out.mkdir(parents=True, exist_ok=True)

    errors: list[str] = []
    report: dict[str, object] = {"binary": str(args.binary), "size": args.size, "sha256": {
        path.name: sha(path) for path in [args.binary, *sorted(args.binary.parent.glob("renderer-*")),
                                          *sorted((args.binary.parent / "baseoq4").glob("game_*"))]
        if path.suffix in (".exe", ".dll", ".so", ".dylib", "")}}
    for case in args.case:
        for api in args.api:
            try:
                report[f"{case}_{api}"] = globals()[f"case_{case}"](args, api, errors)
            except RuntimeError as failure:
                errors.append(f"{case} {api}: {failure}")
    report["errors"] = errors
    name = f"report_{'_'.join(args.case)}_{'_'.join(args.api)}_{args.size[1]}_{args.label}.json"
    (args.out / name).write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=1))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
