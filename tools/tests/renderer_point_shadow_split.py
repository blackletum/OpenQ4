#!/usr/bin/env python3
"""REN-20 / REN-21: two-cube point shadows and per-face cube refreshes, live.

Runs the staged client on stock maps with isolated settings, a hidden window
and engine screenshots; no input is synthesized. Cases:

  split     r_shadowMapPointSplit 0/1 and tiers 0-2 against a fresh render of
            every caster, with a door, a character, a projectile and a
            noSelfShadow crate moving through one lamp's cube, in every point
            filter mode, layered and not, with hardware compare off, and under
            each condition that must fall back to the composed copy.
  faces     r_shadowMapPointFaceCache against fresh six-face renders as static
            casters arrive, cross faces, leave one and are removed.
  lifetime  both options across resize, vid_restart, a map change and, on
            Vulkan, each render-thread mode, and switched every frame while
            static casters come and go.
  baseline  defaults against another runtime (--baseline), byte for byte.
  timing    GPU cost of the copy and of the split, and of six faces and of the
            dirty ones, A-B-A in one session. Needs a quiet machine.

--modern draws the OpenGL split case through the modern lit path, whose
receivers test for equal depth: a split receiver with another vertex transform
may lose surfaces there, on a driver that rounds the two differently. (An RTX
4060 does not, so there the case shows only that the path works.)

The movers wear a perforated material with r_shadowMapStaticCutouts 0, which
keeps a caster live while the simulation is frozen: a paused pose can then be
drawn by each path in turn and the images compared.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
MAP = "airdefense2"
VIEW = "-1000 1568 84 0 -90 0"
STILL_VIEW = "-940 1510 100 12 178 0"
LAMP = "168"  # 'lights/round' in the airdefense2 corridor, cube centre (-1000 1504 136)
LIVE = "textures/terminal/square_hole"
PBR = "materials/openq4/pbr_test/procedural_packed"
CRATE = "models/mapobjects/strogg/crates/crate1_small.lwo"
DOOR = "models/mapobjects/strogg/doors/generic/prison/door_{}.lwo"
FAILURES = ("VUID-", "Validation Error", "GL_INVALID_", "GL error", "glGetError", "Unknown command",
            "result=render-fail", "result=mask-fail", "required shadow resource unavailable",
            "shader compile", "program link", "self-test failed", "self-test FAILED",
            "Couldn't load", "screenshot: bad dimensions", "ERROR:")
REPORT = re.compile(
    r"(?:SM|Vulkan shadow) point cubes: split=(\d) tier=(\d) faceCache=(\d) splitPasses=(\d+) moverFaces=(\d+) "
    r"staticCopies=(\d+) declined=(\S+) faceRefreshes=(\d+) facesRendered=(\d+) facesKept=(\d+)")
MODERN = {name: 1 for name in ("r_rendererModernExecutor", "r_rendererModernSubmit", "r_rendererModernOpaque",
                              "r_rendererModernDeferred", "r_rendererForwardPlus", "r_rendererModernVisible")}
# It leaves the view to ARB2 while the map's baked light needs a stage it cannot sample.
MODERN["r_useLightGrid"] = 0
MODERN_MAPPED = re.compile(r"Modern classic lighting: ready=1 executed=1 .* shadowMapped=[1-9]")
# --basepath and --timeout, for a machine without an installed game or a GPU
HOST: dict = {"basepath": None, "timeout": 0}
FIELDS = ("split", "tier", "faceCache", "splitPasses", "moverFaces", "staticCopies", "declined",
          "faceRefreshes", "facesRendered", "facesKept")


def pbr_fixture() -> dict[str, bytes]:
    """A material authored for PBR, which no stock one is, by its path in a save."""
    path = ROOT / "tools" / "validation" / "generate_pbr_fixture.py"
    spec = importlib.util.spec_from_file_location("generate_pbr_fixture", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    assert module.MATERIAL_NAME == PBR
    paths = module.fixture_paths(Path("."))
    return {paths[name].as_posix(): payload for name, payload in module.fixture_payloads(64).items()}


def run_client(binary: Path, api: str, save: Path, lines: list[str], *, cvars: dict | None = None,
               validation: int = 1, size: tuple[int, int] = (960, 540), timeout: int = 240,
               map_name: str = MAP, later_maps: tuple[list[str], ...] = ()) -> tuple[int | str, str]:
    if save.exists():
        shutil.rmtree(save)
    game = save / "baseoq4"
    game.mkdir(parents=True)
    (game / "pointsplit.cfg").write_text("\n".join(lines) + "\n", encoding="utf-8")
    for path, payload in pbr_fixture().items():
        (save / path).parent.mkdir(parents=True, exist_ok=True)
        (save / path).write_bytes(payload)
    for number, commands in enumerate(later_maps, 2):
        (game / f"pointsplit{number}.cfg").write_text("\n".join(commands) + "\n", encoding="utf-8")
    values = {
        "fs_savepath": save, "fs_devpath": save, "fs_game": "baseoq4", "logFile": 2,
        "logFileName": "logs/pointsplit.log", "developer": 1, "com_allowConsole": 1,
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": 1,
        "com_skipLoadingContinue": 1, "com_loadingContinueAutoAdvance": 1, "g_autoSkipCinematics": 1,
        "g_autoExecAfterMapLoad": "pointsplit.cfg", "g_autoExecAfterMapLoadDelayMs": 500,
        "r_renderApi": api, "r_vkValidation": validation, "r_ignoreGLErrors": 0, "r_hiddenWindow": 1,
        "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0, "r_borderlessDefaultMigrated": 1,
        "r_mode": -1, "r_customWidth": size[0], "r_customHeight": size[1],
        "r_windowWidth": size[0], "r_windowHeight": size[1], "r_multiSamples": 0, "r_temporalAA": 0,
        "r_swapInterval": 0, "com_maxfps": 120, "in_mouse": 0, "in_nograb": 1, "s_noSound": 1,
        "s_constantAmplitude": 1, "sv_cheats": 1, "ui_retained": 1, "ui_autoJoin": 0,
        "r_shadows": 1, "r_useShadowMap": 1, "r_shadowMapPointLights": 1, "r_shadowMapStaticCache": 1, "r_shadowMapPointSize": 512,
        "r_shadowMapReport": 1, "r_shadowMapReportInterval": 1, "r_rendererGpuTimers": 1,
    }
    values.update(cvars or {})
    if HOST["basepath"]:
        values["fs_basepath"] = HOST["basepath"]
    args = [str(binary)]
    for name, value in values.items():
        args += ["+set", name, str(value)]
    args += ["+devmap", f"game/{map_name}"]
    with (save / "stdout.txt").open("w") as out:
        process = subprocess.Popen(args, cwd=str(binary.parent), stdout=out, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: int | str = process.wait(timeout=HOST["timeout"] or timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = "timeout"
    log = save / "baseoq4" / "logs" / "pointsplit.log"
    text = re.sub(r"\^\d", "", log.read_text(errors="replace")) if log.is_file() else ""
    return code, text


def log_problems(code: int | str, text: str) -> list[str]:
    problems = [] if code == 0 else [f"exit code {code}"]
    return problems + [line.strip()[:200] for line in text.splitlines() if any(t in line for t in FAILURES)][:6]


def reports(text: str) -> list[dict]:
    rows = []
    for match in REPORT.finditer(text):
        rows.append({name: value if name == "declined" else int(value)
                     for name, value in zip(FIELDS, match.groups())})
    return rows


def between(text: str, label: str) -> str:
    # echo ends its line with a space
    match = re.search(rf"PSPLIT_BEGIN_{label} *\n(.*?)PSPLIT_END_{label} *\n", text, re.S)
    return match.group(1) if match else ""


def section(text: str, label: str) -> list[dict]:
    """The reports between a capture's settings taking effect and its image."""
    return reports(between(text, label))


