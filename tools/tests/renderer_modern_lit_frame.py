#!/usr/bin/env python3
"""Compare the aggregate modern OpenGL lit frame with ARB2 on stock views.

Every view is frozen (g_stopTime 1, one simulation tic per presented frame) and
drawn by ARB2, by the modern path, by the modern path with the view-weapon shape
rolled back, and by ARB2 again, all in one process and from one game state. The
weapon is shown, hidden, zoomed and fired. gfxInfo has to prove which path drew
each capture: a modern capture that declined is a failure, not a match.

  --baseline <client>  compares the client's frames without the modern path byte
                       for byte with an unmodified client's, and its frames
                       after the path was used with its own from before. Effects
                       are off, because their timing differs from run to run.
                       The weapon's idle sway and a flickering light still do,
                       so each client runs --runs times: a capture passes when
                       both clients drew the same frame, or differ by no more
                       than two unmodified runs do. --set r_renderApi=vulkan
                       compares the Vulkan renderer the same way.
  --lifetimes          keeps the modern path on while images, declarations and
                       shaders are reloaded, the window is resized, the video
                       system restarts and the map changes, and compares the
                       frame after each with ARB2's. Run it with
                       --set r_rendererMaterialRecordReuse=2, which checks
                       every reused material record against a rebuilt one.
  --timings            measures paired ARB2 / modern CPU and GPU frame times
                       instead of comparing images; --variant adds a modern run
                       with other CVar values to every round.

The renderer self-tests the path relies on run in renderer_validation_matrix.py,
which starts each one with the settings it is written for.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]

MODERN_CVARS = (
    "r_rendererModernExecutor", "r_rendererModernSubmit", "r_rendererModernOpaque",
    "r_rendererModernDeferred", "r_rendererForwardPlus", "r_rendererModernVisible",
)
SHAPES_ALL = 2047
SHAPE_DEPTH_HACK = 1024

FAILURE_TOKENS = (
    "GL_INVALID_", "GL_OUT_OF_MEMORY", "GL_STACK_", "Unknown command", "self-test failed", "self-test FAILED",
    "screenshot: bad dimensions", "tracked texture unit", "failed to link", "link failed", "compile failed",
    "frame geometry ring overflow", "cross-check mismatch",
    # What the driver itself calls an error or undefined, with --gl-debug
    "type=error", "type=undefined",
    # Vulkan, with --set r_vkValidation=1
    "Vulkan validation:", "VUID-", "instance creation with validation failed",
)

BASE_CVARS: dict[str, object] = {
    "r_renderApi": "gl", "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0,
    "r_borderlessDefaultMigrated": 1, "r_hiddenWindow": 1, "r_mode": -1, "r_swapInterval": 0,
    "in_mouse": 0, "in_nograb": 1, "in_joystick": 0, "s_noSound": 1,
    "win_allowMultipleInstances": 1, "sys_allowMultipleInstances": 1,
    "com_skipLoadingContinue": 1, "com_loadingContinueAutoAdvance": 1, "com_allowConsole": 1,
    "com_maxfps": 60, "com_fixedTic": 1, "developer": 1, "logFile": 2, "logFileName": "logs/openq4.log",
    "g_autoScreenshot": 0, "g_autoSkipCinematics": 1, "sv_cheats": 1, "si_pure": 0,
    "r_ignoreGLErrors": 0, "r_multiSamples": 0, "r_temporalAA": 0, "r_screenFraction": 100,
    "r_bloom": 0, "r_ssao": 0, "r_postAA": 0, "r_motionBlur": 0,
    # Without tone mapping both paths draw display-referred values straight into
    # the window; --set r_hdrToneMap=1 puts both in the FP16 scene target.
    "r_hdrToneMap": 0, "r_hdrAutoExposure": 0,
    # The volumetric pass declines a modern-owned view by name, so a comparison
    # with it on would measure its haze and not the lit frame.
    "r_rendererFroxelVolumetrics": 0,
    "r_rendererModernQuality": 1, "r_rendererModernLightingParity": 0, "r_rendererModernAutoPromote": 0,
    "r_rendererGpuTimers": 1, "ui_autoJoin": 1, "ui_showGun": 1, "g_showHud": 0,
    "fs_game": "baseoq4", "ui_retained": 1, "si_gameType": "singleplayer",
}

# Settings a map may as well get once it is loaded.
LATE_CVARS = ("g_showHud", "r_hdrAutoExposure", "r_bloom", "r_motionBlur", "r_ssao", "r_postAA",
              "r_rendererModernAutoPromote", "r_rendererModernLightingParity")

SHADOW_MODES: dict[str, dict[str, object]] = {
    "unshadowed": {"r_shadows": 0, "r_useShadowMap": 0},
    "stencil": {"r_shadows": 1, "r_useShadowMap": 0},
    "shadowmap": {"r_shadows": 1, "r_useShadowMap": 1, "r_shadowMapPointLights": 1, "r_shadowMapCSM": 1},
}

# Each view: a name and the command that places the player.
VIEWS: dict[str, tuple[str, tuple[tuple[str, str], ...]]] = {
    "airdefense1": ("game/airdefense1", (
        ("field", "setviewpos 10200 -6800 40 0 170 0"),
        ("arena", "setviewpos 9400 -6700 72 0 90 0"),
    )),
    "hub2": ("game/hub2", (
        ("hall", "setviewpos 3568 -5780 -296 0 0 0"),
        ("hallback", "setviewpos 3568 -5780 -296 0 180 0"),
    )),
    "q4dm1": ("mp/q4dm1", (
        ("spawn", ""),
    )),
    "airdefense2": ("game/airdefense2", (
        ("start", ""),
    )),
}

# Views only the image comparison takes, once. The eye stands at a wall, so no weapon is drawn.
WEAPONLESS_VIEWS: dict[str, tuple[tuple[str, str], ...]] = {
    # more shadow-mapped lights than a view gets maps for, of like importance
    "q4dm1": (("lamps", "setviewpos -3100 3673 260 0 78 0"),),
}

# Each entry: the weapon, commands once it is raised, commands just before the freeze.
WEAPONS: dict[str, tuple[str, tuple[str, ...], tuple[str, ...]]] = {
    "machinegun": ("weapon_machinegun", (), ()),
    "machinegun_scope": ("weapon_machinegun", ("testWeaponScope 1", "wait 30"), ()),
    "machinegun_fire": ("weapon_machinegun", (), ("openq4_testInput 400 attack", "wait 9")),
    "shotgun": ("weapon_shotgun", (), ()),
    "hyperblaster_fire": ("weapon_hyperblaster", (), ("openq4_testInput 600 attack", "wait 12")),
    "nailgun": ("weapon_nailgun", (), ()),
    "railgun": ("weapon_railgun", (), ()),
    "rocketlauncher_fire": ("weapon_rocketlauncher", (), ("openq4_testInput 200 attack", "wait 4")),
    # Its beam is drawn anew every frame, game time or not, so it is only compared idle.
    "lightninggun": ("weapon_lightninggun", (), ()),
    # So are the sparks in its core. freeze_commands() turns the effects on again.
    "dmg": ("weapon_dmg", ("bse_enabled 0", "wait 30"), ()),
    "gunfov": ("weapon_machinegun", ("cl_gunfov 60",), ()),
}
DEFAULT_WEAPONS = {
    "airdefense1": ("machinegun", "machinegun_scope", "machinegun_fire", "railgun", "gunfov"),
    "hub2": ("shotgun", "hyperblaster_fire", "nailgun", "lightninggun"),
    "q4dm1": ("machinegun", "rocketlauncher_fire", "dmg"),
    "airdefense2": ("machinegun",),
}

def path_commands(modern: bool, shapes: int) -> list[str]:
    commands = [f"{name} {int(modern)}" for name in MODERN_CVARS]
    if modern:
        commands.append(f"r_rendererModernClassicShapes {shapes}")
    return commands


# The engine keeps 64 startup commands and drops the rest with a warning. Without
# the +exec at the end a client would never leave its map, so whatever does not
# fit is set by the script instead.
STARTUP_COMMANDS = 64


def client_commands(cvars: dict[str, object], save: Path, basepath: Path, map_name: str, config: str) -> tuple[list[str], list[str]]:
    values = dict(BASE_CVARS)
    values.update(cvars)
    values.update({"fs_savepath": save, "fs_devpath": save, "fs_basepath": basepath})
    late: list[str] = []
    for name in reversed(LATE_CVARS):
        if len(values) + 2 > STARTUP_COMMANDS and name in values:
            late.append(f"{name} {values.pop(name)}")
    arguments: list[str] = []
    for name, value in values.items():
        arguments += ["+set", name, str(value)]
    if arguments.count("+set") + 2 > STARTUP_COMMANDS:
        raise SystemExit("too many settings: the engine would drop startup commands")
    return arguments + ["+map", map_name, "+exec", config], late


def run_client(binary: Path, save: Path, basepath: Path, map_name: str, cvars: dict[str, object],
               lines: list[str], timeout: int) -> tuple[int | str, str]:
    save = save.resolve()
    config = save / "baseoq4" / "litframe.cfg"
    config.parent.mkdir(parents=True, exist_ok=True)
    # Start from clean settings and captures; the engine's own content-addressed
    # caches may stay, because rebuilding them dominates a run's load time.
    for old in config.parent.iterdir():
        if old.is_dir() and old.name != "generated":
            shutil.rmtree(old)
        elif old.is_file():
            old.unlink()
    arguments, late = client_commands(cvars, save, basepath, map_name, config.name)
    config.write_text("\n".join(late + lines) + "\n", encoding="utf-8")
    with (save / "stdout.txt").open("w") as stdout:
        process = subprocess.Popen([str(binary), *arguments], cwd=str(binary.parent), stdout=stdout,
                                   stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: int | str = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = "timeout"
    log = save / "baseoq4" / "logs" / "openq4.log"
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    return code, re.sub(r"\^[0-9a-zA-Z:]", "", text)


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def compare(a: Path, b: Path, mask: Path | None = None) -> dict[str, float]:
    """Mean and maximum channel difference; with a mask, only where it is set."""
    from PIL import Image, ImageChops
    first, second = Image.open(a).convert("RGB"), Image.open(b).convert("RGB")
    if first.size != second.size:
        raise AssertionError(f"{a.name} is {first.size}, {b.name} is {second.size}")
    difference = ImageChops.difference(first, second)
    red, green, blue = difference.split()
    peak = ImageChops.lighter(ImageChops.lighter(red, green), blue)
    region = Image.open(mask).convert("L") if mask is not None else None
    histogram = difference.histogram(region)
    peaks = peak.histogram(region)
    pixels = sum(peaks)
    total = sum(level * (histogram[level] + histogram[256 + level] + histogram[512 + level]) for level in range(256))
    return {
        "pixels": pixels,
        "mean": round(total / max(1, pixels * 3), 5),
        "over2": round(100.0 * sum(peaks[3:]) / max(1, pixels), 4),
        "over16": round(100.0 * sum(peaks[17:]) / max(1, pixels), 4),
        "max": max((level for level in range(256) if peaks[level]), default=0),
    }


def write_mask(shown: Path, hidden: Path, out: Path) -> int:
    """White where drawing the view weapon changed ARB2's frame."""
    from PIL import Image, ImageChops
    red, green, blue = ImageChops.difference(Image.open(shown).convert("RGB"), Image.open(hidden).convert("RGB")).split()
    mask = ImageChops.lighter(ImageChops.lighter(red, green), blue).point(lambda level: 255 if level > 0 else 0)
    mask.save(out)
    return mask.histogram()[255]


