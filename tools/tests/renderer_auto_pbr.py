#!/usr/bin/env python3
"""REN-28 validation: automatic PBR materials and sidecar maps on OpenGL and Vulkan.

Starts a staged client hidden, with an isolated fs_savepath under .tmp/, and
checks what the player and a map author would see:

  off        both switches at their default draw stock maps byte for byte like
             an unmodified build (--baseline-binary), and switching the feature
             on and off again in one session returns to the same bytes
  scenes     stock scenes with classification on: the two backends agree, no
             surface goes black, nothing blows out, and gui, custom-program,
             additive and vertex-coloured materials stay classic
  modern     the modern OpenGL path draws stock views, leaves them to ARB2 by
             name once they hold an automatic material, so that the switch is
             seen there too, and draws them again as before when it goes off
  sidecars   a generated room: _orm, _rmao and _ao maps beside a diffuse map
             give the same picture on both backends, _rmao equals the same data
             packed as _orm, authored PBR and excluded materials ignore them
  reload     a map added, changed or removed while the game runs is picked up
             by pbrAuto reload, reloadImages, reloadDecls and a map change; a
             material first used during play is not taken for a reload; a
             resize, a renderer restart and each r_vkRenderThread value draw
             the same; maps whose names are too long for one image are refused,
             and a damaged map ends the level with an error that names it
  rules      pbrAuto set, reset, list, show and reload, and a rules file that
             extends, replaces or is refused, live and at the start
  views      in a mirror, on a remote camera's screen and in each eye of
             r_stereo3D the automatic materials look as in the main view, and
             with the switches off all of them are the unmodified build's bytes
  live       with the game clock running and characters in view, what the
             feature kept up to date is what it builds from nothing, by itself
             and beside r_smokeLighting, shadow maps and r_surfaceBuffer
  pure       a client on a pure server never reads a loose map, a map from a
             pack the server does not have, or a loose rules file
  host       the player who hosts loads the level before the server settles its
             pack list; afterwards nothing that is not on that list is in use
  timing     frame times with classification off and on, in turn in one session;
             only on request, and only as good as the machine is quiet

Everything it writes stays below --output. Retail PK4s supply the stock maps.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import struct
import subprocess
import sys
import threading
import time
import zipfile

try:
    import numpy as np
    from PIL import Image
except ImportError:
    np = None
    Image = None

MULTIPLE = "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances"

ROOT = Path(__file__).resolve().parents[2]
CASES = ("off", "scenes", "modern", "sidecars", "reload", "rules", "views", "live", "pure", "host")
ON_REQUEST = ("timing",)
CLASSIFY = "r_pbrInferFromLegacyMaterials"
SIDECARS = "r_pbrSidecarMaps"
RULES_FILE = "materials/autopbr.rules"

# map, then named fixed cameras: x y z pitch yaw roll
SCENES = {
    "game/hub2": {"processing": "3568 -5780 -296 0 0 0", "gallery": "4880 -8240 -240 0 90 0"},
    "game/hangar1": {"deck": "-712 592 -5880 0 225 0", "door": "96 448 -5180 0 90 0"},
    # a baked light grid, with walls that reach across portals
    "game/waste": {"tunnel": "6920 -968 -50 0 90 0"},
    "game/airdefense2": {"entrance": "-1000 1568 80 0 270 0"},
}

# Views the modern OpenGL path owns, and the settings its own live test uses.
MODERN_SCENES = {
    "game/hub2": {"processing": "3568 -5780 -296 0 0 0"},
    "game/airdefense1": {"arena": "9400 -6700 72 0 90 0"},
}
MODERN_PATH = ("r_rendererModernExecutor", "r_rendererModernSubmit", "r_rendererModernOpaque",
               "r_rendererModernDeferred", "r_rendererForwardPlus", "r_rendererModernVisible")
MODERN_PROFILE = {
    "r_rendererModernQuality": 1, "r_rendererFroxelVolumetrics": 0, "r_hdrToneMap": 0, "r_hdrAutoExposure": 0,
    "r_bloom": 0, "r_ssao": 0, "r_postAA": 0, "r_motionBlur": 0,
    # it reports undefined results that glGetError does not
    "r_glDebug": 1,
}

# It draws a light that casts shadows by another route for each of these.
MODERN_SHADOWS = {
    "mapped": {"r_shadows": 1, "r_useShadowMap": 1, "r_shadowMapPointLights": 1, "r_shadowMapCSM": 1},
    "stencil": {"r_shadows": 1, "r_useShadowMap": 0},
}

FAILURE_TOKENS = (
    "VUID-", "Validation Error", "GL_INVALID_", "FATAL", "ERROR:", "shader compile", "program link",
    "Unknown command", "TakeScreenshot:", "screenshot: bad dimensions",
    "screenshot: the window changed", "frame geometry ring overflow", "couldn't exec",
    "invalid tracked texture unit",
)

STATUS = re.compile(r"Automatic PBR: classify=(\d) sidecars=(\d) effective=(\d) materials=(\d+) classified=(\d+) "
                    r"packedMaps=(\d+) aoMaps=(\d+) rules=(\d+)/(\d+)/(\d+) locked=(\d)")
STATUS_FIELDS = ("classify", "sidecars", "effective", "materials", "classified", "packedMaps", "aoMaps",
                 "liveRules", "fileRules", "builtinRules", "locked")


class Failures(list):
    def check(self, passed: bool, name: str, detail: object = "") -> bool:
        text = f"{'ok  ' if passed else 'FAIL'} {name}" + (f": {detail}" if detail != "" else "")
        print(text[:600], flush=True)
        if not passed:
            self.append(text[5:600])
        return bool(passed)


def digest(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else "missing"


def rgb(path: Path):
    return np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)


def difference(a: Path, b: Path) -> dict:
    if not (a.is_file() and b.is_file()):  # a run that did not finish; its exit code is reported by itself
        return {"changed": 1.0, "mean": 255.0, "max": 255, "p99": 255.0, "missing": True}
    left, right = rgb(a), rgb(b)
    if left.shape != right.shape:
        return {"changed": 1.0, "mean": 255.0, "max": 255, "p99": 255.0}
    delta = np.abs(left - right).max(axis=2)
    return {"changed": round(float((delta > 0).mean()), 5), "mean": round(float(delta.mean()), 4),
            "max": int(delta.max()), "p99": round(float(np.percentile(delta, 99)), 2)}


def write(path: Path, data: bytes | str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(data, str):
        data = data.encode("utf-8")
    path.write_bytes(data)


# ---------------------------------------------------------------------------
# Running the client


def client_cvars(save: Path, api: str, args: argparse.Namespace) -> dict[str, object]:
    cvars: dict[str, object] = {
        "fs_savepath": save, "fs_devpath": save, MULTIPLE: 1, "r_renderApi": api,
        "r_hiddenWindow": 1, "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0,
        "r_mode": -1, "r_customWidth": args.width, "r_customHeight": args.height,
        "r_windowWidth": args.width, "r_windowHeight": args.height,
        "r_multiSamples": 0, "r_temporalAA": 0, "r_screenshotFormat": 1, "r_swapInterval": 0,
        "r_vkValidation": int(api == "vk"), "r_ignoreGLErrors": 0,
        "in_mouse": 0, "in_joystick": 0, "s_noSound": 1, "s_constantAmplitude": 1,
        # Every frame is one tic, and each script freezes the game itself, so two runs draw the same frame.
        "com_fixedTic": 1, "g_stopTime": 0, "com_skipLoadingContinue": 1, "g_autoSkipCinematics": 1,
        "com_allowConsole": 1, "sv_cheats": 1, "g_showHud": 0, "ui_showGun": 0, "ui_retained": 1, "ui_autoJoin": 0,
        "logFile": 2, "logFileName": "logs/openq4.log",
        "g_autoExecAfterMapLoadDelayMs": 0, "g_autoExecAfterMapLoad": "autopbr.cfg",
        # archived: a folder used before would start with what its last run left on
        CLASSIFY: 0, SIDECARS: 0,
    }
    if args.basepath:
        cvars["fs_basepath"] = args.basepath
    return cvars


def run_client(args: argparse.Namespace, save: Path, api: str, map_name: str, lines: list[str], *,
               binary: Path | None = None, cvars: dict[str, object] | None = None,
               helper=None, tail: list[str] | None = None) -> tuple[object, str]:
    """Run one client over `lines` and return (exit code, log). `helper(log_path, stop)` runs beside it."""
    game = save / "baseoq4"
    for folder in ("logs", "screenshots"):
        (game / folder).mkdir(parents=True, exist_ok=True)
    log = game / "logs/openq4.log"
    log.unlink(missing_ok=True)
    # a capture that fails leaves no file, so a picture of an earlier run must not stand in for it
    for stale in (game / "screenshots").iterdir():
        if stale.suffix in (".png", ".tga"):
            stale.unlink()
    write(game / "autopbr.cfg", "\n".join(lines) + "\n")
    values = client_cvars(save, api, args)
    values.update(cvars or {})
    executable = (binary or args.binary).resolve()
    command = [str(executable)]
    for key, value in values.items():
        command += ["+set", key, str(value)]
    command += tail if tail is not None else ["+map", map_name]
    write(save / "command.json", json.dumps(command, indent=1))
    stop = threading.Event()
    thread = None
    with (save / "stdout.txt").open("wb") as out:
        process = subprocess.Popen(command, cwd=executable.parent, stdout=out, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        if helper is not None:
            thread = threading.Thread(target=helper, args=(log, stop), daemon=True)
            thread.start()
        try:
            code: object = process.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            process.kill()  # only the process started above
            process.wait()
            code = "timeout"
    stop.set()
    if thread is not None:
        thread.join(timeout=5)
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    return code, re.sub(r"\^\d", "", text)


def bad_lines(text: str) -> list[str]:
    return [line.strip()[:240] for line in text.splitlines() if any(token in line for token in FAILURE_TOKENS)]


def clean(failures: Failures, label: str, code: object, text: str) -> bool:
    lines = bad_lines(text)
    return failures.check(code == 0 and not lines, f"{label}: clean exit, no renderer or validation error",
                          lines[:4] if lines else "" if code == 0 else f"exit {code}")


def statuses(text: str) -> list[dict[str, int]]:
    return [dict(zip(STATUS_FIELDS, map(int, match.groups()))) for match in STATUS.finditer(text)]


def stays_classic(text: str, material: str) -> str | None:
    """The reason `pbrAuto show` gave for leaving a material alone."""
    match = re.search(re.escape(material) + r"\r?\n(?:  .*\r?\n)*?  stays classic: (\S+)", text, re.IGNORECASE)
    return match[1] if match else None


def shot(name: str) -> list[str]:
    # the console would split an unquoted name at a dash
    return [f'screenshot "screenshots/{name}.png"', "wait 3"]


def picture(save: Path, name: str) -> Path:
    return save / "baseoq4/screenshots" / f"{name}.png"


# ---------------------------------------------------------------------------
# off and scenes


# Lights come on in the first moments of a map, so a room frozen on its first tic is dark.
ROOM_START = ["god", "noclip", "wait 60", "g_stopTime 1", "wait 5"]


def scene_lines(cameras: dict[str, str], toggle: bool) -> list[str]:
    # Let the map's opening scripts switch its lights on, then hold that moment: every frame is one tic.
    lines = ["god", "notarget", "noclip", "wait 240", "g_stopTime 1", "wait 20"]
    for name, position in cameras.items():
        lines += [f"setviewpos {position}", "wait 20", *shot(f"{name}-off")]
    if toggle:
        lines += [f"set {CLASSIFY} 1", f"set {SIDECARS} 1", "wait 10", "pbrAuto status"]
        for name, position in cameras.items():
            lines += [f"setviewpos {position}", "wait 20", *shot(f"{name}-on")]
        lines += ["gfxInfo", f"set {CLASSIFY} 0", f"set {SIDECARS} 0", "wait 10", "pbrAuto status"]
        for name, position in cameras.items():
            lines += [f"setviewpos {position}", "wait 20", *shot(f"{name}-back")]
    return lines + ["wait 3", "quit"]


# Effects are rate-limited by the wall clock (BSE_Manager.cpp), so even one build does not draw them alike twice.
STILL = {"bse_enabled": 0}
REPEATS = 4


def case_off(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    if args.baseline_binary is None:
        failures.check(False, "off: needs --baseline-binary")
        return
    for api in args.apis:
        for map_name, cameras in SCENES.items():
            label = f"off/{api}/{map_name.split('/')[-1]}"
            base, mine = out / label / "baseline", out / label / "candidate"
            code, text = run_client(args, base, api, map_name, scene_lines(cameras, False), binary=args.baseline_binary, cvars=STILL)
            clean(failures, f"{label} baseline", code, text)
            code, text = run_client(args, mine, api, map_name, scene_lines(cameras, True), cvars=STILL)
            clean(failures, f"{label} candidate", code, text)
            counts = statuses(text)
            failures.check(len(counts) >= 2 and counts[0]["effective"] == 1 and counts[0]["classified"] > 0
                           and counts[-1]["effective"] == 0, f"{label}: the switch took effect and was undone",
                           counts[:1] + counts[-1:])
            for name in cameras:
                baseline = digest(picture(base, f"{name}-off"))
                shots = {kind: digest(picture(mine, f"{name}-{kind}")) for kind in ("off", "on", "back")}
                report[f"{label}/{name}"] = {"baseline": baseline, **shots}
                seen = {"baseline": [baseline], "candidate": [shots["off"]]}
                if baseline != shots["off"]:
                    # A thin edge can fall either way from run to run in one and the same build. Repeat both: a build
                    # that shades differently never draws a picture of the other, however often it is asked.
                    report[f"{label}/{name}"]["first"] = difference(picture(base, f"{name}-off"), picture(mine, f"{name}-off"))
                    for attempt in range(REPEATS):
                        for kind, binary in (("baseline", args.baseline_binary), ("candidate", args.binary)):
                            save = out / label / f"{kind}-{name}-{attempt}"
                            run_client(args, save, api, map_name, scene_lines(cameras, False), binary=binary, cvars=STILL)
                            seen[kind].append(digest(picture(save, f"{name}-off")))
                        if set(seen["baseline"]) & set(seen["candidate"]) - {"missing"}:
                            break
                    report[f"{label}/{name}"]["repeats"] = seen
                failures.check(bool(set(seen["baseline"]) & set(seen["candidate"]) - {"missing"}),
                               f"{label}/{name}: off is byte-identical to the baseline",
                               shots["off"][:16] if len(seen["baseline"]) == 1 else
                               {kind: [value[:8] for value in values] for kind, values in seen.items()})
                returned = [(shots["off"], shots["back"])]
                while returned[-1][0] != returned[-1][1] and len(returned) <= REPEATS:
                    # The same flip can fall between the two pictures. State left behind would show every time.
                    save = out / label / f"toggle-{name}-{len(returned)}"
                    run_client(args, save, api, map_name, scene_lines(cameras, True), cvars=STILL)
                    returned.append(tuple(digest(picture(save, f"{name}-{kind}")) for kind in ("off", "back")))
                    report[f"{label}/{name}"]["returned"] = returned
                failures.check(returned[-1][0] == returned[-1][1] != "missing",
                               f"{label}/{name}: on and off again returns to the same bytes",
                               "" if len(returned) == 1 else f"in run {len(returned)}")
                failures.check(shots["on"] not in ("missing", shots["off"]), f"{label}/{name}: on draws something else")


def tone(path: Path) -> dict:
    image = rgb(path)
    luma = image @ np.array([0.2126, 0.7152, 0.0722])
    return {"mean": round(float(luma.mean()), 2), "clipped": round(float((image.max(axis=2) >= 254).mean()), 5),
            "dark": round(float((luma < 3).mean()), 5)}


def blackened(off: Path, on: Path) -> dict:
    """Shares of the picture that were lit (luma 16 or more) and now show black, or lost most of their light."""
    before, after = (rgb(path) @ np.array([0.2126, 0.7152, 0.0722]) for path in (off, on))
    lit = before >= 16
    return {"black": round(float((lit & (after < 3)).mean()), 5), "dimmed": round(float((lit & (after < 0.4 * before)).mean()), 5)}


# stock materials whose own shading must survive, and the reason each is left alone
EXCLUDED = {
    "textures/medlabs/fluid_orange_bubble": "custom-program",
    "textures/rock/sand01_to_strata01": "stage-layout",
    "textures/canyon/can_antennalight_01": "unlit",
    "gfx/guis/loadscreens/generic": "unlit",
    "models/characters/marine/helmet": "fullbright",  # an opaque stage that writes the reflection mask
}


def case_scenes(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    for map_name, cameras in SCENES.items():
        short = map_name.split("/")[-1]
        for api in args.apis:
            save, label = out / f"scenes/{api}/{short}", f"scenes/{api}/{short}"
            lines = scene_lines(cameras, True)[:-2]
            lines += [f"set {CLASSIFY} 1", "wait 10", *[f'pbrAuto show "{name}"' for name in EXCLUDED], "wait 3", "quit"]
            code, text = run_client(args, save, api, map_name, lines)
            clean(failures, label, code, text)
            counts = statuses(text)
            report[label] = {"status": counts, "lookup": re.findall(r"sidecar files: .*", text)}
            failures.check(bool(counts) and counts[0]["classified"] > 20, f"{label}: stock materials classified", counts[:1])
            for name, reason in EXCLUDED.items():
                given = stays_classic(text, name)
                failures.check(given == reason, f"{label}: {name} stays classic", given)
            for name in cameras:
                off, on = (tone(picture(save, f"{name}-{kind}")) for kind in ("off", "on"))
                moved = difference(picture(save, f"{name}-off"), picture(save, f"{name}-on"))
                lost = blackened(picture(save, f"{name}-off"), picture(save, f"{name}-on"))
                report[f"{label}/{name}"] = {"off": off, "on": on, "moved": moved, "lost": lost}
                failures.check(moved["changed"] > 0.05, f"{label}/{name}: classification shows", moved)
                failures.check(0.6 <= on["mean"] / max(off["mean"], 0.5) <= 1.6
                               and lost["black"] <= 0.001 and lost["dimmed"] <= 0.02 and on["clipped"] <= off["clipped"] + 0.01,
                               f"{label}/{name}: no black metal and no blown highlight", {"off": off, "on": on, **lost})
        if len(args.apis) == 2:
            for name in cameras:
                pair = {kind: difference(*(picture(out / f"scenes/{api}/{short}", f"{name}-{kind}") for api in args.apis))
                        for kind in ("off", "on")}
                report[f"scenes/parity/{short}/{name}"] = pair
                # The classic picture already differs a little between the backends; PBR may not add much to it.
                failures.check(pair["on"]["mean"] <= pair["off"]["mean"] + 0.75 and pair["on"]["p99"] <= pair["off"]["p99"] + 6,
                               f"scenes/{short}/{name}: OpenGL and Vulkan agree", pair)


# ---------------------------------------------------------------------------
# The generated room

FIXTURE_MAP = "maps/tools/openq4_autopbr"
PREFIX = "textures/openq4/autopbr"
# the panels, left to right
PANELS = ("plain", "packed", "occluded", "both", "authored", "vertex", "bright", "scrolling")
CLASSIC_PANELS = {"vertex": "vertex-color", "bright": "fullbright", "scrolling": "texture-matrix"}
SIZE = 128
PITCH = 152			# between panel centres
CAMERA_Y = -440
HALF_WIDTH = 4 / 3		# tangent of half the 16:9 view, which widens a 90-degree 4:3 one
CAMERAS = {"front": f"0 {CAMERA_Y} 130 0 90 0", "grazing": "-560 -120 150 5 35 0", "close": "-300 -110 130 0 90 0"}

# The same room with a mirror that faces the panels and a screen that shows a camera's picture. Each camera below
# sees, through one of them, what the front camera sees directly; that one looks through the mirror from behind.
VIEWS_MAP = f"{FIXTURE_MAP}_views"
# While the clock stands still the player's body stays at the first of them, where no camera sees it.
VIEWS = {"remote": "550 -172 130 0 0 0", "front": CAMERAS["front"], "mirror": "0 -60 130 0 270 0"}
VIEW_MATERIALS = (f"{PREFIX}/mirror\n{{\n\tnoshadows\n\tmirror\n\t{{\n\t\tmap _black\n\t\tblend add\n\t}}\n}}\n"
                  f"{PREFIX}/remote\n{{\n\tnoshadows\n\tdiscrete\n\t{{\n\t\tremoteRenderMap 1280 720\n\t}}\n}}\n")


def case_modern(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    if "gl" not in args.apis:
        return
    path = {on: [f"set {name} {on}" for name in MODERN_PATH] + ["wait 12"] for on in (0, 1)}
    for shadows, (map_name, cameras) in ((mode, scene) for mode in MODERN_SHADOWS for scene in MODERN_SCENES.items()):
        label = f"modern/{shadows}/{map_name.split('/')[-1]}"
        save = out / label
        lines = ["god", "notarget", "noclip", "wait 240", "g_stopTime 1", "wait 20"]
        for name, position in cameras.items():
            def look(kind: str) -> list[str]:
                return [*shot(f"{name}-{kind}"), f"echo AUTOPBR_{kind}", "gfxInfo", "wait 2"]
            lines += [f"setviewpos {position}", "wait 20", *look("classic"), *path[1], *look("modern"),
                      f"set {CLASSIFY} 1", "wait 20", *look("automatic"), *path[0], *look("arb2"),
                      *path[1], f"set {CLASSIFY} 0", "wait 20", *look("again"), *path[0]]
        code, text = run_client(args, save, "gl", map_name, lines + ["quit"],
                                cvars={**STILL, **MODERN_PROFILE, **MODERN_SHADOWS[shadows]})
        clean(failures, label, code, text)
        for name in cameras:
            shots = {kind: digest(picture(save, f"{name}-{kind}")) for kind in ("classic", "modern", "automatic", "arb2", "again")}
            says = {}
            for kind in ("modern", "automatic", "again"):
                found = re.search(rf"AUTOPBR_{kind}\b.*?Modern classic lighting:[^\n]* executed=(\d)[^\n]*? decline=(.*?) singlePass=",
                                  text, re.S)
                says[kind] = found.groups() if found else None
            report[f"{label}/{name}"] = {**shots, "gfxInfo": says}
            if "missing" in shots.values():
                failures.check(False, f"{label}/{name}: every picture was taken", shots)
                continue
            # The two paths round differently, so a picture equal to ARB2's was drawn by ARB2, whatever gfxInfo says.
            apart = difference(picture(save, f"{name}-classic"), picture(save, f"{name}-modern"))
            report[f"{label}/{name}"]["modern against ARB2"] = apart
            failures.check(says["modern"] == says["again"] == ("1", "none") and shots["modern"] == shots["again"] != shots["classic"],
                           f"{label}/{name}: the modern path draws the view, before the switch and after it", {**says, **apart})
            failures.check(says["automatic"] is not None and says["automatic"][0] == "0"
                           and says["automatic"][1].startswith("automatic-pbr:"),
                           f"{label}/{name}: it leaves automatic materials to ARB2 by name", says["automatic"])
            failures.check(shots["automatic"] == shots["arb2"] not in (shots["modern"], shots["classic"]),
                           f"{label}/{name}: the switch is seen with the modern path on")


def tga(size: int, pixel) -> bytes:
    header = struct.pack("<BBBHHBHHHHBB", 0, 0, 2, 0, 0, 0, 0, 0, size, size, 32, 0x28)
    body = bytearray()
    for y in range(size):
        for x in range(size):
            r, g, b = pixel(x, y)
            body += bytes((int(b), int(g), int(r), 255))
    return header + bytes(body)


def surface(x: int, y: int) -> dict[str, float]:
    """One original procedural plate: alternating metal and enamel squares, a groove grid, smooth and rough bands."""
    groove = min(x % 32, 31 - x % 32, y % 32, 31 - y % 32)
    relief = min(1.0, groove / 5.0)
    band = 0.5 + 0.5 * math.sin((x + y) * 0.09)
    return {"ao": 0.25 + 0.75 * relief, "roughness": 0.2 + 0.6 * band, "metalness": 1.0 if (x // 32 + y // 32) % 2 else 0.0}


def diffuse(x: int, y: int) -> tuple[float, float, float]:
    data = surface(x, y)
    shade = 0.75 + 0.25 * data["ao"]
    base = (176, 150, 118) if data["metalness"] else (92, 116, 140)
    return tuple(channel * shade for channel in base)


def orm(x: int, y: int) -> tuple[int, int, int]:
    data = surface(x, y)
    return tuple(round(255 * data[key]) for key in ("ao", "roughness", "metalness"))


def rmao(x: int, y: int) -> tuple[int, int, int]:
    ao, roughness, metalness = orm(x, y)
    return roughness, metalness, ao


def occlusion(x: int, y: int) -> tuple[int, int, int]:
    return (orm(x, y)[0],) * 3


def plate_normal(x: int, y: int) -> tuple[float, float, float]:
    def height(u: int, v: int) -> float:
        return surface(u % SIZE, v % SIZE)["ao"] * 3.0
    dx, dy = height(x - 1, y) - height(x + 1, y), height(x, y - 1) - height(x, y + 1)
    length = math.sqrt(dx * dx + dy * dy + 1.0)
    return tuple(127.5 + 127.5 * value / length for value in (dx, dy, 1.0))


def brush(lo: tuple[float, float, float], hi: tuple[float, float, float], material: str) -> str:
    planes = [(1, 0, 0, -hi[0]), (-1, 0, 0, lo[0]), (0, 1, 0, -hi[1]), (0, -1, 0, lo[1]), (0, 0, 1, -hi[2]), (0, 0, -1, lo[2])]
    sides = "\n".join(f'( {a} {b} {c} {d} ) ( ( 0.0078125 0 0 ) ( 0 0.0078125 0 ) ) "{material}"' for a, b, c, d in planes)
    return "{\nbrushDef3\n{\n" + sides + "\n}\n}\n"


def one_sided(lo: tuple[float, float, float], hi: tuple[float, float, float], side: int, material: str, texture: str = "") -> str:
    """A brush that shows `material` on one side, in the order of brush(), and nothing on the others."""
    lines = brush(lo, hi, "textures/common/caulk").splitlines(keepends=True)
    plane, matrix, _ = re.fullmatch(r"(\([^()]*\)) (.*) (\S+\n)", lines[3 + side]).groups()
    lines[3 + side] = f'{plane} {texture or matrix} "{material}"\n'
    return "".join(lines)


def fixture_material(name: str) -> str:
    extra = {"vertex": "\t\tvertexColor\n", "scrolling": "\t\tscroll 0.25, 0\n"}.get(name, "")
    text = f"{PREFIX}/{name}\n{{\n\tqer_editorimage {PREFIX}/{name}_d\n\tbumpmap {PREFIX}/plate_local\n"
    if name == "bright":
        text += f"\t{{\n\t\tmap {PREFIX}/{name}_d\n\t\trgb 0.5\n\t}}\n"
    text += f"\t{{\n\t\tblend diffusemap\n\t\tmap {PREFIX}/{name}_d\n{extra}\t}}\n\tspecularmap {PREFIX}/plate_s\n"
    if name == "authored":
        # the wrong answer on purpose: matte plastic, where the map beside its diffuse map says metal
        text += f"\tpbr {{\n\t\tworkflow metallicRoughness\n\t\talbedoMap {PREFIX}/{name}_d\n\t\tmetallic 0\n\t\troughness 1\n\t}}\n"
    return text + "}\n"


def write_fixture(game: Path, sidecars: dict[str, bytes]) -> None:
    """The room's own original textures and materials; `sidecars` maps "packed_orm" and so on to image bytes."""
    plate = tga(SIZE, diffuse)
    for name in PANELS:
        write(game / f"{PREFIX}/{name}_d.tga", plate)
    write(game / f"{PREFIX}/wall_d.tga", tga(SIZE, lambda x, y: (96, 96, 96)))
    write(game / f"{PREFIX}/plate_local.tga", tga(SIZE, plate_normal))
    write(game / f"{PREFIX}/plate_s.tga", tga(SIZE, lambda x, y: (70, 70, 70)))
    for name, data in sidecars.items():
        write(game / f"{PREFIX}/{name}.tga", data)
    walls = f"{PREFIX}/wall\n{{\n\tbumpmap _flat\n\tdiffusemap {PREFIX}/wall_d\n\tspecularmap _black\n}}\n"
    write(game / "materials/openq4_autopbr_fixture.mtr", walls + VIEW_MATERIALS + "".join(fixture_material(name) for name in PANELS))