def image(save: Path, label: str):
    from PIL import Image
    return Image.open(save / "baseoq4" / "screenshots" / f"{label}.tga").convert("RGB")


def digest(save: Path, label: str) -> str:
    path = save / "baseoq4" / "screenshots" / f"{label}.tga"
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else f"missing {label}"


def difference(a, b, visible: int = 8) -> dict:
    from PIL import ImageChops, ImageStat
    delta = ImageChops.difference(a, b)
    r, g, b_ = delta.split()
    peak = ImageChops.lighter(ImageChops.lighter(r, g), b_)
    counts = peak.histogram()
    total = a.width * a.height
    return {"mae": round(sum(ImageStat.Stat(delta).mean) / 3, 5),
            "changed": round(1 - counts[0] / total, 6),
            "visible": round(sum(counts[visible:]) / total, 6),
            "max": max(i for i, n in enumerate(counts) if n)}


class Script:
    def __init__(self) -> None:
        self.lines = ["god", "notarget", "ui_showGun 0", "g_showHud 0", "noclip", "wait 20",
                      f"setviewpos {VIEW}", "g_renderFastNoPost 1", "g_renderFastNoPostDirect 1",
                      "com_fixedTic 1", "testFlashlight 0",
                      # the first-run preset may turn these on; the cases set what they need
                      "r_rendererFroxelVolumetrics 0", "r_shadowMapAdaptiveResolution 0",
                      "r_shadowMapTranslucentMoments 0", "r_shadowMapPointFilterMode 0",
                      "r_shadowMapPointFilterTaps 5"]
        self.labels: list[str] = []

    def add(self, *lines: str) -> None:
        self.lines += lines

    def capture(self, label: str, *settings: str, settle: int = 12) -> None:
        self.add(*settings, "wait 3", f"echo PSPLIT_BEGIN_{label}", f"wait {settle}",
                 f"echo PSPLIT_END_{label}", f"screenshot screenshots/{label}.tga", "wait 3")
        self.labels.append(label)

    def finish(self) -> list[str]:
        return self.lines + ["wait 5", "quit"]


def mover_scene(script: Script) -> None:
    live = f"shader {LIVE}"
    script.add("r_shadowMapStaticCutouts 0", f"r_singleLight {LAMP}", "g_stopTime 0")
    for side, movedir in (("left", 0), ("right", 180)):
        script.add(f"spawn func_door name split_door_{side} model {DOOR.format(side)} "
                   f'origin "-1000 1380 32" angle 90 movedir {movedir} team split_door wait -1 no_touch 1 '
                   f"time 1 lip 0 {live}")
    script.add(f'spawn char_marine name split_marine origin "-960 1440 33" angle 200 {live}',
               f'spawn projectile_rocket name split_rocket origin "-1040 1440 90" angle 30 {live}',
               # its own surface must stay out of its own shadow, not out of others'
               f'spawn func_static name split_self model {CRATE} origin "-1040 1470 33" noselfshadows 1 {live}',
               # and casters of the resident cube under the movers' shadows
               f'spawn func_static name split_static0 model {CRATE} origin "-940 1420 33"',
               f'spawn func_static name split_static1 model {CRATE} origin "-1060 1400 33"',
               # and a native PBR receiver among them
               f'spawn func_static name split_pbr model {CRATE} origin "-1000 1425 33" shader {PBR}',
               "wait 90", "g_stopTime 1", "waitMsec 700")


SPLIT = "r_shadowMapPointSplit"
TIER = "r_shadowMapPointSplitTier"
AUTOMATIC = "r_pbrInferFromLegacyMaterials"
# Every kernel of the point filter: mode and taps. The split receiver on OpenGL
# is a program of its own for each.
FILTERS = (("single", 0, 1), ("fixed", 0, 5), ("grid", 0, 9), ("poisson", 1, 9), ("thirteen", 1, 13), ("vogel", 2, 9))