def write_difference(a: Path, b: Path, out: Path) -> None:
    from PIL import Image, ImageChops
    ImageChops.difference(Image.open(a).convert("RGB"), Image.open(b).convert("RGB")).point(
        lambda level: min(255, level * 16)).save(out)


def section(log: str, marker: str) -> str:
    start = log.rfind(f"LITFRAME {marker} BEGIN")
    end = log.find(f"LITFRAME {marker} END", start)
    return log[start:end] if start >= 0 and end > start else ""


def ownership(info: str) -> dict[str, object]:
    def number(pattern: str) -> int:
        match = re.search(pattern, info)
        return int(match[1]) if match else -1

    def line_after(label: str) -> str:
        match = re.search(re.escape(label) + r"([^\n]*)", info)
        return match[1] if match else ""

    classic = line_after("Modern classic lighting:")
    decline = re.search(r"decline=(.*?) singlePass=", classic)
    proof = re.search(r"Modern material proof: proven=(\d+) refusal=([^\n]*)", info)
    blocker = re.search(r"blocker='([^']*)'", line_after("Modern visible frame:"))
    fields = {name: int(value) for name, value in re.findall(r"(\w+)=(-?\d+)", classic)}
    return {
        "executed": number(r"Modern visible frame:[^\n]*? exec=(\d+)"),
        "composed": number(r"Modern visible frame:[^\n]*? composed=(\d+)"),
        "blocked": number(r"Modern visible frame:[^\n]*? blocked=(\d+)"),
        "blocker": blocker[1] if blocker else "",
        "decline": decline[1] if decline else "",
        "proven": int(proof[1]) if proof else -1,
        "refusal": proof[2].strip() if proof else "",
        "viewmodel": number(r"Modern forward\+:[^\n]*? viewmodel=(\d+)"),
        "forwardDraws": number(r"Modern forward\+:[^\n]*? draws=(\d+)"),
        "lights": fields.get("lights", -1), "shadowMapped": fields.get("shadowMapped", -1),
        "stencilLights": fields.get("stencilLights", -1), "singlePass": fields.get("singlePass", -1),
        "ambientDraws": fields.get("ambientDraws", -1), "translucent": fields.get("translucent", -1),
        "deferGrid": fields.get("deferGrid", -1), "deferFog": fields.get("deferFog", -1),
        "residual": {name: int(count) for name, count in
                     re.findall(r"([\w-]+)=(\d+)", line_after("Modern classic residual lights:")) if count != "0"},
        "timing": line_after("Modern GL timing(us):").strip(),
        "gpuPasses": line_after("GL GPU pass timing(us):").strip(),
    }