def fixture_map(views: bool = False) -> str:
    room = [((-660, -500, -16), (660, 60, 0)), ((-660, -500, 320), (660, 60, 336)), ((-676, -500, 0), (-660, 60, 320)),
            ((660, -500, 0), (676, 60, 320)), ((-660, -516, 0), (660, -500, 320)), ((-660, 60, 0), (660, 76, 320))]
    world = 'Version 3\n{\n"classname" "worldspawn"\n' + "".join(brush(lo, hi, f"{PREFIX}/wall") for lo, hi in room)
    for index, name in enumerate(PANELS):
        left = -596 + index * PITCH
        world += brush((left, 40, 66), (left + 128, 60, 194), f"{PREFIX}/{name}")
    world += "}\n"

    def entity(shape: str = "", **keys: str) -> str:
        return "{\n" + "".join(f'"{key}" "{value}"\n' for key, value in keys.items()) + shape + "}\n"
    for start in ("info_player_start", "info_player_deathmatch"):
        world += entity(classname=start, name=start, origin=f"0 {CAMERA_Y} 8", angle="90")
    for name, origin, colour in (("key", "-240 -190 260", "1.0 0.95 0.85"), ("fill", "330 -150 180", "0.5 0.62 0.85"),
                                 ("rake", "-590 10 130", "0.7 0.55 0.4")):
        world += entity(classname="light", name=name, origin=origin, light_radius="620 620 420", _color=colour)
    if views:
        x, y = (int(value) for value in VIEWS["mirror"].split()[:2])
        plane = (y + CAMERA_Y) // 2		# so that the eye's reflection stands where the front camera does
        world += entity(one_sided((-310, plane - 8, 1), (310, plane, 319), 2, f"{PREFIX}/mirror"),
                        classname="func_static", name="mirror", model="mirror", solid="0", noshadows="1")
        x, y = (int(value) for value in VIEWS["remote"].split()[:2])
        # The screen fills that camera's view, and the picture runs once across it, bottom up.
        wide, high = 90 * HALF_WIDTH, 90 * HALF_WIDTH * 9 / 16
        across, up = 0.5 / wide, 0.5 / high
        world += entity(one_sided((x + 90, y - wide, 130 - high), (x + 98, y + wide, 130 + high), 1, f"{PREFIX}/remote",
                                  f"( ( {across} 0 {(y + wide) * across} ) ( 0 {-up} {(high - 130) * up} ) )"),
                        classname="func_static", name="remote", model="remote", solid="0", noshadows="1", cameraTarget="camera")
        world += entity(classname="func_cameraview", name="camera", origin=f"0 {CAMERA_Y} 130", angle="90")
    return world