def filter_command(mode: int, taps: int) -> str:
    return f"r_shadowMapPointFilterMode {mode}; r_shadowMapPointFilterTaps {taps}"


FILTER_RESET = "r_shadowMapPointFilterMode 0; r_shadowMapPointFilterTaps 5"
# Settings that need every caster in the one cube, and the reason each reports.
FALLBACKS = (("debugview", "r_shadowMapDebugMode 1", "r_shadowMapDebugMode 0", "debugView"),
             ("compare", "r_shadowMapPointDepthCompare 0", "r_shadowMapPointDepthCompare 1", "noDepthCompare"),
             ("composeoff", "r_shadowMapPointCompose 0", "r_shadowMapPointCompose 1", None))


def split_script(vulkan: bool, modern: bool = False) -> Script:
    script = Script()
    mover_scene(script)

    def pose(name: str, full: bool) -> None:
        script.capture(f"{name}_fresh", "r_shadowMapStaticCache 0", f"{SPLIT} 0", f"{TIER} 0")
        script.capture(f"{name}_fresh_again")
        script.capture(f"{name}_compose", "r_shadowMapStaticCache 1", settle=20)
        # the counters are reported while either option is on
        script.add("r_shadowMapPointFaceCache 1", "wait 10", f"echo PSPLIT_BEGIN_{name}_copies", "wait 10",
                   f"echo PSPLIT_END_{name}_copies", "r_shadowMapPointFaceCache 0")
        script.capture(f"{name}_split", f"{SPLIT} 1")
        if modern:
            script.add(f"echo PSPLIT_BEGIN_{name}_modern", "gfxInfo", f"echo PSPLIT_END_{name}_modern")
        for tier in (1, 2):
            script.capture(f"{name}_tier{tier}", f"{TIER} {tier}")
        script.capture(f"{name}_off", f"{SPLIT} 0", f"{TIER} 0")
        script.capture(f"{name}_unshadowed", "r_shadows 0")
        script.add("r_shadows 1", "wait 10")
        if not full:
            return
        for mode, *kernel in FILTERS:
            script.capture(f"{name}_{mode}_compose", filter_command(*kernel), f"{SPLIT} 0")
            script.capture(f"{name}_{mode}_split", f"{SPLIT} 1")
            script.capture(f"{name}_{mode}_tier1", f"{TIER} 1")
            script.add(f"{TIER} 0")
        script.add(FILTER_RESET)
        script.capture(f"{name}_classic", "r_pbrMaterials 0", f"{SPLIT} 1")
        script.capture(f"{name}_unlayered", "r_pbrMaterials 1", "r_shadowMapPointLayered 0", f"{SPLIT} 1")
        script.capture(f"{name}_adaptive", "r_shadowMapPointLayered 1", "r_shadowMapAdaptiveResolution 1", settle=30)
        script.capture(f"{name}_adaptive_compose", f"{SPLIT} 0")
        script.add("r_shadowMapAdaptiveResolution 0", "wait 20")
        # The split PBR receiver exists by now, built without the automatic
        # material's code: the switch has to have it built again.
        script.capture(f"{name}_automatic", f"{AUTOMATIC} 1", f"{SPLIT} 1", settle=40)
        script.capture(f"{name}_automatic_compose", f"{SPLIT} 0")
        script.add(f"{AUTOMATIC} 0", "wait 40")
        for label, on, off, _ in FALLBACKS:
            script.capture(f"{name}_{label}_compose", on, f"{SPLIT} 0", settle=20)
            script.capture(f"{name}_{label}_split", f"{SPLIT} 1")
            script.add(off, "wait 5")
        # The volumetric march reads the cubes too, and scatters nothing else.
        script.add("r_rendererModernQuality 1", "r_rendererFroxelVolumetrics 1", "r_volumetricDebug 1", f"{SPLIT} 0")
        script.capture(f"{name}_volumetric_compose", settle=20)
        script.capture(f"{name}_volumetric_split", f"{SPLIT} 1")
        script.capture(f"{name}_volumetric_tier1", f"{TIER} 1")
        script.capture(f"{name}_volumetric_unshadowed", f"{TIER} 0", "r_volumetricDebug 2")
        script.add("r_volumetricDebug 0", "r_rendererFroxelVolumetrics 0", "wait 5")
        if vulkan:
            script.capture(f"{name}_clustered_compose", "r_vkClusteredForwardPlus 2", f"{SPLIT} 0", settle=20)
            script.capture(f"{name}_clustered_split", f"{SPLIT} 1")
            script.add("r_vkClusteredForwardPlus 0", "wait 5")
        script.add(f"{SPLIT} 0")

    pose("closed", True)
    script.add("g_stopTime 0", "testDoor split_door_left open", "wait 24", "g_stopTime 1", "wait 5")
    pose("opening", False)
    script.add("g_stopTime 0", "wait 80", "g_stopTime 1", "wait 5")
    pose("open", False)
    script.add("remove split_marine", "remove split_rocket", "g_stopTime 0", "wait 5", "g_stopTime 1")
    pose("removed", False)
    return script


# Half a level of eight-bit colour averaged over the frame hides nothing a
# player could see; a shadow in the wrong place moves the mean by far more.
def judge_pair(problems: list[str], metrics: dict, name: str, a, b, mae: float, visible: float) -> None:
    metrics[name] = difference(a, b)
    if metrics[name]["mae"] > mae or metrics[name]["visible"] > visible:
        problems.append(f"{name}: {metrics[name]}")