def shot(name: str) -> list[str]:
    return [f"screenshot screenshots/{name}.tga", "wait 3"]


def report(name: str) -> list[str]:
    return [f"echo LITFRAME {name} BEGIN", "gfxInfo", f"echo LITFRAME {name} END"]


def freeze_commands(place: str, weapon: str) -> list[str]:
    entity, raised, last = WEAPONS[weapon]
    lines = ["g_stopTime 0", "openq4_testInput 0", "testWeaponScope 0", "cl_gunfov 0", "bse_enabled 1", "give ammo"]
    if place:
        lines.append(place)
    return lines + [f"testWeaponScope {entity}", "wait 150", *raised, *last, "g_stopTime 1", "wait 12"]


STILL_FRAMES = (7, 20, 37)


def capture_script(captures, shapes: int) -> list[str]:
    lines = ["wait 90", "god", "notarget", "noclip", "give all", "wait 10"]
    modern, classic = path_commands(True, shapes), path_commands(False, shapes)
    for view, place, weapon, _ in captures:
        name = f"{view}_{weapon}"
        lines += freeze_commands(place, weapon) + classic + ["wait 6"]
        lines += shot(f"{name}_arb2") + shot(f"{name}_arb2_again")
        lines += modern + ["wait 10"] + shot(f"{name}_modern") + report(f"{name}_modern")
        # frames apart by no common step: whatever takes turns must not line up with them
        for index, frames in enumerate(STILL_FRAMES):
            lines += [f"wait {frames}"] + shot(f"{name}_modern_still{index}")
        lines += [f"r_rendererModernClassicShapes {shapes & ~SHAPE_DEPTH_HACK}", "wait 6"]
        lines += shot(f"{name}_rollback") + report(f"{name}_rollback")
        lines += classic + ["wait 6"] + shot(f"{name}_after")
        lines += ["ui_showGun 0", "wait 8"] + shot(f"{name}_hidden")
        lines += modern + ["wait 10"] + shot(f"{name}_hidden_modern") + report(f"{name}_hidden_modern")
        lines += classic + ["wait 4", "ui_showGun 1", "wait 8"]
    return lines + ["g_stopTime 0", "wait 4", "quit"]