def compile_fixture(args: argparse.Namespace, out: Path, failures: Failures) -> Path | None:
    """Compile the rooms once with the staged dedicated server; the runs copy them."""
    save = out / "fixture"
    game = save / "baseoq4"
    maps = {FIXTURE_MAP: fixture_map(), VIEWS_MAP: fixture_map(views=True)}
    if all((game / f"{name}.proc").is_file() and (game / f"{name}.map").read_text(encoding="utf-8") == text for name, text in maps.items()):
        return game
    shutil.rmtree(game, ignore_errors=True)
    write_fixture(game, {})
    for name, text in maps.items():
        write(game / f"{name}.map", text)
    (game / "logs").mkdir(parents=True, exist_ok=True)
    dedicated = dedicated_binary(args)
    values = {"fs_savepath": save, "fs_devpath": save, MULTIPLE: 1, "logFile": 2,
              "logFileName": "logs/openq4.log", "s_noSound": 1, "net_serverDedicated": 1,
              "com_compilerOutput": "fs_savepath"}  # by default the .proc lands beside the executable
    if args.basepath:
        values["fs_basepath"] = args.basepath
    command = [str(dedicated)]
    for key, value in values.items():
        command += ["+set", key, str(value)]
    command += [word for name in maps for word in ("+dmap", name)] + ["+quit"]
    with (save / "stdout.txt").open("wb") as stream:
        try:
            code: object = subprocess.run(command, cwd=dedicated.parent, stdout=stream, stderr=subprocess.STDOUT,
                                          timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            code = "timeout"
    log = game / "logs/openq4.log"
    text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
    built = all((game / f"{name}.proc").is_file() for name in maps) and "leaked" not in text.lower()
    failures.check(built, "the generated rooms compile", "" if built else f"exit {code}, see {save}")
    return game if built else None


def dedicated_binary(args: argparse.Namespace) -> Path:
    return (args.dedicated or args.binary.with_name(args.binary.name.replace("client", "ded"))).resolve()


def sidecar_set(kind: str) -> dict[str, bytes]:
    """Maps for the panels. "rmao" is "orm" with the same data in the other packing, and nothing else changed."""
    if kind == "none":
        return {}
    packed, ao = tga(SIZE, orm if kind == "orm" else rmao), tga(SIZE, occlusion)
    names = ("packed", "both", "authored", *CLASSIC_PANELS)
    return {**{f"{name}_{kind}": packed for name in names}, "occluded_ao": ao, "both_ao": ao}


SIDECAR_KINDS = ("none", "orm", "rmao")


def room_save(out: Path, compiled: Path, label: str, sidecars: dict[str, bytes]) -> Path:
    save = out / label
    shutil.rmtree(save, ignore_errors=True)
    shutil.copytree(compiled, save / "baseoq4", ignore=shutil.ignore_patterns("logs", "screenshots"))
    write_fixture(save / "baseoq4", sidecars)
    return save


def room_shots(prefix: str) -> list[str]:
    lines = []
    for name, position in CAMERAS.items():
        lines += [f"setviewpos {position}", "wait 12", *shot(f"{prefix}-{name}")]
    return lines


def panel_difference(a: Path, b: Path) -> dict[str, float]:
    """Mean change in the middle of each panel of the front view."""
    return panel_means(np.abs(rgb(a) - rgb(b)).max(axis=2))


def panel_means(values) -> dict[str, float]:
    height, width = values.shape
    scale = (width / 2) / ((40 - CAMERA_Y) * HALF_WIDTH)
    half = int(40 * scale)
    result = {}
    for index, name in enumerate(PANELS):
        x = int(width / 2 + (-596 + index * PITCH + 64) * scale)
        y = height // 2
        result[name] = round(float(values[y - half:y + half, x - half:x + half].mean()), 3)
    return result


def case_sidecars(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    compiled = compile_fixture(args, out, failures)
    if compiled is None:
        return
    for api in args.apis:
        for kind in SIDECAR_KINDS:
            save = room_save(out, compiled, f"sidecars/{api}/{kind}", sidecar_set(kind))
            lines = [*ROOM_START, *room_shots("classic"),
                     f"set {CLASSIFY} 1", "wait 8", *room_shots("rules"),
                     f"set {SIDECARS} 1", "wait 8", "pbrAuto status", *room_shots("sidecars"),
                     *[f"pbrAuto show {PREFIX}/{name}" for name in PANELS],
                     f"set {CLASSIFY} 0", "wait 8", "pbrAuto status", *room_shots("alone"),
                     f"set {SIDECARS} 0", "wait 8", *room_shots("back"), "quit"]
            code, text = run_client(args, save, api, FIXTURE_MAP.removeprefix("maps/"), lines)
            label = f"sidecars/{api}/{kind}"
            clean(failures, label, code, text)
            counts = statuses(text)
            report[label] = counts
            expected = (0, 0) if kind == "none" else (2, 1)
            failures.check(len(counts) >= 2 and all((c["packedMaps"], c["aoMaps"]) == expected for c in counts[:2]),
                           f"{label}: the maps are found", counts)
            lit = panel_means(rgb(picture(save, "classic-front")).max(axis=2))
            failures.check(all(15 < value < 250 for value in lit.values()), f"{label}: every panel is lit and in view", lit)
            ruled = panel_difference(picture(save, "classic-front"), picture(save, "rules-front"))
            report[f"{label}/ruled"] = ruled
            for name in PANELS:
                want = name not in CLASSIC_PANELS and name != "authored"
                failures.check((ruled[name] > 0.5) == want,
                               f"{label}: a rule {'changes' if want else 'leaves'} the {name} panel{'' if want else ' alone'}", ruled[name])
            for name in CAMERAS:
                failures.check(digest(picture(save, f"back-{name}")) == digest(picture(save, f"classic-{name}")) != "missing",
                               f"{label}/{name}: off again returns to the classic bytes")
            for name, reason in CLASSIC_PANELS.items():
                given = stays_classic(text, f"{PREFIX}/{name}")
                failures.check(given == reason, f"{label}: the {name} material stays classic", given)
            # which panels a map may move, against the same view by rules alone
            moved = panel_difference(picture(save, "rules-front"), picture(save, "sidecars-front"))
            report[f"{label}/moved"] = moved
            for name in PANELS:
                want = kind != "none" and name in ("packed", "occluded", "both")
                failures.check((moved[name] > 0.5) == want, f"{label}: the {name} panel {'changes' if want else 'keeps its picture'}",
                               moved[name])
            alone = panel_difference(picture(save, "classic-front"), picture(save, "alone-front"))
            report[f"{label}/alone"] = alone
            failures.check(alone["plain"] < 0.5 and alone["authored"] < 0.5 and (alone["packed"] > 0.5) == (kind != "none"),
                           f"{label}: without classification only materials with a map change", alone)
        for name in CAMERAS:
            pair = [digest(picture(out / f"sidecars/{api}/{kind}", f"sidecars-{name}")) for kind in ("orm", "rmao")]
            failures.check(pair[0] == pair[1] != "missing", f"sidecars/{api}/{name}: the same data packed as _rmao or _orm draws the same bytes")
    if len(args.apis) == 2:
        for kind in SIDECAR_KINDS:
            for name in CAMERAS:
                for stage in ("classic", "rules", "sidecars", "alone"):
                    delta = difference(*(picture(out / f"sidecars/{api}/{kind}", f"{stage}-{name}") for api in args.apis))
                    report[f"sidecars/parity/{kind}/{stage}/{name}"] = delta
                    if stage == "classic":
                        # What the backends' classic shading differs by already; "alone" still shows most of it.
                        classic = delta
                        continue
                    limit = (0.75, 6) if stage != "alone" else (max(0.75, classic["mean"] + 0.1), max(6, classic["p99"] + 1))
                    level = tone(picture(out / f"sidecars/{args.apis[0]}/{kind}", f"{stage}-{name}"))["mean"]
                    failures.check(delta["mean"] <= limit[0] and delta["p99"] <= limit[1] and level > 5,
                                   f"sidecars/{kind}/{stage}/{name}: OpenGL and Vulkan agree", delta)


# ---------------------------------------------------------------------------
# reload


def step_helper(steps: dict[str, object]):
    """Run each step's function once its marker appears in the log; the script holds long enough for it."""
    def helper(log: Path, stop: threading.Event) -> None:
        pending = dict(steps)
        while pending and not stop.is_set():
            text = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
            for marker in list(pending):
                if re.search(rf"^{marker}\s*$", text, re.MULTILINE):
                    pending.pop(marker)()
            time.sleep(0.05)
    return helper


def front(name: str) -> list[str]:
    return [f"setviewpos {CAMERAS['front']}", "wait 12", *shot(name)]


def resize(args: argparse.Namespace, width: int, height: int) -> list[str]:
    return [f"set r_customWidth {width}", f"set r_customHeight {height}", f"set r_windowWidth {width}", f"set r_windowHeight {height}",
            "vid_restart partial", "wait 40"]


# A folder this deep fits one image name, but not the two that a pair of maps needs.
DEEP = f"{PREFIX}/" + "a_folder_with_a_long_name/" * 4 + "plain"


def case_reload(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    compiled = compile_fixture(args, out, failures)
    if compiled is None:
        return
    fixture_name = FIXTURE_MAP.removeprefix("maps/")
    both_on = {CLASSIFY: 1, SIDECARS: 1}
    maps = sidecar_set("orm")
    hold = "waitMsec 2500"
    for api in args.apis:
        label = f"reload/{api}"
        folder = out / label / "live" / "baseoq4" / PREFIX

        def add(target: Path = folder) -> None:
            for name, data in maps.items():
                write(target / f"{name}.tga", data)

        def smooth() -> None:
            write(folder / "packed_orm.tga", tga(SIZE, lambda x, y: (255, 40, 255)))

        def remove(target: Path = folder) -> None:
            for name in maps:
                (target / f"{name}.tga").unlink()

        def spare_material(save: Path) -> None:
            """A material no surface uses, with the diffuse map of one that has a sidecar map."""
            with (save / "baseoq4/materials/openq4_autopbr_fixture.mtr").open("a", encoding="utf-8", newline="") as decls:
                decls.write(fixture_material("packed").replace(f"{PREFIX}/packed\n", f"{PREFIX}/spare\n", 1))

        save = room_save(out, compiled, f"{label}/live", {})
        spare_material(save)
        lines = [*ROOM_START, "pbrAuto status", *front("empty"),
                 # a file added under a running game changes nothing until something asks again,
                 # and the first use of another material with that diffuse map does not ask
                 "echo AUTOPBR_ADD", hold, f"pbrAuto show {PREFIX}/spare", "wait 8", "pbrAuto status", *front("unasked"), "pbrAuto reload", "wait 8", "pbrAuto status", *front("added"),
                 "echo AUTOPBR_SMOOTH", hold, "reloadImages", "wait 12", *front("smooth"),
                 "echo AUTOPBR_REMOVE", hold, "reloadImages", "wait 12", "pbrAuto status", *front("removed"),
                 "echo AUTOPBR_AGAIN", hold, "reloadDecls all", "wait 12", "pbrAuto status", *front("decls"),
                 "vid_restart", "wait 30", "pbrAuto status", *front("restarted"),
                 *resize(args, 800, 600), *front("small"), *resize(args, args.width, args.height), *front("resized"), "quit"]
        code, text = run_client(args, save, api, fixture_name, lines, cvars=both_on, helper=step_helper(
            {"AUTOPBR_ADD": add, "AUTOPBR_SMOOTH": smooth, "AUTOPBR_REMOVE": remove, "AUTOPBR_AGAIN": add}))
        clean(failures, label, code, text)
        counts = [(c["packedMaps"], c["aoMaps"]) for c in statuses(text)]
        failures.check(counts == [(0, 0), (0, 0), (3, 1), (0, 0), (3, 1), (3, 1)], f"{label}: maps come and go when asked", counts)
        shots = {name: digest(picture(save, name)) for name in
                 ("empty", "unasked", "added", "smooth", "removed", "decls", "restarted", "resized")}
        report[label] = {"status": statuses(text), "shots": shots}
        failures.check(f"{PREFIX}/spare\n  type" in text and shots["unasked"] == shots["empty"] != "missing",
                       f"{label}: a new file waits for a reload, also when a material is used for the first time")
        failures.check(shots["added"] not in (shots["empty"], "missing"), f"{label}: pbrAuto reload finds it")
        failures.check(shots["smooth"] not in (shots["added"], shots["empty"], "missing"), f"{label}: reloadImages reads the new contents")
        failures.check(shots["removed"] == shots["empty"], f"{label}: a removed file is forgotten")
        failures.check(shots["decls"] == shots["added"], f"{label}: reloadDecls finds the maps again")
        failures.check(shots["restarted"] == shots["added"], f"{label}: a renderer restart draws the same")
        small = picture(save, "small")
        failures.check(small.is_file() and rgb(small).shape[:2] == (600, 800) and shots["resized"] == shots["added"],
                       f"{label}: a window made smaller and larger again draws the same", rgb(small).shape if small.is_file() else "missing")

        # Names that do not fit one image together: the maps are refused, and the material is drawn by rule.
        save = room_save(out, compiled, f"{label}/names", {f"{DEEP.removeprefix(PREFIX + '/')}_{kind}": data
                         for kind, data in (("d", tga(SIZE, diffuse)), ("rmao", tga(SIZE, rmao)), ("ao", tga(SIZE, occlusion)))})
        decls = save / "baseoq4/materials/openq4_autopbr_fixture.mtr"
        write(decls, decls.read_text(encoding="utf-8").replace(f"{PREFIX}/plain_d", f"{DEEP}_d"))
        lines = [*ROOM_START, "pbrAuto status", f"pbrAuto show {PREFIX}/plain", *front("names"), "quit"]
        code, text = run_client(args, save, api, fixture_name, lines, cvars=both_on)
        clean(failures, f"{label} long names", code, text)
        failures.check("their names do not fit one image name" in text and "sidecar maps ignored" in text
                       and [(c["packedMaps"], c["aoMaps"]) for c in statuses(text)] == [(0, 0)]
                       and digest(picture(save, "names")) == shots["empty"],
                       f"{label}: maps with names too long for one image are refused by name and the rules still apply")

        # Another map looks again, without a command. (Restarting the same map keeps its world and images as they are.)
        save = room_save(out, compiled, f"{label}/maps", {})
        for built in list((save / "baseoq4/maps/tools").glob("openq4_autopbr.*")):
            shutil.copyfile(built, built.with_name(f"openq4_autopbr_b{built.suffix}"))
        # The first map alone references the spare material, so loading the second purges it. Its first use there
        # is no reload: the maps, whose files are gone by then, stay as the level found them.
        spare_material(save)
        first = save / f"baseoq4/{FIXTURE_MAP}.map"
        write(first, first.read_text(encoding="utf-8").replace(
            '"classname" "worldspawn"\n', f'"classname" "worldspawn"\n"mtr_spare" "{PREFIX}/spare"\n', 1))
        write(save / "baseoq4/autopbr_second.cfg",
              "\n".join([*ROOM_START, "pbrAuto status", *front("second"), "echo AUTOPBR_REMOVE", hold,
                         f"pbrAuto show {PREFIX}/spare", "wait 8", "pbrAuto status", *front("used"), "quit"]) + "\n")
        lines = [*ROOM_START, "pbrAuto status", *front("first"), "echo AUTOPBR_ADD", hold,
                 "set g_autoExecAfterMapLoad autopbr_second.cfg", "g_stopTime 0", f"map {fixture_name}_b"]
        code, text = run_client(args, save, api, fixture_name, lines, cvars=both_on, helper=step_helper(
            {"AUTOPBR_ADD": lambda target=save / "baseoq4" / PREFIX: add(target),
             "AUTOPBR_REMOVE": lambda target=save / "baseoq4" / PREFIX: remove(target)}))
        clean(failures, f"{label} map change", code, text)
        counts = [(c["packedMaps"], c["aoMaps"]) for c in statuses(text)]
        failures.check(counts[:2] == [(0, 0), (2, 1)], f"{label}: a map change looks again", counts)
        failures.check(counts[2:] == [(3, 1)] and digest(picture(save, "used")) == digest(picture(save, "second")) != "missing",
                       f"{label}: a material of the last map, first used during play, is not taken for a reload", counts)
        failures.check(digest(picture(save, "second")) == shots["added"], f"{label}: the next map draws the maps")

        # A damaged map ends the level with an error that names it. Once it is corrected, everything is as before.
        save = room_save(out, compiled, f"{label}/damaged", {})
        target = save / "baseoq4" / PREFIX
        damaged = target / "both_ao.tga"
        write(save / "baseoq4/autopbr_second.cfg",
              "\n".join([*ROOM_START, "pbrAuto status", *front("corrected"), "echo AUTOPBR_REMOVE", hold,
                         "reloadDecls all", "wait 12", "pbrAuto status", *front("removed"), "quit"]) + "\n")
        lines = [*ROOM_START, "echo AUTOPBR_DAMAGE", hold, "pbrAuto reload", "wait 8", "echo AUTOPBR_CORRECT", hold,
                 "set g_autoExecAfterMapLoad autopbr_second.cfg", "g_stopTime 0", f"map {fixture_name}"]
        code, text = run_client(args, save, api, fixture_name, lines, cvars=both_on, helper=step_helper(
            {"AUTOPBR_DAMAGE": lambda: (add(target), write(damaged, maps["both_ao"][:200])),
             "AUTOPBR_CORRECT": lambda: write(damaged, maps["both_ao"]), "AUTOPBR_REMOVE": lambda: remove(target)}))
        errors = bad_lines(text)
        failures.check(code == 0 and len(errors) == 1 and "LoadTGA" in errors[0] and "both_ao.tga" in errors[0],
                       f"{label}: a damaged map ends the level with one error that names it", errors[:4] or f"exit {code}")
        counts = [(c["packedMaps"], c["aoMaps"]) for c in statuses(text)]
        failures.check(counts == [(2, 1), (0, 0)] and digest(picture(save, "corrected")) == shots["added"]
                       and digest(picture(save, "removed")) == shots["empty"],
                       f"{label}: after that error the corrected map draws and reloadDecls still looks again", counts)

        for thread in (0, 1, 2) if api == "vk" else ():
            save = room_save(out, compiled, f"{label}/thread{thread}", maps)
            lines = [*ROOM_START, *front("frame"), f"set {CLASSIFY} 0", f"set {SIDECARS} 0", "wait 8",
                     *front("off"), f"set {CLASSIFY} 1", f"set {SIDECARS} 1", "wait 8", *front("again"), "quit"]
            code, text = run_client(args, save, api, fixture_name, lines, cvars={**both_on, "r_vkRenderThread": thread})
            clean(failures, f"{label} r_vkRenderThread {thread}", code, text)
            failures.check(digest(picture(save, "frame")) == digest(picture(save, "again")) == shots["added"],
                           f"{label}: r_vkRenderThread {thread} draws the same, also after a live switch")


# ---------------------------------------------------------------------------
# rules


def case_rules(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    compiled = compile_fixture(args, out, failures)
    if compiled is None:
        return
    plain = f"{PREFIX}/plain"
    extend = f'version 1\nrule {{ name "{plain}" roughness 0.2 metalness 1 reflect 1 }}\n'
    replace = f'version 1\nreplaceDefaults\nrule {{ name "{PREFIX}/packed" roughness 0.3 }}\n'
    broken = extend + 'rule { name "*" roughness 7 }\n'
    hold = "waitMsec 2000"
    show = f"pbrAuto show {plain}"
    for api in args.apis:
        label = f"rules/{api}"
        save = room_save(out, compiled, label, {})
        rules = save / f"baseoq4/{RULES_FILE}"
        lines = [*ROOM_START, show, *front("default"),
                 f'pbrAuto set "{plain}" roughness 0.2 metalness 1 reflect 1', "wait 8", show, *front("live"),
                 "pbrAuto list plain", f'pbrAuto reset "{plain}"', "wait 8", show, *front("reset"),
                 f'pbrAuto set "{PREFIX}/pl*" off', "wait 8", show, *front("excluded"), "pbrAuto reset", "wait 8",
                 "echo AUTOPBR_EXTEND", hold, "pbrAuto reload", "wait 8", show, *front("file"),
                 "echo AUTOPBR_BROKEN", hold, "pbrAuto reload", "wait 8", show, *front("kept"),
                 "echo AUTOPBR_REPLACE", hold, "pbrAuto reload", "wait 8", show, *front("replaced"),
                 "echo AUTOPBR_GONE", hold, "pbrAuto reload", "wait 8", show, *front("gone"),
                 "pbrAuto set", "pbrAuto set nonsense", "pbrAuto set name roughness 9", "pbrAuto nonsense", "quit"]
        code, text = run_client(args, save, api, FIXTURE_MAP.removeprefix("maps/"), lines, cvars={CLASSIFY: 1}, helper=step_helper({
            "AUTOPBR_EXTEND": lambda: write(rules, extend), "AUTOPBR_BROKEN": lambda: write(rules, broken),
            "AUTOPBR_REPLACE": lambda: write(rules, replace), "AUTOPBR_GONE": lambda: rules.unlink()}))
        clean(failures, label, code, text)
        shots = {name: digest(picture(save, name)) for name in
                 ("default", "live", "reset", "excluded", "file", "kept", "replaced", "gone")}
        report[label] = {"shots": shots, "answers": re.findall(r"^  (?:roughness|stays classic).*", text, re.MULTILINE)}
        failures.check("missing" not in shots.values(), f"{label}: every picture was taken")
        failures.check(shots["live"] != shots["default"], f"{label}: a live rule shows")
        failures.check(shots["reset"] == shots["default"] == shots["gone"], f"{label}: reset and a removed file return to the built-in rules")
        failures.check(shots["excluded"] not in (shots["default"], shots["live"]), f"{label}: off keeps the material classic")
        failures.check(shots["file"] == shots["live"], f"{label}: the same rule in the file draws the same")
        failures.check(shots["kept"] == shots["file"] and "the file is ignored" in text,
                       f"{label}: a file with an error is refused and the last good one stays")
        failures.check(shots["replaced"] not in (shots["file"], shots["default"]), f"{label}: replaceDefaults drops the built-in rules")

        # What the file does to a session that starts with it, and over a map change to another state of it.
        save = room_save(out, compiled, f"{label}-start", {})
        rules = save / f"baseoq4/{RULES_FILE}"
        write(rules, extend)
        for built in list((save / "baseoq4/maps/tools").glob("openq4_autopbr.*")):
            for name in "bc":
                shutil.copyfile(built, built.with_name(f"openq4_autopbr_{name}{built.suffix}"))
        fixture_name = FIXTURE_MAP.removeprefix("maps/")
        write(save / "baseoq4/autopbr_b.cfg", "\n".join([
            *ROOM_START, "pbrAuto status", *front("broken"), "echo AUTOPBR_HUGE", hold,
            "set g_autoExecAfterMapLoad autopbr_c.cfg", "g_stopTime 0", f"map {fixture_name}_c"]) + "\n")
        write(save / "baseoq4/autopbr_c.cfg", "\n".join([*ROOM_START, "pbrAuto status", *front("huge"), "quit"]) + "\n")
        lines = [*ROOM_START, "pbrAuto status", *front("start"), "echo AUTOPBR_BROKEN", hold,
                 "set g_autoExecAfterMapLoad autopbr_b.cfg", "g_stopTime 0", f"map {fixture_name}_b"]
        code, text = run_client(args, save, api, fixture_name, lines, cvars={CLASSIFY: 1}, helper=step_helper({
            "AUTOPBR_BROKEN": lambda: write(rules, broken),
            "AUTOPBR_HUGE": lambda: write(rules, extend + "// " + "x" * 65536 + "\n")}))
        clean(failures, f"{label} from the start", code, text)
        started = {name: digest(picture(save, name)) for name in ("start", "broken", "huge")}
        report[f"{label}/start"] = {"shots": started, "status": statuses(text)}
        failures.check([c["fileRules"] for c in statuses(text)] == [1, 0, 0] and started["start"] == shots["file"],
                       f"{label}: a session that starts with the file draws by it", statuses(text))
        failures.check(started["broken"] == started["huge"] == shots["default"] and "file is larger than 64 KiB" in text,
                       f"{label}: a level that loads with a refused file has the built-in rules only")


# ---------------------------------------------------------------------------
# views and live


def view_shots(prefix: str) -> list[str]:
    lines = []
    for name, position in VIEWS.items():
        lines += [f"setviewpos {position}", "wait 12", *shot(f"{prefix}-{name}")]
    # Without separation both eyes are the front view at half its width.
    lines += [f"setviewpos {VIEWS['front']}", "r_stereoSeparation 0", "r_stereo3D 1", "wait 12", *shot(f"{prefix}-stereo"),
              "r_stereoSeparation 8", "wait 12", *shot(f"{prefix}-apart"), "r_stereo3D 0", "wait 12"]
    return lines


VIEW_SHOTS = (*VIEWS, "stereo", "apart")


def as_front(path: Path, view: str, shift: tuple[int, int] = (0, 0)):
    """The panels of a picture as the front view has them, in blocks that hide what resampling does to single pixels."""
    image = rgb(path).astype(np.float32)
    height, width = image.shape[:2]
    if view == "mirror":
        image = image[:, ::-1]
    elif view in ("left", "right"):
        image = image[:, :width // 2] if view == "left" else image[:, width // 2:]
    image = np.roll(image, shift, axis=(0, 1))
    columns = image.shape[1] // 160
    blocks = image[:height // 90 * 90, :columns * 160].reshape(90, height // 90, 160, columns, 3).mean(axis=(1, 3))
    scale = 80 / ((40 - CAMERA_Y) * HALF_WIDTH)
    reach, across = int(56 * scale), int(590 * scale)
    return blocks[45 - reach:45 + reach, 80 - across:80 + across]


def case_views(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    compiled = compile_fixture(args, out, failures)
    if compiled is None:
        return
    map_name = VIEWS_MAP.removeprefix("maps/")
    for api in args.apis:
        label = f"views/{api}"
        save = room_save(out, compiled, f"{label}/candidate", sidecar_set("orm"))
        switch = {on: [f"set {CLASSIFY} {on}", f"set {SIDECARS} {on}", "wait 10", "pbrAuto status"] for on in (0, 1)}
        lines = [*ROOM_START, *view_shots("off"), *switch[1], *view_shots("on"), *switch[0], *view_shots("back"), "quit"]
        code, text = run_client(args, save, api, map_name, lines, cvars=STILL)
        clean(failures, label, code, text)
        counts = statuses(text)
        failures.check([c["effective"] for c in counts] == [1, 0] and counts[0]["packedMaps"] == 2 and "r_stereo3D:" not in text,
                       f"{label}: the switch took effect and was undone, and no stereo frame was refused", counts)
        report[label] = counts
        for name in VIEW_SHOTS:
            failures.check(digest(picture(save, name_of("off", name))) == digest(picture(save, name_of("back", name))) != "missing",
                           f"{label}/{name}: on and off again returns to the same bytes")
        if any(not picture(save, name_of(kind, name)).is_file() for kind in ("off", "on") for name in VIEW_SHOTS):
            continue
        front = {kind: as_front(picture(save, name_of(kind, "front")), "front") for kind in ("off", "on")}
        effect = float(np.abs(front["on"] - front["off"]).mean())
        failures.check(effect > 3, f"{label}: the switch shows in the main view", round(effect, 2))
        # Eyes that stand apart see the panels a little to one side, and the screen's camera stands a hair below the
        # player's eye: by as many pixels as fit the classic picture best.
        fits = {"apart": [(0, x) for x in range(-16, 17)], "remote": [(y, x) for y in range(-4, 5) for x in range(-4, 5)]}
        moved = {}
        for name, shown in (("mirror", "mirror"), ("remote", "remote"), ("left", "stereo"), ("right", "stereo"), ("left", "apart"), ("right", "apart")):
            shift = min(fits.get(shown, [(0, 0)]), key=lambda by: float(np.abs(as_front(picture(save, name_of("off", shown)), name, by) - front["off"]).mean()))
            moved[f"{shown} {name}"] = shift
            seen = {kind: as_front(picture(save, name_of(kind, shown)), name, shift) for kind in ("off", "on")}
            # What the classic picture differs by is the way the view is drawn; the feature may not add to it.
            gap = {kind: round(float(np.abs(seen[kind] - front[kind]).mean()), 3) for kind in seen}
            gap["effect"] = round(float(np.abs(seen["on"] - seen["off"]).mean()), 3)
            gap["main view"] = round(effect, 3)
            report[f"{label}/{shown}-{name}"] = gap
            # Two eyes apart see the sides of the panels differently, which the classic picture shows as well.
            failures.check(gap["on"] <= gap["off"] * 1.5 + 0.5 and gap["on"] < effect / (3 if shown == "apart" else 4) and abs(gap["effect"] - effect) < 0.5 + effect / 10,
                           f"{label}/{shown} {name}: automatic materials look as in the main view", gap)
        failures.check(moved["apart left"][1] * moved["apart right"][1] < 0, f"{label}: the eyes stand apart", moved)
        if args.baseline_binary is None:
            failures.check(False, f"{label}: needs --baseline-binary")
            continue
        base = room_save(out, compiled, f"{label}/baseline", sidecar_set("orm"))
        code, text = run_client(args, base, api, map_name, [*ROOM_START, *view_shots("off"), "quit"], binary=args.baseline_binary, cvars=STILL)
        clean(failures, f"{label} baseline", code, text)
        for name in VIEW_SHOTS:
            pair = [digest(picture(folder, name_of("off", name))) for folder in (base, save)]
            failures.check(pair[0] == pair[1] != "missing", f"{label}/{name}: off is byte-identical to the baseline", [value[:16] for value in pair])


def name_of(kind: str, view: str) -> str:
    return f"{kind}-{view}"


ARENA = (9400, -6700, 24)
FIGHTERS = [("monster_gunner", -220 + 220 * i, 520) for i in range(3)] + [("char_marine_hyperblaster", -90 + 90 * i, 170 + 40 * (i % 2)) for i in range(3)]
# the marines'; the effect that burns a dead Strogg adds an opaque stage of its own, which keeps the living one classic
CHARACTER_MATERIAL = "models/characters/marine/body"
SMOKES = ("effects/smoke/slowsmoke_64.fx", "effects/fire/columnshort_64.fx", "effects/smoke/slowsmoke_256.fx")
NEIGHBOURS = {
    "r_smokeLighting": 1, "r_shadows": 1, "r_useShadowMap": 1, "r_shadowMapPointLights": 1, "r_shadowMapCSM": 1,
    "r_surfaceBuffer": 1, "r_ssao": 1, "r_ssaoMethod": 2,
    "g_screenShake": 0,  # a blast would move the view also while the clock stands still
}
MOMENTS = 8


def case_live(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    """Marines and Strogg fight in front of the camera while the clock runs. At each moment the clock stands still for
    one picture of what the running game kept up to date and one after the feature was built again from nothing."""
    for api in args.apis:
        for kind, cvars in (("alone", STILL), ("neighbours", NEIGHBOURS)):
            label = f"live/{api}/{kind}"
            save = out / label
            shutil.rmtree(save / "baseoq4", ignore_errors=True)
            x, y, z = ARENA
            lines = ["god", "notarget", "noclip", "wait 60", "killMonsters", "killMoveables", "wait 10", f"setviewpos {x} {y} 72 0 90 0"]
            lines += [f'spawn {name} name pbr_{i} origin "{x + dx} {y + dy} {z}" angle {270 if dy > 400 else 90}' for i, (name, dx, dy) in enumerate(FIGHTERS)]
            if kind == "neighbours":
                lines += [f'spawn func_fx name pbr_fx{i} origin "{x - 240 + 240 * i} {y + 330} {z}" fx {name} loop 1 start_on 1' for i, name in enumerate(SMOKES)]
            lines += ["wait 90"]
            for moment in range(MOMENTS):
                on = int(moment < MOMENTS - 2)		# the last two run with the feature off, after it was on
                switch = {value: [f"set {CLASSIFY} {value}", "wait 6"] for value in (0, 1)}
                lines += [*switch[on], "wait 17", "g_stopTime 1", "wait 3", *shot(f"{moment}-kept"), *shot(f"{moment}-again"),
                          *switch[1 - on], *shot(f"{moment}-other"), *switch[on], *shot(f"{moment}-rebuilt")]
                if on:
                    lines += [f"echo AUTOPBR_MOMENT {moment}", f"pbrAuto show {CHARACTER_MATERIAL}", "pbrAuto status"]
                if moment == 0 and kind == "neighbours":
                    lines += ["surfaceBufferInfo", "rendererSmokeLightingStatus"]
                    for name in ("r_smokeLighting", "r_useShadowMap", "r_surfaceBuffer"):
                        lines += [f"set {name} 0", "wait 6", *shot(f"without-{name}"), f"set {name} 1", "wait 6"]
                    lines += shot("with-all")
                lines += ["g_stopTime 0"]
            code, text = run_client(args, save, api, "game/airdefense1", lines + ["quit"], cvars={"com_performancePreset": "enhanced", **cvars})
            clean(failures, label, code, text)
            rows = {}
            for moment in range(MOMENTS):
                # A lamp that flickers can be a frame late in the first picture, so the second is the one compared.
                rows[moment] = {pair: difference(picture(save, f"{moment}-again"), picture(save, f"{moment}-{pair}")) for pair in ("kept", "rebuilt", "other")}
            moved = [difference(picture(save, f"{i}-kept"), picture(save, f"{i + 1}-kept"))["changed"] for i in range(MOMENTS - 1)]
            report[label] = {"moments": rows, "moved": moved, "status": statuses(text)[:1]}
            failures.check(min(moved) > 0.001, f"{label}: the scene moves between the moments", moved)
            late = {moment: row["kept"] for moment, row in rows.items() if row["kept"]["changed"]}
            failures.check(len(late) <= 1, f"{label}: the clock stood still for the pictures", late)
            failures.check(all(rows[moment]["other"]["changed"] > 0.05 for moment in rows), f"{label}: the switch shows at every moment",
                           [row["other"]["mean"] for row in rows.values()])
            failures.check(all(not row["rebuilt"]["changed"] for row in rows.values()), f"{label}: what was kept up to date is what is built from nothing",
                           {moment: row["rebuilt"] for moment, row in rows.items() if row["rebuilt"]["changed"]})
            worn = re.findall(re.escape(CHARACTER_MATERIAL) + r"\r?\n(?:  .*\r?\n)*?  (roughness .*|stays classic.*)", text)
            failures.check(len(worn) == MOMENTS - 2 and all(line.startswith("roughness") for line in worn), f"{label}: the marines wear an automatic material", worn[:1])
            if kind == "neighbours":
                proof = {name: difference(picture(save, "with-all"), picture(save, f"without-{name}"))["mean"]
                         for name in ("r_smokeLighting", "r_useShadowMap", "r_surfaceBuffer")}
                lit, buffer = re.search(r"litSurfs=([1-9]\d*)", text), re.search(r"native PBR ([1-9]\d*)\), consumers occlusion", text)
                report[label]["neighbours"] = {**proof, "lit smoke": lit and lit[0], "surface buffer": buffer and buffer[0]}
                failures.check(min(proof.values()) > 0 and lit is not None and buffer is not None,
                               f"{label}: smoke lighting, shadow maps and the surface buffer were at work", report[label]["neighbours"])


# ---------------------------------------------------------------------------
# timing

# map, camera, and whether a listen server runs it
TIMED = {"hangar1": ("game/hangar1", SCENES["game/hangar1"]["deck"], False), "waste": ("game/waste", SCENES["game/waste"]["tunnel"], False),
         "q4dm1": ("mp/q4dm1", "-4480 5440 70 0 270 0", True)}


def case_timing(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    """Whole frames, uncapped, with the clock running: off, on, on, off, and so on, so that a slow drift cancels out."""
    for api in args.apis:
        for short in args.timed or TIMED:
            map_name, camera, server = TIMED[short]
            label = f"timing/{api}/{short}"
            save = out / label
            shutil.rmtree(save / "baseoq4/diagnostics", ignore_errors=True)
            lines = ["wait 60", "god", "notarget", "noclip", "waitMsec 1500", f"setviewpos {camera}", "waitMsec 1500"]
            legs = []
            for index, on in enumerate((0, 1, 1, 0) * args.rounds):
                name = f"{index:02d}_{'on' if on else 'off'}"
                legs.append((name, on))
                lines += [f"set {CLASSIFY} {on}", "waitMsec 900", f"profileFrameWork 60000 diagnostics/{name}.csv", f"waitMsec {args.leg}", "profileFrameWork 0"]
                if index < 2:
                    lines += ["wait 5", "pbrAuto status", *shot(name), "waitMsec 300"]
            # what looking for the maps of every material costs, which a level load does once
            lines += [f"set {SIDECARS} 1", "waitMsec 1500", "pbrAuto status", "waitMsec 300"]
            cvars = {"r_vkValidation": 0, "com_fixedTic": 0, "com_maxfps": 0, "com_hiddenWindowCap": 0, "com_performancePreset": "enhanced"}
            tail = None
            if server:
                cvars |= {"com_gameMode": "MP", "si_gameType": "DM", "si_pure": 0, "net_allowCheats": 1, "net_ip": "127.0.0.1", "net_LANServer": 1,
                          "net_port": args.port, "ui_autoJoin": 1, "net_serverDedicated": 0, "g_autoExecAfterMapLoadDelayMs": 500}
                tail = ["+spawnServer", map_name]
            code, text = run_client(args, save, api, map_name, lines + ["quit"], cvars=cvars, tail=tail)
            clean(failures, label, code, text)
            counts = statuses(text)
            failures.check([(c["effective"], c["classified"] > 20) for c in counts[:2]] == [(0, False), (1, True)]
                           and digest(picture(save, "00_off")) != digest(picture(save, "01_on")) != "missing", f"{label}: the feature is timed", counts)
            times: dict[int, list[list[float]]] = {0: [], 1: []}
            for name, on in legs:
                path = save / f"baseoq4/diagnostics/{name}.csv"
                if not path.is_file():
                    failures.check(False, f"{label}: {name} has frame times")
                    continue
                with path.open(newline="") as stream:
                    times[on].append([float(row["totalMs"]) for row in csv.DictReader(stream)][2:])
            if min(len(times[0]), len(times[1])) < 2 * args.rounds:
                continue

            def summary(frames: list[float]) -> dict[str, float]:
                return {"mean": statistics.fmean(frames), "median": statistics.median(frames), "p99": float(np.percentile(frames, 99))}
            each = {on: [summary(frames) for frames in times[on]] for on in times}
            row = {"frames": [sum(map(len, times[on])) for on in (0, 1)], "lookup": (re.findall(r"sidecar files: (.* msec)", text) or [None])[-1]}
            for what in ("mean", "median", "p99"):
                off, on = (statistics.fmean(leg[what] for leg in each[value]) for value in (0, 1))
                rounds = [(sum(leg[what] for leg in each[1][i:i + 2]) / sum(leg[what] for leg in each[0][i:i + 2]) - 1) * 100 for i in range(0, 2 * args.rounds, 2)]
                row[what] = {"off": round(off, 3), "on": round(on, 3), "added": round(on - off, 3), "percent": round((on / off - 1) * 100, 1),
                             "percent per round": [round(value, 1) for value in rounds]}
            report[label] = row
            print(f"time {label} {args.width}x{args.height}: {json.dumps(row)}", flush=True)


# ---------------------------------------------------------------------------
# pure and host


def case_host(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    """A pure listen server settles its pack list only after its own level is loaded, and reads any file until then."""
    compiled = compile_fixture(args, out, failures)
    if compiled is None:
        return
    fixture_name = FIXTURE_MAP.removeprefix("maps/")
    chrome, matte = tga(SIZE, lambda x, y: (255, 40, 255)), tga(SIZE, lambda x, y: (255, 230, 0))
    # The room is a pack, which its use puts on the list. Of the maps in it, a loose file hides one.
    room = room_save(out, compiled, "host/room", {"both_orm": matte, "occluded_ao": tga(SIZE, occlusion)}) / "baseoq4"
    for api in args.apis:
        shots = {}
        for name, pure, loose in (("clean", 1, False), ("mixed", 1, True), ("open", 0, True)):
            label = f"host/{api}/{name}"
            save = out / label
            shutil.rmtree(save, ignore_errors=True)
            game = save / "baseoq4"
            write(game / "openQ4Config.cfg", "// a new player's, whose absence would be reported\n")
            with zipfile.ZipFile(game / "zz_room.pk4", "w", zipfile.ZIP_DEFLATED) as pack:
                for path in sorted(path for path in room.rglob("*") if path.is_file()):
                    entry = path.relative_to(room).as_posix()
                    for alias in (entry, entry.replace("openq4_autopbr.", "openq4_autopbr_b.")) if entry.startswith("maps/") else (entry,):
                        pack.write(path, alias) if alias not in pack.namelist() else None
            if loose:
                write(game / f"{PREFIX}/packed_orm.tga", chrome)
                write(game / f"{PREFIX}/both_orm.tga", chrome)
                write(game / RULES_FILE, 'version 1\nrule { name "*" roughness 0.05 metalness 1 }\n')

            def look(step: str) -> list[str]:
                return ["wait 60", "g_showHud 0", "pbrAuto status", *[f"pbrAuto show {PREFIX}/{panel}" for panel in ("plain", "packed", "both")], *shot(step)]
            write(game / "autopbr_second.cfg", "\n".join([*look("second"), "disconnect", "wait 30", "quit"]) + "\n")
            lines = [*look("first"), "set g_autoExecAfterMapLoad autopbr_second.cfg", f"spawnServer {fixture_name}_b"]
            code, text = run_client(args, save, api, "", lines, tail=["+spawnServer", fixture_name], cvars={
                **STILL, CLASSIFY: 1, SIDECARS: 1, "com_gameMode": "MP", "si_gameType": "DM", "si_pure": pure, "si_warmup": 0, "net_serverDedicated": 0,
                "developer": 1,  # names every image that is read again
                "net_ip": "127.0.0.1", "net_enableIPv6": 0, "net_LANServer": 1, "net_port": args.port, "ui_autoJoin": 1, "ui_name": "Host",
                "ui_retained": 0, "g_autoExecAfterMapLoadDelayMs": 500})
            clean(failures, label, code, text)
            counts = statuses(text)
            shots[name] = {step: digest(picture(save, step)) for step in ("first", "second")}
            answers = re.findall(r"^  (?:roughness|sidecar image).*", text, re.M)
            report[label] = {"status": counts, "answers": answers, "shots": shots[name]}
            if not failures.check(len(counts) == 2 and "missing" not in shots[name].values(), f"{label}: both levels were hosted", counts):
                continue
            wanted = {"locked": pure, "fileRules": int(loose and not pure), "packedMaps": 2 if loose and not pure else 1, "aoMaps": 1}
            failures.check(all(c[key] == value for c in counts for key, value in wanted.items()), f"{label}: {wanted}", counts)
            again = re.findall(rf"^reloading {PREFIX}/(\w+)\.$", text, re.M)
            failures.check(again == ["both_orm"] * (2 if loose and pure else 0), f"{label}: only a map a loose file stood in for is read again, once a level", again)
            if loose:
                # else the level load never saw what the list then took away
                failures.check(text.count(f"{RULES_FILE}: 1 rules") >= 2, f"{label}: each level load read the loose files")
        if len(shots) == 3:
            for step in ("first", "second"):
                failures.check(shots["mixed"][step] == shots["clean"][step] != shots["open"][step],
                               f"host/{api}/{step}: a pure host draws what it draws without the loose files", {name: value[step][:8] for name, value in shots.items()})


def case_pure(args: argparse.Namespace, out: Path, failures: Failures, report: dict) -> None:
    if not args.basepath:
        failures.check(False, "pure: needs --basepath, to place its maps beside stock diffuse maps")
        return
    dedicated = dedicated_binary(args)
    stems = stock_diffuse_stems(Path(args.basepath), "maps/mp/q4dm1.proc")
    failures.check(len(stems) > 8, "pure: diffuse maps of mp/q4dm1 found", len(stems))
    chrome = tga(32, lambda x, y: (255, 40, 255))
    for pure in (1, 0):
        label = f"pure/si_pure{pure}"
        folder = out / label
        shutil.rmtree(folder, ignore_errors=True)
        server, client = folder / "server", folder / "client"
        for role in (server, client):
            (role / "baseoq4/logs").mkdir(parents=True)
        # half of the client's maps are loose, half in a pack the server does not have
        for stem in stems[::2]:
            write(client / f"baseoq4/{stem}_orm.tga", chrome)
        with zipfile.ZipFile(client / "baseoq4/zz_sidecars.pk4", "w", zipfile.ZIP_DEFLATED) as pack:
            for stem in stems[1::2]:
                pack.writestr(f"{stem}_orm.tga", chrome)
        write(client / f"baseoq4/{RULES_FILE}", 'version 1\nreplaceDefaults\nrule { name "*" roughness 0.05 metalness 1 }\n')
        write(server / "baseoq4/pure_server.cfg", "echo AUTOPBR_SERVER_READY\n")
        common = {"net_ip": "127.0.0.1", "net_enableIPv6": 0, "net_LANServer": 1, "si_gameType": "DM", "com_gameMode": "MP",
                  "net_clientDownload": 0, "g_stopTime": 0}
        command = [str(dedicated)]
        for key, value in {**common, "fs_savepath": server, "fs_devpath": server, "fs_basepath": args.basepath, "logFile": 2,
                           "logFileName": "logs/openq4.log", "s_noSound": 1, MULTIPLE: 1,
                           "net_port": args.port, "net_serverDedicated": 1, "si_pure": pure, "si_name": "REN-28",
                           "g_autoExecAfterMapLoad": "pure_server.cfg", "g_autoExecAfterMapLoadDelayMs": 0}.items():
            command += ["+set", key, str(value)]
        command += ["+spawnServer", "mp/q4dm1"]
        lines = ["wait 60", "pbrAuto status", "wait 5", *shot("pure"), "disconnect", "wait 30", "quit"]
        with (server / "stdout.txt").open("wb") as stream:
            process = subprocess.Popen(command, cwd=dedicated.parent, stdout=stream, stderr=subprocess.STDOUT,
                                       creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
            try:
                log = server / "baseoq4/logs/openq4.log"
                until = time.monotonic() + args.timeout
                while time.monotonic() < until and process.poll() is None and not (
                        log.is_file() and "\nAUTOPBR_SERVER_READY" in log.read_text(encoding="utf-8", errors="replace")):
                    time.sleep(0.5)
                code, text = run_client(args, client, args.apis[0], "", lines, cvars={
                    **common, CLASSIFY: 1, SIDECARS: 1, "ui_autoJoin": 1, "ui_name": "Pure", "net_port": args.port + 1,
                    "ui_retained": 0, "g_autoExecAfterMapLoadDelayMs": 500}, tail=["+connect", f"127.0.0.1:{args.port}"])
            finally:
                if process.poll() is None:
                    process.kill()  # only the server started above
                process.wait()
        counts = statuses(text)
        report[label] = {"exit": code, "status": counts}
        clean(failures, label, code, text)
        if not failures.check(bool(counts), f"{label}: the client reached the map and reported"):
            continue
        status = counts[0]
        if pure:
            failures.check(status["locked"] == 1 and status["classified"] > 0, f"{label}: classification works on a pure server", status)
            failures.check(status["packedMaps"] == 0 and status["aoMaps"] == 0 and status["fileRules"] == 0,
                           f"{label}: no loose or foreign map and no loose rules file is read", status)
        else:
            failures.check(status["locked"] == 0 and status["packedMaps"] > 5 and status["fileRules"] == 1,
                           f"{label}: the same files count where the server allows them", status)


def stock_diffuse_stems(basepath: Path, proc: str) -> list[str]:
    """Diffuse maps of the plainest stock materials the map uses, without their _d ending."""
    names: set[str] = set()
    materials: dict[str, str] = {}
    for pack in sorted((basepath / "q4base").glob("*.pk4")):
        with zipfile.ZipFile(pack) as archive:
            for entry in archive.namelist():
                if entry.lower() == proc:
                    names = set(re.findall(r'"([^"\n]+/[^"\n]+)"', archive.read(entry).decode("latin1")))
                elif entry.lower().endswith(".mtr"):
                    text = re.sub(r"//[^\n]*", "", archive.read(entry).decode("latin1"))
                    for match in re.finditer(r"^\s*(?:material\s+)?((?:textures|models)/[^\s{]+)\s*\{", text, re.I | re.M):
                        depth, end = 1, match.end()
                        while end < len(text) and depth:
                            depth += (text[end] == "{") - (text[end] == "}")
                            end += 1
                        found = re.search(r"diffusemap\s+((?:textures|models)/[\w/-]+?)(?:_d)?(?:\.tga)?\s*$",
                                          text[match.end():end - 1], re.I | re.M)
                        if found:
                            materials[match[1].lower()] = found[1]
    return sorted({materials[name.lower()] for name in names if name.lower() in materials})


def main() -> int:
    suffix = ".exe" if os.name == "nt" else ""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, default=ROOT / f".install/openQ4-client_x64{suffix}")
    parser.add_argument("--dedicated", type=Path, help="default: beside --binary")
    parser.add_argument("--baseline-binary", type=Path, help="client of an unmodified build, for the off case")
    parser.add_argument("--basepath", help="retail Quake 4 folder; default: the engine's own discovery")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/renderer-auto-pbr")
    parser.add_argument("--api", choices=("gl", "vk", "both"), default="both")
    parser.add_argument("--case", action="append", choices=CASES + ON_REQUEST, help="repeatable; default: all but " + ", ".join(ON_REQUEST))
    parser.add_argument("--width", type=int, default=1280)
    parser.add_argument("--height", type=int, default=720)
    parser.add_argument("--port", type=int, default=28710)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--timed", action="append", choices=TIMED, help="map of the timing case, repeatable; default: all")
    parser.add_argument("--rounds", type=int, default=3, help="rounds of off, on, on, off in the timing case")
    parser.add_argument("--leg", type=int, default=2500, help="milliseconds each leg of the timing case is measured")
    args = parser.parse_args()
    if np is None:
        parser.error("NumPy and Pillow are required")
    if not args.binary.is_file():
        parser.error(f"no client at {args.binary}")
    args.apis = ("gl", "vk") if args.api == "both" else (args.api,)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    failures = Failures()
    report: dict = {"binary": str(args.binary), "sha256": digest(args.binary)}
    for case in args.case or CASES:
        started = time.monotonic()
        report[case] = {}
        globals()[f"case_{case}"](args, out, failures, report[case])
        report[case]["seconds"] = round(time.monotonic() - started, 1)
        report["failures"] = list(failures)
        write(out / f"report-{args.api}-{'-'.join(args.case or ['all'])}.json", json.dumps(report, indent=1))
    print(f"renderer_auto_pbr: {'ok' if not failures else f'{len(failures)} failed'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