def case_split(binary: Path, api: str, out: Path, modern: bool = False) -> dict:
    vulkan = api == "vulkan"
    script = split_script(vulkan, modern)
    save = out / f"{api}{'-modern' if modern else ''}-split"
    code, text = run_client(binary, api, save, script.finish(), cvars=MODERN if modern else None, timeout=420)
    problems, metrics, counters = log_problems(code, text), {}, {}
    missing = [label for label in script.labels if digest(save, label).startswith("missing")]
    if missing:
        return {"problems": problems + [f"missing captures: {missing[:8]}"], "save": str(save)}

    def last(label: str) -> dict:
        rows = section(text, label)
        counters[label] = rows[-1] if rows else {}
        return counters[label]

    for pose in ("closed", "opening", "open", "removed"):
        fresh = image(save, f"{pose}_fresh")
        if difference(fresh, image(save, f"{pose}_unshadowed"))["mae"] < 0.05:
            problems.append(f"{pose}: the lamp shows no shadow to compare")
        judge_pair(problems, metrics, f"{pose}: fresh repeat", fresh, image(save, f"{pose}_fresh_again"), 0.0, 0.0)
        judge_pair(problems, metrics, f"{pose}: compose/fresh", image(save, f"{pose}_compose"), fresh, 0.02, 0.0005)
        judge_pair(problems, metrics, f"{pose}: split/fresh", image(save, f"{pose}_split"), fresh, 0.02, 0.0005)
        if modern and not MODERN_MAPPED.search(between(text, f"{pose}_modern")):
            problems.append(f"{pose}: the modern lit path did not draw the lamp")
        for tier in (1, 2):
            # softer by design, by as much as the frozen pose has shadow edges
            judge_pair(problems, metrics, f"{pose}: tier{tier}/fresh", image(save, f"{pose}_tier{tier}"), fresh,
                       0.15 * tier, 0.01 * tier)
        if digest(save, f"{pose}_off") != digest(save, f"{pose}_compose"):
            problems.append(f"{pose}: turning the split off again did not restore the composed image")
        for tier, label in enumerate((f"{pose}_split", f"{pose}_tier1", f"{pose}_tier2")):
            row = last(label)
            if not row or row["splitPasses"] < 1 or row["staticCopies"] or row["tier"] != tier:
                problems.append(f"{label}: {row or 'no report'}")
        row = last(f"{pose}_copies")
        if not row or row["splitPasses"] or not row["staticCopies"]:
            problems.append(f"{pose}: expected the composed path to copy the static cube: {row or 'no report'}")
    for mode, *_ in FILTERS:
        base = image(save, f"closed_{mode}_compose")
        judge_pair(problems, metrics, f"{mode}: split/compose", image(save, f"closed_{mode}_split"), base, 0.02, 0.0005)
        judge_pair(problems, metrics, f"{mode}: tier1/compose", image(save, f"closed_{mode}_tier1"), base, 0.12, 0.01)
        if last(f"closed_{mode}_split").get("splitPasses", 0) < 1:
            problems.append(f"{mode}: the split was not used")
    # the crate stands in the lamp's light, so its material shows in the image
    if difference(image(save, "closed_classic"), image(save, "closed_split"))["changed"] < 0.001:
        problems.append("no native PBR receiver was drawn")
    if digest(save, "closed_unlayered") != digest(save, "closed_split"):
        problems.append(f"layered and per-face movers differ: "
                        f"{difference(image(save, 'closed_unlayered'), image(save, 'closed_split'))}")
    judge_pair(problems, metrics, "adaptive: split/compose", image(save, "closed_adaptive"),
               image(save, "closed_adaptive_compose"), 0.02, 0.0005)
    if last("closed_adaptive").get("splitPasses", 0) < 1:
        problems.append("adaptive resolution stopped the split")
    judge_pair(problems, metrics, "automatic PBR: split/compose", image(save, "closed_automatic"),
               image(save, "closed_automatic_compose"), 0.02, 0.0005)
    if difference(image(save, "closed_automatic_compose"), image(save, "closed_adaptive_compose"))["changed"] < 0.01:
        problems.append("no automatic PBR receiver was drawn")
    if last("closed_automatic").get("splitPasses", 0) < 1:
        problems.append("automatic PBR stopped the split")
    base = image(save, "closed_volumetric_compose")
    if difference(base, image(save, "closed_volumetric_unshadowed"))["mae"] < 0.02:
        problems.append("volumetric: no shadow shows in the scattering")
    judge_pair(problems, metrics, "volumetric: split/compose", image(save, "closed_volumetric_split"), base, 0.02, 0.0005)
    judge_pair(problems, metrics, "volumetric: tier1/compose", image(save, "closed_volumetric_tier1"), base, 0.12, 0.01)
    if last("closed_volumetric_split").get("splitPasses", 0) < 1:
        problems.append("volumetric lighting stopped the split")
    fallbacks = [(label, reason) for label, _, _, reason in FALLBACKS] + ([("clustered", "clustered")] if vulkan else [])
    for label, reason in fallbacks:
        row = last(f"closed_{label}_split")
        if not row or row["splitPasses"]:
            problems.append(f"{label}: expected the composed copy, got {row or 'no report'}")
        elif reason and f"{reason}:" not in row["declined"]:
            problems.append(f"{label}: declined={row['declined']}, expected {reason}")
        if digest(save, f"closed_{label}_split") != digest(save, f"closed_{label}_compose"):
            problems.append(f"{label}: the image changed with the option")
    return {"problems": problems, "metrics": metrics, "counters": counters, "save": str(save)}


def case_parity(out: Path) -> dict:
    """The split moves neither backend away from the other: their pictures of a
    pose differ by what they differed without it. Reads the split case's."""
    problems, metrics = [], {}
    for pose in ("closed", "opening", "open", "removed"):
        apart = [difference(image(out / "gl-split", f"{pose}_{path}"), image(out / "vulkan-split", f"{pose}_{path}"))
                 for path in ("compose", "split")]
        metrics[pose] = dict(zip(("compose", "split"), apart))
        if any(abs(apart[1][key] - apart[0][key]) > limit for key, limit in (("mae", 0.002), ("visible", 0.0002))):
            problems.append(f"{pose}: {metrics[pose]}")
    return {"problems": problems, "metrics": metrics}


def crate(name: str, where: str) -> str:
    return f'spawn func_static name {name} model {CRATE} origin "{where}"'