def identity_script(views, weapons, shapes: int) -> list[str]:
    lines = ["wait 90", "god", "notarget", "noclip", "give all", "wait 10"]
    toggle = path_commands(True, shapes) + ["wait 10"] + path_commands(False, shapes) + ["wait 6"]
    # Everything is captured once before the modern path has drawn anything. Then
    # the path is used at every place and each frame captured on both sides of it,
    # with the weapon hidden meanwhile so that both clients own the modern frame.
    for used in (False, True):
        for view, place in views:
            for weapon in weapons:
                name = f"{view}_{weapon}"
                lines += freeze_commands(place, weapon)
                if used:
                    # Hiding the weapon ends its muzzle flash, so do it before the first of the two frames as well.
                    lines += ["ui_showGun 0", "wait 8", "ui_showGun 1", "wait 8"]
                lines += shot(f"{name}_{'before' if used else 'off'}") + ["ui_showGun 0", "wait 8"]
                lines += shot(f"{name}_{'hidden_before' if used else 'hidden'}")
                if used:
                    lines += toggle + shot(f"{name}_hidden_after") + ["ui_showGun 1", "wait 8"] + shot(f"{name}_after")
                lines += ["ui_showGun 1", "wait 8"]
    return lines + ["g_stopTime 0", "wait 4", "quit"]