# Static casters about the lamp's centre (-1000 1504 136): each step changes
# the set. The view looks down -Y, so the first ones land where the camera sees
# them.
FACE_STEPS = (
    ("one", (crate("face_a", "-1000 1400 60"),)),
    ("low", (crate("face_low", "-1000 1470 33"),)),
    ("corner", (crate("face_b", "-1050 1454 90"),)),
    ("removed_corner", ("remove face_b",)),
    ("removed_one", ("remove face_a",)),
)
# The faces of one cube a step may draw again at once. The crate in the corner
# reaches three, and what the level itself moves near the lamp can change in the
# same frame. A crate on one side is drawn into one.
STEP_FACES = 4


def faces_script(split: bool) -> Script:
    script = Script()
    script.add(f"r_singleLight {LAMP}", "r_shadowMapPointFaceCache 1", f"{SPLIT} {int(split)}")
    if split:
        # a live caster in the lamp throughout: refreshes and movers together
        script.add("r_shadowMapStaticCutouts 0",
                   f'spawn char_marine name face_marine origin "-960 1420 33" angle 200 shader {LIVE}')
    script.add(f"spawn func_door name face_door model {DOOR.format('left')} origin \"-1000 1380 32\" angle 90 "
               "movedir 0 wait -1 no_touch 1 time 1 lip 0", "waitMsec 1500", "g_stopTime 1", "waitMsec 700", "wait 20")

    def settled(label: str, *change: str) -> None:
        # the live window first (250 ms), then the frame that refreshes the map
        # A spawned entity is presented by the game's next tics.
        script.add(f"echo PSPLIT_BEGIN_{label}_change", "g_stopTime 0", *change, "wait 8", "g_stopTime 1",
                   "waitMsec 700", "wait 10", f"echo PSPLIT_END_{label}_change")
        script.capture(f"{label}_cached")
        script.capture(f"{label}_whole", "r_shadowMapPointFaceCache 0")
        script.capture(f"{label}_fresh", "r_shadowMapStaticCache 0", f"{SPLIT} 0")
        script.add("r_shadowMapStaticCache 1", "r_shadowMapPointFaceCache 1", f"{SPLIT} {int(split)}", "wait 10")

    settled("start")
    for label, change in FACE_STEPS:
        settled(label, *change)
    move = lambda action: (f"testDoor face_door {action}", "wait 80")
    settled("door_open", *move("open"))
    settled("door_closed", *move("close"))
    # the same step with the option off: all six faces
    script.add("r_shadowMapPointFaceCache 0", "wait 5", "echo PSPLIT_BEGIN_off_change",
               "g_stopTime 0", crate("face_c", "-1000 1400 60"), "wait 8", "g_stopTime 1", "waitMsec 700", "wait 10", "echo PSPLIT_END_off_change")
    # everything the light itself changes with takes all six
    script.add("r_shadowMapPointFaceCache 1", "wait 10", "echo PSPLIT_BEGIN_resize_change", "r_shadowMapPointSize 256",
               "waitMsec 400", "wait 10", "echo PSPLIT_END_resize_change")
    script.capture("resize_cached")
    script.capture("resize_fresh", "r_shadowMapStaticCache 0", f"{SPLIT} 0")
    return script


def case_faces(binary: Path, api: str, out: Path, split: bool = False) -> dict:
    script = faces_script(split)
    save = out / f"{api}-{'combined' if split else 'faces'}"
    code, text = run_client(binary, api, save, script.finish(), timeout=300)
    problems, metrics, counters = log_problems(code, text), {}, {}
    missing = [label for label in script.labels if digest(save, label).startswith("missing")]
    if missing:
        return {"problems": problems + [f"missing captures: {missing[:8]}"], "save": str(save)}

    def total(label: str) -> dict:
        rows = section(text, f"{label}_change")
        counters[label] = {key: sum(row[key] for row in rows)
                           for key in ("faceRefreshes", "facesRendered", "facesKept", "staticCopies", "splitPasses")}
        # a view may draw the light's LOCAL and its GLOBAL cube
        counters[label]["perRefresh"] = [(row["facesRendered"], row["faceRefreshes"]) for row in rows
                                         if row["facesRendered"]]
        return counters[label]

    allowed = (0.02, 0.0005) if split else (0.0, 0.0)
    fewest = 6.0
    for label in ["start"] + [step[0] for step in FACE_STEPS] + ["door_open", "door_closed"]:
        fresh = image(save, f"{label}_fresh")
        judge_pair(problems, metrics, f"{label}: cached/fresh", image(save, f"{label}_cached"), fresh, *allowed)
        judge_pair(problems, metrics, f"{label}: cached/whole", image(save, f"{label}_cached"),
                   image(save, f"{label}_whole"), 0.0, 0.0)
        row = total(label)
        if label == "start":
            continue
        if not row["faceRefreshes"] or not row["facesKept"]:
            problems.append(f"{label}: no partial refresh: {row}")
        if any(faces > STEP_FACES * cubes for faces, cubes in row["perRefresh"]):
            problems.append(f"{label}: more than {STEP_FACES} faces of a cube at once: {row}")
        fewest = min([fewest] + [faces / cubes for faces, cubes in row["perRefresh"] if cubes])
        if split and (row["staticCopies"] or not row["splitPasses"]):
            problems.append(f"{label}: the split did not stay on: {row}")
    if fewest > 1:
        problems.append(f"no step drew a single face, the fewest were {fewest}")
    row = total("off")
    if row["faceRefreshes"] or row["facesKept"]:
        problems.append(f"option off still refreshed faces singly: {row}")
    row = total("resize")
    if row["faceRefreshes"] or row["facesKept"]:
        problems.append(f"a new size kept old faces: {row}")
    judge_pair(problems, metrics, "resize: cached/fresh", image(save, "resize_cached"), image(save, "resize_fresh"), *allowed)
    return {"problems": problems, "metrics": metrics, "counters": counters, "save": str(save)}