# What can happen to the renderer's resources while the modern path is on. Each
# entry: a name, whether the map starts anew, and the commands.
def lifetime_events(map_name: str, width: int, height: int) -> list[tuple[str, bool, list[str]]]:
    other = next(name for name, _ in VIEWS.values() if name != map_name)

    def resize(to_width: int, to_height: int) -> list[str]:
        return [f"r_customWidth {to_width}", f"r_customHeight {to_height}", f"r_windowWidth {to_width}",
                f"r_windowHeight {to_height}", "vid_restart partial", "wait 60"]

    return [
        ("start", False, []),
        ("images", False, ["reloadImages all", "wait 30"]),
        ("decls", False, ["reloadDecls all", "wait 30"]),
        ("shaders", False, ["rendererShaderLibraryReload", "wait 30"]),
        ("smaller", False, resize(width * 3 // 4, height * 3 // 4)),
        ("larger", False, resize(width, height)),
        ("restart", False, ["vid_restart", "wait 60"]),
        ("othermap", True, ["g_stopTime 0", f"map {other}", "wait 90"]),
        ("mapagain", True, ["g_stopTime 0", f"map {map_name}", "wait 90"]),
    ]


def lifetime_script(events, place: str, weapon: str, shapes: int) -> list[str]:
    cheats = ["god", "notarget", "noclip", "give all", "wait 10"]
    modern, classic = path_commands(True, shapes), path_commands(False, shapes)
    lines = ["wait 90", *cheats, *freeze_commands(place, weapon), *modern, "wait 20"]
    for name, restarted, commands in events:
        lines += commands
        if restarted:
            lines += cheats + freeze_commands(place if name == "mapagain" else "", weapon)
        lines += ["wait 10"] + shot(f"{name}_modern") + report(f"{name}_modern")
        lines += classic + ["wait 6"] + shot(f"{name}_arb2") + modern + ["wait 10"]
    return lines + ["g_stopTime 0", "wait 4", "quit"]


def log_failures(log: str) -> list[str]:
    # One line for each kind: the driver repeats a warning with other object names
    kinds: dict[str, list[str]] = {}
    for line in log.splitlines():
        if any(token in line for token in FAILURE_TOKENS):
            kinds.setdefault(re.sub(r"\d+", "", line), []).append(line.strip()[:300])
    return [f"{lines[0]} ({len(lines)} times)" for lines in kinds.values()]


def run_identity(args, map_key: str, shadow: str) -> dict[str, object]:
    map_name, views = VIEWS[map_key]
    views = [view for view in views if not args.view or view[0] in args.view]
    weapons = args.weapon or DEFAULT_WEAPONS[map_key]
    cvars = {**SHADOW_MODES[shadow], "r_customWidth": args.width, "r_customHeight": args.height,
             "r_windowWidth": args.width, "r_windowHeight": args.height, "bse_enabled": 0}
    cvars.update(dict(item.split("=", 1) for item in args.set))
    failures: list[str] = []
    shots: dict[str, list[Path]] = {}
    for role, binary in (("unmodified", args.baseline), ("tested", args.binary)):
        for index in range(args.runs):
            save = args.output / f"identity-{map_key}-{shadow}-{role}{index}"
            code, log = run_client(binary, save, args.basepath, map_name, cvars,
                                   identity_script(views, weapons, args.shapes), args.timeout)
            if code != 0:
                failures.append(f"{role} client run {index}: exit {code}")
            if role == "tested":
                failures += log_failures(log)
            shots.setdefault(role, []).append(save / "baseoq4" / "screenshots")
    identity, used = [], []
    for name in (f"{view}_{weapon}" for view, _ in views for weapon in weapons):
        for kind in ("off", "hidden"):
            files = {role: [folder / f"{name}_{kind}.tga" for folder in folders] for role, folders in shots.items()}
            if not all(path.is_file() for paths in files.values() for path in paths):
                failures.append(f"{name}_{kind}: a capture is missing")
                continue
            drawn = {role: sorted({digest(path) for path in paths}) for role, paths in files.items()}
            same = bool(set(drawn["unmodified"]) & set(drawn["tested"]))
            entry: dict[str, object] = {"name": f"{name}_{kind}", "same": same, "sha256": drawn}
            identity.append(entry)
            if same:
                continue
            unmodified = files["unmodified"]
            entry["closest"] = min((compare(a, b) for a in unmodified for b in files["tested"]),
                                   key=lambda difference: (difference["max"], difference["mean"]))
            noise = [compare(a, b) for a in unmodified for b in unmodified if a != b]
            entry["noise"] = {key: max(difference[key] for difference in noise) for key in ("mean", "max")} if noise else None
            if not noise or any(entry["closest"][key] > entry["noise"][key] for key in ("mean", "max")):
                failures.append(f"{name}_{kind}: differs from the unmodified client by {entry['closest']}, "
                                f"its own runs by {entry['noise']}")
        for before, after in (("before", "after"), ("hidden_before", "hidden_after")):
            changed = {}
            for role, folders in shots.items():
                pairs = [(folder / f"{name}_{before}.tga", folder / f"{name}_{after}.tga") for folder in folders]
                if not all(path.is_file() for pair in pairs for path in pair):
                    failures.append(f"{name}_{after}: a capture is missing")
                    continue
                changed[role] = sum(digest(first) != digest(second) for first, second in pairs)
            used.append({"name": f"{name}_{after}", "changed": changed})
            if changed.get("tested"):
                failures.append(f"{name}_{after}: the frame changed after the modern path was used")
    return {"case": f"identity-{map_key}-{shadow}", "exit": 0, "failures": failures, "identity": identity, "used": used}


def run_images(args, map_key: str, shadow: str) -> dict[str, object]:
    map_name, views = VIEWS[map_key]
    weapons = args.weapon or DEFAULT_WEAPONS[map_key]
    # view, how to get there, weapon, whether the picture shows it
    captures = [(view, place, weapon, "scope" not in weapon) for view, place in views for weapon in weapons]
    captures += [(view, place, "machinegun", False) for view, place in WEAPONLESS_VIEWS.get(map_key, ())]
    captures = [capture for capture in captures if not args.view or capture[0] in args.view]
    cvars = {**SHADOW_MODES[shadow], "r_customWidth": args.width, "r_customHeight": args.height,
             "r_windowWidth": args.width, "r_windowHeight": args.height,
             "r_glDebugContext": int(args.gl_debug), "r_glDebugOutput": 1, "r_glDebugSynchronous": int(args.gl_debug)}
    cvars.update(dict(item.split("=", 1) for item in args.set))
    save = args.output / f"{map_key}-{shadow}"
    code, log = run_client(args.binary, save, args.basepath, map_name, cvars,
                           capture_script(captures, args.shapes), args.timeout)
    failures = log_failures(log)
    if code != 0:
        failures.append(f"client exit {code}")
    shots = save / "baseoq4" / "screenshots"
    results = []
    for view, _, weapon, weapon_drawn in captures:
        name = f"{view}_{weapon}"
        files = {key: shots / f"{name}_{key}.tga" for key in
                 ("arb2", "arb2_again", "modern", "rollback", "after", "hidden", "hidden_modern")}
        missing = [key for key, path in files.items() if not path.is_file()]
        if missing:
            failures.append(f"{name}: no capture for {', '.join(missing)}")
            continue
        entry: dict[str, object] = {"name": name, "weapon": weapon_drawn,
                                    "noise": compare(files["arb2"], files["arb2_again"])}
        gun = shots / f"{name}_mask.png"
        entry["gunPixels"] = write_mask(files["arb2"], files["hidden"], gun)
        entry["shown"] = compare(files["arb2"], files["modern"])
        entry["gun"] = compare(files["arb2"], files["modern"], gun) if entry["gunPixels"] else None
        entry["hidden"] = compare(files["hidden"], files["hidden_modern"])
        entry["owner"] = ownership(section(log, f"{name}_modern"))
        entry["ownerRollback"] = ownership(section(log, f"{name}_rollback"))
        entry["ownerHidden"] = ownership(section(log, f"{name}_hidden_modern"))
        entry["rollbackIdentical"] = digest(files["rollback"]) == digest(files["arb2"])
        entry["afterIdentical"] = digest(files["after"]) == digest(files["arb2"])
        write_difference(files["arb2"], files["modern"], shots / f"{name}_difference.png")
        results.append(entry)
        owner, rolled, hidden = entry["owner"], entry["ownerRollback"], entry["ownerHidden"]
        if entry["noise"]["max"] != 0:
            failures.append(f"{name}: the frozen ARB2 frame is not still: {entry['noise']}")
        for index in range(len(STILL_FRAMES)):
            later = shots / f"{name}_modern_still{index}.tga"
            if not later.is_file():
                failures.append(f"{name}: no capture for modern_still{index}")
            elif digest(later) != digest(files["modern"]):
                failures.append(f"{name}: the frozen modern frame is not still: {compare(files['modern'], later)}")
        if view in dict(WEAPONLESS_VIEWS.get(map_key, ())) and shadow == "shadowmap" and not owner["residual"].get("policy"):
            failures.append(f"{name}: no light was over the shadow map budget, so nothing could take turns")
        if weapon_drawn and not entry["gunPixels"]:
            failures.append(f"{name}: hiding the weapon changed nothing")
        for label, state in (("shown", owner), ("hidden", hidden)):
            if state["executed"] != 1 or state["composed"] != 1:
                failures.append(f"{name}: {label} frame not owned: decline={state['decline']} "
                                f"refusal={state['refusal']} blocker={state['blocker']}")
            if entry[label]["mean"] > args.max_mean:
                failures.append(f"{name}: {label} mean difference {entry[label]['mean']}")
        if weapon_drawn and entry["gunPixels"]:
            if owner["executed"] == 1 and owner["viewmodel"] <= 0:
                failures.append(f"{name}: no view-model draw in the modern frame")
            if rolled["executed"] != 0 or not str(rolled["decline"]).startswith("rollback-depth-hack"):
                failures.append(f"{name}: cleared shape did not decline by name: {rolled['decline']}")
            if not entry["rollbackIdentical"]:
                failures.append(f"{name}: rolled-back frame differs from ARB2")
        if not entry["afterIdentical"]:
            failures.append(f"{name}: ARB2 frame changed after the modern path was turned off")
    return {"case": f"{map_key}-{shadow}", "exit": code, "failures": failures, "views": results}


def run_lifetimes(args, map_key: str, shadow: str) -> dict[str, object]:
    map_name, views = VIEWS[map_key]
    view, place = next(entry for entry in views if not args.view or entry[0] in args.view)
    weapon = (args.weapon or ("machinegun",))[0]
    cvars = {**SHADOW_MODES[shadow], "r_customWidth": args.width, "r_customHeight": args.height,
             "r_windowWidth": args.width, "r_windowHeight": args.height,
             "r_glDebugContext": int(args.gl_debug), "r_glDebugOutput": 1, "r_glDebugSynchronous": int(args.gl_debug)}
    cvars.update(dict(item.split("=", 1) for item in args.set))
    save = args.output / f"lifetimes-{map_key}-{shadow}"
    events = lifetime_events(map_name, args.width, args.height)
    code, log = run_client(args.binary, save, args.basepath, map_name, cvars,
                           lifetime_script(events, place, weapon, args.shapes), args.timeout)
    failures = log_failures(log)
    if code != 0:
        failures.append(f"client exit {code}")
    shots = save / "baseoq4" / "screenshots"
    results = []
    for name, _, _ in events:
        files = [shots / f"{name}_{path}.tga" for path in ("arb2", "modern")]
        if not all(path.is_file() for path in files):
            failures.append(f"{name}: a capture is missing")
            continue
        state = ownership(section(log, f"{name}_modern"))
        entry = {"name": name, "shown": compare(*files), "owner": state}
        results.append(entry)
        if state["executed"] != 1 or state["composed"] != 1:
            failures.append(f"{name}: frame not owned: decline={state['decline']} refusal={state['refusal']} "
                            f"blocker={state['blocker']}")
        if entry["shown"]["mean"] > args.max_mean:
            failures.append(f"{name}: mean difference {entry['shown']['mean']}")
    return {"case": f"lifetimes-{map_key}-{shadow}-{view}", "exit": code, "failures": failures, "events": results}


def parse_variant(text: str) -> tuple[str, dict[str, str]]:
    name, _, settings = text.partition(":")
    values = dict(item.split("=", 1) for item in settings.split(",") if item)
    if not re.fullmatch(r"[a-z][a-z0-9]*", name) or name in ("arb2", "modern") or not values:
        raise argparse.ArgumentTypeError("a variant is NAME:CVAR=VALUE[,CVAR=VALUE...]")
    return name, values


# Where a frame's CPU time goes on either path, in the renderer's timing trace. The
# front end builds the frame; the back end is the other columns and what is left.
TRACE_FRONT, TRACE_BACK = "frameBuildUs", "frameSubmitUs"
TRACE_PARTS = ("modernPipelineUs", "draw3dUs", "draw2dUs", "composeUs", "presentUs")


def read_trace(path: Path) -> dict[str, float]:
    """Median of each part over the frames of one trace."""
    with path.open(newline="", encoding="utf-8") as trace:
        frames = list(csv.DictReader(trace))
    if not frames:
        return {}
    # A client from before the back end's parts were counted has only the two halves.
    parts = [name for name in TRACE_PARTS if name in frames[0]]
    values = {name: [int(frame[name]) for frame in frames] for name in (TRACE_FRONT, TRACE_BACK, *parts)}
    values["otherUs"] = [back - sum(values[name][index] for name in parts) for index, back in enumerate(values[TRACE_BACK])]
    return {name: statistics.median(samples) for name, samples in values.items()}


def timing_script(views, weapon: str, rounds: int, frames: int, variants, shapes: int, guns) -> list[str]:
    # A variant's CVars go back to the values the modern run has.
    defaults = {name: None for _, values in variants for name in values}
    lines = ["wait 120", "god", "notarget", "noclip", "give all", "wait 10"]
    for view, place in views:
        for gun in guns:
            lines += ["g_stopTime 0", "r_rendererMetrics 0"]
            if place:
                lines.append(place)
            lines += [f"ui_showGun {gun}", f"testWeaponScope {WEAPONS[weapon][0]}", "waitMsec 2500", "g_stopTime 1", "wait 20"]
            for index in range(rounds):
                # Every other round runs backwards, so a load that grows or fades hits all paths alike.
                for path, values in (("arb2", {}), ("modern", {}), *variants)[:: -1 if index % 2 else 1]:
                    label = f"{view}_gun{gun}_{path}_{index}"
                    # gfxInfo also clears the pass totals the wait accumulated
                    lines += [f"reset {name}" for name in defaults] + path_commands(path != "arb2", shapes)
                    lines += [f"{name} {value}" for name, value in values.items()]
                    lines += ["wait 60", "r_rendererMetrics 1", "wait 8", "gfxInfo", f"wait {frames}",
                              f"echo LITFRAME {label} BEGIN", f"rendererBenchmarkCapture {label}.csv",
                              "gfxInfo", f"echo LITFRAME {label} END", "r_rendererMetrics 0", "wait 5"]
    return lines + path_commands(False, shapes) + ["g_stopTime 0", "wait 4", "quit"]


def run_timings(args, map_key: str, shadow: str) -> dict[str, object]:
    map_name, views = VIEWS[map_key]
    views = [view for view in views if not args.view or view[0] in args.view]
    weapon = (args.weapon or ("machinegun",))[0]
    guns = (1,) if args.weapon_shown_only else (1, 0)
    cvars = {**SHADOW_MODES[shadow], "r_customWidth": args.width, "r_customHeight": args.height,
             "r_windowWidth": args.width, "r_windowHeight": args.height, "com_fixedTic": 0, "com_maxfps": 0,
             "com_hiddenWindowCap": 0, "developer": 0}
    cvars.update(dict(item.split("=", 1) for item in args.set))
    save = args.output / f"timing-{map_key}-{shadow}-{args.height}"
    code, log = run_client(args.binary, save, args.basepath, map_name, cvars,
                           timing_script(views, weapon, args.rounds, args.frames, args.variant, args.shapes, guns), args.timeout)
    failures = log_failures(log)
    if code != 0:
        failures.append(f"client exit {code}")
    rows = []
    for view, _ in views:
        for gun in guns:
            row: dict[str, object] = {"view": view, "gun": gun}
            for path in ("arb2", "modern", *(name for name, _ in args.variant)):
                cpu, gpu, owned = [], [], []
                parts: dict[str, list[int]] = {}
                passes: dict[str, list[int]] = {}
                spent: dict[str, list[float]] = {}
                for index in range(args.rounds):
                    text = section(log, f"{view}_gun{gun}_{path}_{index}")
                    marker = re.search(r"OPENQ4_FRAME_TIMING_V1 ([^\n]*)", text)
                    if not marker:
                        failures.append(f"{view} gun={gun} {path} round {index}: no timing marker")
                        continue
                    values = dict(re.findall(r"(\w+)=(\S+)", marker[1]))
                    cpu.append(int(values["cpuP50Us"]))
                    gpu.append(int(values["gpuP50Us"]))
                    for name, value in read_trace(save / "baseoq4" / f"{view}_gun{gun}_{path}_{index}.csv").items():
                        spent.setdefault(name, []).append(value)
                    state = ownership(text)
                    owned.append(state["executed"] == 1 and state["composed"] == 1)
                    for name, value in re.findall(r"(\w+)=(\d+)", str(state["gpuPasses"])):
                        passes.setdefault(name, []).append(int(value))
                    if path != "arb2":
                        for name, value in re.findall(r"(\w+)=(\d+)", str(state["timing"])):
                            parts.setdefault(name, []).append(int(value))
                if cpu:
                    row[path] = {"cpuP50Us": round(statistics.median(cpu)), "gpuP50Us": round(statistics.median(gpu)),
                                 "cpuRounds": cpu, "gpuRounds": gpu, "owned": any(owned) if path == "arb2" else all(owned),
                                 "decline": state["decline"], "residual": state["residual"], "lights": state["lights"], "singlePass": state["singlePass"],
                                 "cpuSpent": {name: round(statistics.median(values)) for name, values in spent.items()},
                                 "gpuPasses": {name: round(statistics.median(values)) for name, values in passes.items()},
                                 "cpuParts": {name: round(statistics.median(values)) for name, values in parts.items()}}
            for path, sample in row.items():
                if not isinstance(sample, dict) or path == "arb2" or not isinstance(row.get("arb2"), dict):
                    continue
                for unit in ("cpu", "gpu"):
                    differences = [value - base for value, base in zip(sample[unit + "Rounds"], row["arb2"][unit + "Rounds"])]
                    sample[unit + "Difference"] = {"median": round(statistics.median(differences)), "rounds": differences}
            if isinstance(row.get("modern"), dict) and not row["modern"]["owned"]:
                failures.append(f"{view} gun={gun}: the modern samples were not owned: {row['modern']['decline']}")
            rows.append(row)
    return {"case": f"timing-{map_key}-{shadow}-{args.width}x{args.height}", "exit": code, "failures": failures, "rows": rows}


def print_case(result: dict[str, object]) -> None:
    print(f"== {result['case']}: exit {result['exit']}, {len(result['failures'])} failure(s)")
    for entry in result.get("views", ()):
        gun = entry["gun"] or {"mean": 0.0, "max": 0}
        print(f"  {entry['name']:28s} shown {entry['shown']['mean']:.4f} max {entry['shown']['max']:3d} "
              f">2 {entry['shown']['over2']:.3f}% | gun {gun['mean']:.4f} max {gun['max']:3d} ({entry['gunPixels']} px) | "
              f"hidden {entry['hidden']['mean']:.4f} max {entry['hidden']['max']:3d} | "
              f"viewmodel={entry['owner']['viewmodel']} lights={entry['owner']['lights']} "
              # the bit it clears declines view weapons, so without one there is no rollback to judge
              f"rollback={'same' if entry['rollbackIdentical'] else 'DIFFERS' if entry['weapon'] else 'no weapon'} "
              f"after={'same' if entry['afterIdentical'] else 'DIFFERS'}")
    for entry in result.get("events", ()):
        print(f"  {entry['name']:10s} {entry['shown']['pixels']:8d} px  mean {entry['shown']['mean']:.4f} "
              f"max {entry['shown']['max']:3d}  owned={entry['owner']['executed']} viewmodel={entry['owner']['viewmodel']}")
    if "identity" in result:
        entries = result["identity"]
        single = sum(len(entry["sha256"]["unmodified"]) == 1 for entry in entries)
        print(f"  {sum(entry['same'] for entry in entries)} of {len(entries)} captures are byte-identical to the unmodified "
              f"client's; {single} came out the same in every unmodified run")
        for entry in entries:
            if not entry["same"]:
                print(f"    {entry['name']}: closest {entry['closest']}, unmodified runs differ by up to {entry['noise']}")
        for role in ("unmodified", "tested"):
            changed = [entry["name"] for entry in result["used"] if entry["changed"].get(role)]
            print(f"  after the modern path was used, {len(changed)} of {len(result['used'])} frames of the {role} "
                  f"client had changed{': ' + ', '.join(changed) if changed else ''}")
    for row in result.get("rows", ()):
        print(f"  {row['view']} gun={row['gun']}")
        for path, sample in row.items():
            if isinstance(sample, dict):
                print(f"    {path:10s} CPU {sample['cpuP50Us']:6d} us {sample['cpuRounds']}  GPU {sample['gpuP50Us']:6d} us "
                      f"{sample['gpuRounds']}  owned={sample['owned']} {sample['decline']}"
                      + (f" lights={sample['lights']} singlePass={sample['singlePass']} residual={sample['residual']}" if path != "arb2" else ""))
                if path != "arb2":
                    print("      against ARB2 in the same round: " + "  ".join(
                        f"{unit.upper()} {sample[unit + 'Difference']['median']:+d} us {sample[unit + 'Difference']['rounds']}" for unit in ("cpu", "gpu")))
                for label in ("cpuSpent", "cpuParts", "gpuPasses"):
                    spent = " ".join(f"{name}={value}" for name, value in sample[label].items() if value)
                    if spent:
                        print(f"      {label}: {spent}")
    for failure in result["failures"]:
        print(f"  FAIL {failure}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, required=True, help="staged client to test")
    parser.add_argument("--baseline", type=Path, help="unmodified client; compares frames without the modern path byte for byte")
    parser.add_argument("--basepath", type=Path, default=Path("E:/SteamLibrary/steamapps/common/Quake 4"))
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp" / "modern-lit-frame")
    parser.add_argument("--map", action="append", choices=sorted(VIEWS), help="default: all of them")
    parser.add_argument("--shadows", action="append", choices=sorted(SHADOW_MODES), help="default: unshadowed and shadowmap")
    parser.add_argument("--view", action="append")
    parser.add_argument("--weapon", action="append", choices=sorted(WEAPONS))
    parser.add_argument("--shapes", type=int, default=SHAPES_ALL, help="r_rendererModernClassicShapes for the modern captures")
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=720)
    parser.add_argument("--max-mean", type=float, default=0.6, help="largest accepted mean channel difference, 0-255")
    parser.add_argument("--gl-debug", action="store_true")
    parser.add_argument("--lifetimes", action="store_true")
    parser.add_argument("--timings", action="store_true")
    parser.add_argument("--weapon-shown-only", action="store_true", help="with --timings, leave out the views without the weapon")
    parser.add_argument("--variant", action="append", default=[], type=parse_variant, metavar="NAME:CVAR=VALUE[,...]")
    parser.add_argument("--runs", type=int, default=3, help="runs of each client for --baseline")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--frames", type=int, default=240)
    parser.add_argument("--timeout", type=int, default=900)
    args = parser.parse_args()
    args.binary = args.binary.resolve()
    args.baseline = args.baseline.resolve() if args.baseline else None
    args.output = args.output.resolve()
    images = not (args.timings or args.lifetimes or args.baseline)
    for map_key in args.map or list(VIEWS):
        views = dict(VIEWS[map_key][1]) | (dict(WEAPONLESS_VIEWS.get(map_key, ())) if images else {})
        if args.view and not views.keys() & set(args.view):
            parser.error(f"{map_key} has no such view here; it has {', '.join(views)}")
    args.output.mkdir(parents=True, exist_ok=True)
    results = []
    for map_key in args.map or list(VIEWS):
        for shadow in args.shadows or ("unshadowed", "shadowmap"):
            run = (run_timings if args.timings else run_lifetimes if args.lifetimes
                   else run_identity if args.baseline else run_images)
            results.append(run(args, map_key, shadow))
            print_case(results[-1])
            sys.stdout.flush()
    (args.output / "results.json").write_text(json.dumps(results, indent=1), encoding="utf-8")
    failed = sum(len(result["failures"]) for result in results)
    print(f"{len(results)} case(s), {failed} failure(s); {args.output / 'results.json'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