SWITCH_TURNS = 6


def switch_under_change(script: Script) -> None:
    """Every option switched each frame while a crate joins a cube, then the
    crate taken away. With a render thread the commands run while a frame is
    being recorded, so some frames see an option change halfway; a frame limit
    would let the recording finish first.

    The lamp hangs clear of the floor beside a live crate, and the crate that
    comes and goes stands between them: when it is gone, nothing else in the
    cube reaches that face, and depth left behind there would shadow the live
    crate for good."""
    blocker = crate("switch_blocker", "1262 2090 106")
    script.add("r_singleLight -1", "r_shadowMapStaticCutouts 0", "g_stopTime 0", "com_fixedTic 0",
               "com_maxfps 0", "com_hiddenWindowCap 0", "setviewpos 1230 2150 100 0 -39 0",
               'testPointLight 90 origin "1235 2090 120" _color "1 1 1"',
               crate("switch_receiver", "1318 2090 106") + f" shader {LIVE}", "waitMsec 1000")
    # the picture with the crate and without its shadow
    script.add(f"{blocker} noshadows 1", "waitMsec 700", "g_stopTime 1", "wait 5")
    script.capture("switch_unblocked")
    script.add("remove switch_blocker", "g_stopTime 0", "wait 5")
    for turn in range(SWITCH_TURNS):
        script.add("g_stopTime 0", blocker, "waitMsec 200")
        for step in range(120):
            script.add(f"r_shadowMapPointFaceCache {step % 2}")
            if turn % 3 == 2:
                # a smaller movers cube given up drops every resident cube
                script.add(f"{SPLIT} {step // 2 % 2}", f"{TIER} {step % 3}")
            script.add("wait 1")
        script.add("r_shadowMapPointFaceCache 1", f"{SPLIT} 0", f"{TIER} 0", "wait 5")
        if turn == 0:
            script.add("g_stopTime 1", "wait 5")
            script.capture("switch_blocked")
            script.add("g_stopTime 0")
        script.add("remove switch_blocker", "wait 5", "g_stopTime 1", "waitMsec 400")
        script.capture(f"switch{turn}")
        script.capture(f"switch{turn}_fresh", "r_shadowMapStaticCache 0")
        script.add("r_shadowMapStaticCache 1", "wait 5")
    script.add("com_fixedTic 1", "com_maxfps 120")


def case_lifetime(binary: Path, api: str, out: Path) -> dict:
    problems, counters, saves = [], {}, []
    for thread in ((0, 1, 2) if api == "vulkan" else (None,)):
        script = Script()
        script.add(f"{SPLIT} 1", "r_shadowMapPointFaceCache 1")
        mover_scene(script)
        script.capture("before")
        script.add("r_windowWidth 800", "r_windowHeight 600", "r_customWidth 800", "r_customHeight 600",
                   "vid_restart partial", "wait 30")
        script.capture("resized", settle=30)
        script.capture("resized_compose", f"{SPLIT} 0")
        script.add(f"{SPLIT} 1", "vid_restart", "wait 30")
        script.capture("restarted", settle=30)
        script.capture("restarted_compose", f"{SPLIT} 0")
        switch_under_change(script)
        # to another map and back: the lamp has its old index and origin, and
        # other casters
        script.add(f"{SPLIT} 1", "r_singleLight -1", "echo PSPLIT_MAPCHANGE",
                   "set g_autoExecAfterMapLoad pointsplit2.cfg", "devmap game/airdefense1")
        away = ["wait 60", "set g_autoExecAfterMapLoad pointsplit3.cfg", f"devmap game/{MAP}"]
        back = Script()
        mover_scene(back)
        back.add("remove split_static0", "g_stopTime 0", "wait 5", "g_stopTime 1", "waitMsec 700")
        back.capture("returned", settle=30)
        back.capture("returned_fresh", "r_shadowMapStaticCache 0", f"{SPLIT} 0")
        save = out / f"{api}-lifetime{'' if thread is None else thread}"
        code, text = run_client(binary, api, save, script.lines, later_maps=(away, back.finish()), timeout=300,
                                cvars={} if thread is None else {"r_vkRenderThread": thread})
        saves.append(str(save))
        name = "" if thread is None else f"r_vkRenderThread {thread}: "
        problems += [name + p for p in log_problems(code, text)]
        for label in ("before", "resized", "restarted", "returned"):
            rows = section(text, label)
            counters[f"{name}{label}"] = rows[-1] if rows else {}
            if not rows or not rows[-1]["splitPasses"] or rows[-1]["staticCopies"]:
                problems.append(f"{name}{label}: {rows[-1] if rows else 'no report'}")
        missing = [label for label in script.labels + back.labels if digest(save, label).startswith("missing")]
        if missing:
            problems.append(f"{name}missing captures: {missing}")
            continue
        for label, reference in (("resized", "resized_compose"), ("restarted", "restarted_compose"),
                                 *((f"switch{turn}", f"switch{turn}_fresh") for turn in range(SWITCH_TURNS)),
                                 ("returned", "returned_fresh")):
            judge_pair(problems, counters, f"{name}{label}/{reference}", image(save, label), image(save, reference),
                       0.02, 0.0005)
        blocked = difference(image(save, "switch_blocked"), image(save, "switch_unblocked"))
        if blocked["visible"] < 0.002:
            problems.append(f"{name}the crate's shadow does not show on the live one: {blocked}")
    return {"problems": problems, "counters": counters, "save": saves}


BASELINE_TURNS = 6


def case_baseline(binary: Path, api: str, out: Path, baseline: Path) -> dict:
    """The options' defaults draw what the other runtime draws, and what they
    drew before being turned on and off again.

    The lamp's pictures hold live and static casters that stand still, seen
    through a narrow view of the wall between the corridor's animated screen
    and its moving door: every launch of either runtime must draw the same
    bytes. The same view under every light of the map is not steady that way, a
    runtime alone draws one of a few pictures of it. Both runtimes are launched
    again until they have drawn the same one."""
    script = Script()
    script.add("r_shadowMapStaticCutouts 0", f"r_singleLight {LAMP}", f"setviewpos {STILL_VIEW}", "g_fov 40",
               crate("base_static0", "-1050 1480 33"), crate("base_static1", "-1050 1545 85"),
               crate("base_live0", "-1040 1530 33") + f" shader {LIVE}",
               crate("base_live1", "-1050 1490 90") + f" noselfshadows 1 shader {LIVE}",
               "wait 90", "g_stopTime 1", "waitMsec 700")
    for mode, *kernel in FILTERS:
        script.capture(f"point_{mode}", filter_command(*kernel))
    script.add(FILTER_RESET)
    script.capture("point_unshadowed", "r_shadows 0")
    script.add("r_shadows 1", "r_singleLight -1", "wait 20")
    script.capture("whole_view", settle=30)
    common = list(script.lines), list(script.labels)
    script.add(f"r_singleLight {LAMP}")
    script.capture("default_before")
    script.capture("on", f"{SPLIT} 1", f"{TIER} 2", "r_shadowMapPointFaceCache 1", settle=30)
    script.capture("default_after", f"{SPLIT} 0", f"{TIER} 0", "r_shadowMapPointFaceCache 0", settle=30)
    problems = []
    hashes = {label: {"default": [], "reference": []} for label in common[1]}
    for turn in range(BASELINE_TURNS):
        for name, exe in (("default", binary), ("reference", baseline)):
            run = script if turn == 0 and name == "default" else Script()
            if run is not script:
                run.lines, run.labels = list(common[0]), list(common[1])
            save = out / f"{api}-{name}{turn}"
            code, text = run_client(exe, api, save, run.finish())
            problems += [f"{save.name}: {p}" for p in log_problems(code, text)]
            for label in common[1]:
                hashes[label][name].append(digest(save, label))
        if turn and set(hashes["whole_view"]["default"]) & set(hashes["whole_view"]["reference"]):
            break
    first = out / f"{api}-default0"
    for label, drawn in hashes.items():
        both = drawn["default"] + drawn["reference"]
        if any(value.startswith("missing") for value in both):
            problems.append(f"{label}: missing capture")
        elif label == "whole_view":
            if not set(drawn["default"]) & set(drawn["reference"]):
                problems.append(f"{label}: no launch drew a picture of the reference runtime's, "
                                f"{difference(image(first, label), image(out / f'{api}-reference0', label))}")
        elif len(set(both)) > 1:
            problems.append(f"{label} is not the reference runtime's picture on every launch, "
                            f"{difference(image(first, label), image(out / f'{api}-reference0', label))}")
    if not problems and difference(image(first, "point_fixed"), image(first, "point_unshadowed"))["mae"] < 0.05:
        problems.append("the lamp shows no shadow to compare")
    live = [digest(first, "default_before"), digest(first, "default_after")]
    if live[0] != live[1] or live[0].startswith("missing"):
        problems.append("turning the options off again did not restore the image")
    return {"problems": problems, "hashes": hashes, "liveOnOff": live, "save": str(first)}


def timing_lamps(live: bool, apart: bool = False) -> list[str]:
    """Eight lamps in the open hall, each over a crate and, live, a mover.

    The wide lamps overlap, and each has the movers of its neighbours on every
    side: most receivers read both cubes. Apart, a lamp reaches its own mover."""
    radius, height = (100, 85) if apart else (260, 120)
    mover = (8, 6, 45) if apart else (45, 20, 60)
    lines = []
    for index in range(8):
        x, y = 1240 - 130 * (index % 4), 2090 - 170 * (index // 4)
        lines += [f'testPointLight {radius} origin "{x} {y} {height}" _color "0.25 0.22 0.18"',
                  crate(f"time_static{index}", f"{x - 40} {y} 20")]
        if live:
            lines.append(f'spawn func_static name time_live{index} model {CRATE} '
                         f'origin "{x + mover[0]} {y + mover[1]} {mover[2]}" shader {LIVE}')
    return lines


def gpu_samples(part: str, api: str, scope: str = "map") -> list[float]:
    pattern = (rf"SM timings: .*?gpuQuery\(.*?\b{scope}=([0-9.]+)/(\d+)" if api == "gl"
               else rf"Vulkan shadow timings: gpuQuery=[0-9.]+/\d+.*?\b{scope}=([0-9.]+)/(\d+)")
    return [float(ms) for ms, count in re.findall(pattern, part) if int(count)]


def median(values: list[float]) -> float | None:
    return round(statistics.median(values), 4) if values else None


TURNS = 8


def case_timing(binary: Path, api: str, out: Path) -> dict:
    """The cost of a view with live casters, in the maps and in the whole frame
    (receivers read two cubes where they read one), and of the refresh when a
    static caster joins or leaves each of eight lamps."""
    result = {"problems": [], "timing": {}}
    for name, live, apart in (("movers", True, False), ("apart", True, True), ("refresh", False, False)):
        script = Script()
        script.lines[6] = "setviewpos 1336 2200 68 0 225 0"
        script.add("r_shadowMapStaticCutouts 0", "g_stopTime 0", *timing_lamps(live, apart), "waitMsec 1500")
        if live:
            script.add("g_stopTime 1", "waitMsec 700")
            # the cubes and filters of the shadow presets that map point lights:
            # medium and high, then ultra
            phases = (("compose", filter_command(0, 9), f"{SPLIT} 0"), ("split", f"{SPLIT} 1"),
                      ("tier1", f"{TIER} 1"), ("tier2", f"{TIER} 2"), ("compose_again", f"{SPLIT} 0", f"{TIER} 0"),
                      ("ultra_compose", filter_command(1, 13), "r_shadowMapPointSize 1024"),
                      ("ultra_split", f"{SPLIT} 1"), ("ultra_compose_again", f"{SPLIT} 0"))
        else:
            phases = (("six", "r_shadowMapPointFaceCache 0"), ("dirty", "r_shadowMapPointFaceCache 1"),
                      ("six_again", "r_shadowMapPointFaceCache 0"))
        for phase, *settings in phases:
            if live:
                # the frame timing keeps 256 frames
                script.add(*settings, "wait 60", f"echo PSPLIT_BEGIN_{phase}", "wait 270", "rendererBenchmarkCapture",
                           f"echo PSPLIT_END_{phase}")
                continue
            script.add(*settings)
            for turn in range(TURNS):
                # The new crates are live at first and then settle into the
                # maps, and all eight lamps are drawn again in that one frame.
                # Taking them away does the same, unless the cubes from before
                # they came are still resident.
                script.add(f"echo PSPLIT_BEGIN_{phase}{turn}",
                           *(crate(f"turn{index}", f"{1240 - 130 * (index % 4) + 40} {2090 - 170 * (index // 4)} 20")
                             for index in range(8)), "waitMsec 700", "wait 5",
                           *(f"remove turn{index}" for index in range(8)), "waitMsec 200", "wait 5",
                           f"echo PSPLIT_END_{phase}{turn}")
        if live:
            script.capture("view_split", f"{SPLIT} 1")
            script.capture("view_compose", f"{SPLIT} 0")
        save = out / f"{api}-timing-{name}"
        code, text = run_client(binary, api, save, script.finish(), validation=0, size=(1280, 720),
                                cvars={"com_maxfps": 0, "com_hiddenWindowCap": 0, "r_rendererMetrics": 1 if live else 0,
                                       "r_ignoreGLErrors": 1})
        result["problems"] += [f"{name}: {p}" for p in log_problems(code, text)]
        if live:
            result["timing"][f"{name}/image"] = difference(image(save, "view_split"), image(save, "view_compose"))
        for phase, *_ in phases:
            key = f"{name}/{phase}"
            parts = [between(text, phase)] if live else [between(text, f"{phase}{turn}") for turn in range(TURNS)]
            rows = [row for part in parts for row in reports(part)]
            entry = {field: sum(row[field] for row in rows) for field in
                     ("staticCopies", "splitPasses", "faceRefreshes", "facesRendered", "facesKept")}
            if live:
                samples = gpu_samples(parts[0], api)
                frame = re.search(r"^OPENQ4_FRAME_TIMING_V1 .*?gpuAvailable=1 gpuSamples=(\d+) gpuP50Us=(\d+) gpuP95Us=(\d+)",
                                  parts[0], re.M)
                entry.update(samples=len(samples), medianMapMs=median(samples),
                             medianReuseMs=median(gpu_samples(parts[0], api, "reuse")),
                             frameGpuP50Ms=int(frame[2]) / 1000 if frame else None,
                             frameGpuP95Ms=int(frame[3]) / 1000 if frame else None)
                if frame is None:
                    result["problems"].append(f"{key}: no frame GPU time")
            else:
                turns = [gpu_samples(part, api) for part in parts]
                samples = [max(turn) - statistics.median(turn) for turn in turns if turn]
                entry.update(samples=len(samples), medianRefreshFrameMs=median(samples),
                             perTurnMs=[round(value, 3) for value in samples])
                if phase == "dirty" and not entry["faceRefreshes"]:
                    result["problems"].append(f"{key}: nothing was refreshed")
            result["timing"][key] = entry
            if not samples:
                result["problems"].append(f"{key}: no GPU samples")
    return result


CASES = ("split", "faces", "combined", "lifetime", "baseline", "timing")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, default=ROOT / ".install" / (
        "openQ4-client_x64.exe" if os.name == "nt" else "openQ4-client_x64"))
    parser.add_argument("--baseline", type=Path, help="Client of the runtime the defaults must match")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp" / "point_shadow_split")
    parser.add_argument("--api", nargs="+", choices=("gl", "vulkan"), default=["gl", "vulkan"])
    parser.add_argument("--case", nargs="+", choices=CASES, default=["split", "faces", "combined", "lifetime"])
    parser.add_argument("--basepath", type=Path, help="Installed Quake 4, where the client does not find it")
    parser.add_argument("--timeout", type=int, default=0, help="Seconds a launch may take, for software drivers")
    parser.add_argument("--modern", action="store_true", help="Draw the split case through OpenGL's modern lit path")
    args = parser.parse_args()
    if args.modern and (args.api != ["gl"] or args.case != ["split"]):
        parser.error("--modern goes with --api gl --case split")
    if "baseline" in args.case and args.baseline is None:
        parser.error("--case baseline needs --baseline")
    HOST.update(basepath=args.basepath, timeout=args.timeout)
    out = args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    binary = args.binary.resolve()
    failed = False
    for case in args.case:
        for api in [*args.api, "parity"] if case == "split" and len(set(args.api)) == 2 else args.api:
            if api == "parity":
                if failed:
                    continue
                result = case_parity(out)
            elif case == "split":
                result = case_split(binary, api, out, args.modern)
            elif case in ("faces", "combined"):
                result = case_faces(binary, api, out, split=case == "combined")
            elif case == "lifetime":
                result = case_lifetime(binary, api, out)
            elif case == "baseline":
                result = case_baseline(binary, api, out, args.baseline.resolve())
            else:
                result = case_timing(binary, api, out)
            failed |= bool(result["problems"])
            print(f"{'FAIL' if result['problems'] else 'PASS'} {api} {case}{' modern' if args.modern else ''}")
            for problem in result["problems"][:20]:
                print("  ", problem)
            for key, row in (result["metrics"] if api == "parity" else result.get("timing", {})).items():
                print("  ", key, json.dumps(row))
            sys.stdout.flush()
            (out / f"report-{api}{'-modern' if args.modern else ''}-{case}.json").write_text(json.dumps(result, indent=1), encoding="utf-8")
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
