#!/usr/bin/env python3
"""REN-16 live validation: occlusion culling on OpenGL and Vulkan.

Enters stock maps hidden and muted with an isolated save path under .tmp/ and
runs one case per launch:

  parity    Frozen views with culling off, on in every combination of its
            stages, and off again. Every picture has to equal the first one.
  sweep     A frozen world and a camera that jumps or turns in every frame,
            faster than any player. Every frame shown is recorded, and has to
            equal the frame that the same path gives with culling off.
  live      A running world: at intervals one tic is drawn with culling as it
            stands after many frames, and again without it. With --bots, the
            outlines of team mates show through walls.
  rollback  Culling off, in this build and in --baseline, before and after it was
            on. The pictures have to be the same bytes.
  lifetime  vid_restart, a change of the window size and a change of map with
            culling on.
  timing    OFF-ON-ON-OFF legs per mode in the map's first view, or in each
            --view, with the time of every frame, the GPU's frame time and the
            drift between the OFF legs.
  phases    Vulkan only: the GPU time of the depth passes of frozen views, by
            timestamp, without culling and with each stage.

Two scenes add something to a stock map. q4dm1_camera stands before a screen
that shows a camera in another room, where most of what is culled is out of the
camera's sight; q4dm1_characters has a monster in every room. They hold one
pose in parity and sweep, and move between the pictures of live.

  python tools/tests/renderer_occlusion_culling.py --case parity --api vulkan --map mcc_1

Exit status 0 means that everything asked for ran and passed.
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
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]

# map: (console map name, views as x y z pitch yaw roll)
SCENES = {
    "airdefense1": ("game/airdefense1", ["10324 -6964 420 12 0 0", "10200 -6800 40 0 170 0", "9400 -6700 72 0 90 0"]),
    "convoy1": ("game/convoy1", ["-20115 56796 700 12 0 0", "-20115 56796 300 0 315 0", "-9544 30672 -120 0 20 0"]),
    "mcc_1": ("game/mcc_1", ["848 -592 130 0 45 0", "848 -592 130 0 180 0", "848 -592 130 0 270 0"]),
    "hub2": ("game/hub2", ["3568 -5780 -296 0 0 0", "2688 -6024 1170 0 90 0", "4344 -3296 -240 0 200 0"]),
    "q4dm1": ("mp/q4dm1", ["-4480 5440 70 0 270 0", "-3216 3760 260 0 90 0", "-4128 3480 480 0 90 0",
                             # hidden lights around lamps in plain view
                             "-4600 5524 94 -9 317 0", "-3136 3704 284 0 164 0", "-3100 3673 260 0 78 0"]),
    "q4dm1_camera": ("mp/q4dm1", ["-3216 3760 260 0 90 0", "-3216 3760 260 0 180 0"]),
    "m01_stranarus_trench1": ("game/m01_stranarus_trench1", ["-3584 -2700 -100 0 90 0", "-1288 -2368 -110 0 180 0", "-2196 -2300 -150 0 200 0"]),
}

SCENES["q4dm1_characters"] = SCENES["q4dm1"]

# Where the cameras of q4dm1_camera look from: many rooms lie behind the walls.
CAMERAS = ((-4600, 5524, 94, -9, 317), (-3100, 3673, 260, 0, 78))
CAMERA_MATERIAL = "textures/openq4/occlusion/camera"
CAMERA_MODEL = "models/openq4/occlusion/screen.ase"

# Places for monsters all over q4dm1: where its players start.
CHARACTERS = ("-4480 5392 0", "-4216 5184 456", "-3624 6000 72", "-3776 4096 0", "-4576 4000 0", "-4096 4480 256", "-4768 4240 192", "-3560 4016 192",
              "-3760 6288 256", "-4472 6032 320", "-3200 6224 456", "-3184 5808 456", "-3904 5656 0", "-4128 4352 0", "-3336 3760 192", "-4768 6624 256")
CHARACTER_CLASSES = ("monster_strogg_marine", "monster_grunt", "monster_gunner", "monster_strogg_marine_mgun")

STAGES = {
    "both": {"r_occlusionSoftware": 1, "r_occlusionGpuDriven": 1, "r_occlusionTwoPhase": 1},
    "software": {"r_occlusionSoftware": 1, "r_occlusionGpuDriven": 0, "r_occlusionTwoPhase": 1},
    "gpu": {"r_occlusionSoftware": 0, "r_occlusionGpuDriven": 1, "r_occlusionTwoPhase": 1},
    "gpu1": {"r_occlusionSoftware": 0, "r_occlusionGpuDriven": 1, "r_occlusionTwoPhase": 0},
}

# An entity keeps the shadow it had for up to a thousand frames after it became
# small and distant. The front end alone runs through them in a second.
EXPIRE = ["r_skipBackEnd 1", "wait 1050", "r_skipBackEnd 0"]

FAILURE_TOKENS = (
    "VUID-", "Validation Error", "Validation Warning", "SYNC-HAZARD", "GL_INVALID_", "GL_OUT_OF_MEMORY", "Unknown command", "ERROR:",
    "FATAL", "shader compile", "program link", "failed to resume", "screenshot: bad dimensions",
)


def camera_screens() -> list[str]:
    """A screen of 144 units in front of each view of q4dm1_camera, and the camera that it shows."""
    lines = []
    for i, view in enumerate(SCENES["q4dm1_camera"][1]):
        x, y, z, _, yaw, _ = map(float, view.split())
        ahead = math.radians(yaw)
        cx, cy, cz, pitch, turn = CAMERAS[i]
        p, t = math.radians(pitch), math.radians(turn)
        axis = (math.cos(p) * math.cos(t), math.cos(p) * math.sin(t), -math.sin(p), -math.sin(t), math.cos(t), 0.0,
                math.sin(p) * math.cos(t), math.sin(p) * math.sin(t), math.cos(p))
        lines += [f'spawn func_cameraview name occ_camera{i} origin "{cx} {cy} {cz}" rotation "{" ".join(f"{v:.6f}" for v in axis)}"',
                  # the screen faces -y at an angle of 0
                  f'spawn func_static name occ_screen{i} model "{CAMERA_MODEL}" shader "{CAMERA_MATERIAL}{i}" '
                  f'origin "{x + 100 * math.cos(ahead):.1f} {y + 100 * math.sin(ahead):.1f} {z}" angle {(yaw - 90) % 360 or 360:.0f} solid 0 cameraTarget occ_camera{i}']
    return lines


def write_camera_files(game_dir: Path) -> None:
    sys.path.insert(0, str(ROOT / "tools/validation"))
    from generate_pbr_validation_map import backface_plane_ase
    # an image of its own for each screen, one texel for about one pixel
    materials = "".join(f"{CAMERA_MATERIAL}{i}\n{{\n\tnoshadows\n\tdiscrete\n\t{{\n\t\tremoteRenderMap 512 512\n\t\tscale 1, -1\n\t}}\n}}\n"
                        for i in range(len(CAMERAS)))
    model = backface_plane_ase().replace("textures/openq4/pbr_lab/neutral", f"{CAMERA_MATERIAL}0")
    for name, content in (("materials/openq4_occlusion.mtr", materials), (CAMERA_MODEL, model)):
        path = game_dir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def characters() -> list[str]:
    return [f'spawn {CHARACTER_CLASSES[i % len(CHARACTER_CLASSES)]} name occ_character{i} origin "{place}" angle {i * 67 % 360 or 360}'
            for i, place in enumerate(CHARACTERS)]


def launch(opts, name: str, scene: str, lines: list[str], cvars: dict[str, object], binary: Path | None = None,
           configs: dict[str, list[str]] | None = None, saves: list[Path] | None = None) -> tuple[Path, str, list[str]]:
    save = (opts.output / name).resolve()
    game_dir = save / ("q4xbase" if scene.startswith("m0") else "baseoq4")
    # nothing of an earlier run may stand in for what this one fails to write
    if save.exists():
        shutil.rmtree(save)
    (game_dir / "logs").mkdir(parents=True)
    if scene == "q4dm1_camera":
        write_camera_files(game_dir)
    for path in saves or []:
        (game_dir / "savegames").mkdir(exist_ok=True)
        shutil.copy2(path, game_dir / "savegames")
    for config, content in (configs or {}).items():
        (game_dir / config).write_text("\n".join(content) + "\n", encoding="utf-8")
    (game_dir / "ren16.cfg").write_text("\n".join(lines + ["quit"]) + "\n", encoding="utf-8")
    exe = (binary or opts.binary).resolve()
    width, height = opts.size
    settings: dict[str, object] = {
        "fs_savepath": save, "fs_devpath": save, "logFile": 2, "logFileName": "logs/ren16.log",
        "r_renderApi": opts.api, "r_hiddenWindow": 1, "r_fullscreen": 0, "r_fullscreenDesktop": 0, "r_borderless": 0,
        "r_borderlessDefaultMigrated": 1, "r_mode": -1, "r_customWidth": width, "r_customHeight": height,
        "r_windowWidth": width, "r_windowHeight": height, "r_multiSamples": opts.msaa, "r_temporalAA": 0,
        "r_swapInterval": 0, "r_screenFraction": 100, "com_maxfps": 0, "com_hiddenWindowCap": 0,
        "in_mouse": 0, "in_joystick": 0, "in_nograb": 1, "s_noSound": 1, "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": 1,
        "com_skipLoadingContinue": 1, "com_allowConsole": 1, "g_autoSkipCinematics": 1, "g_autoScreenshot": 0,
        "sv_cheats": 1, "ui_retained": 1, "si_pure": 0, "r_useShadowMap": int(opts.shadow_maps), "r_shadowMapCSM": int(opts.shadow_maps),
        "r_shadowMapPointLights": int(opts.shadow_maps), "r_occlusionCulling": 0,
        # Left to itself, a slow machine picks a preset without shadows or
        # effects. What is set here takes precedence over the preset.
        "com_performancePreset": opts.preset,
        "r_rendererFroxelVolumetrics": int(opts.haze > 0), "r_volumetricMaxLights": opts.haze,
        "g_autoExecAfterMapLoadDelayMs": 0, "g_autoExecAfterMapLoad": "ren16.cfg",
        # An earthquake moves the view also while the clock stands still.
        "g_screenShake": 0,
    }
    if opts.bots:
        settings |= {"developer": 1, "net_allowCheats": 1, "si_maxPlayers": opts.bots + 1, "si_minPlayers": 2, "si_warmup": 0,
                     "si_useReady": 0, "si_timeLimit": 0, "si_fragLimit": 999, "bot_enable": 1, "bot_minPlayers": 0}
    if scene.startswith("m0"):
        settings["fs_game"] = "q4xbase"
        if opts.awakening_root:
            settings["fs_awakeningpath"] = opts.awakening_root
    if opts.basepath:
        settings["fs_basepath"] = opts.basepath
    settings.update(cvars)
    for item in opts.set:
        key, value = item.split("=", 1)
        settings[key] = value
    command = [str(exe)]
    for key, value in settings.items():
        command += ["+set", key, str(value)]
    map_name = SCENES[scene][0]
    if opts.multiplayer:
        command += ["+set", "si_gameType", "Team DM" if opts.bots else "DM", "+set", "ui_autoJoin", "1", "+set", "net_serverDedicated", "0", "+spawnServer", map_name]
    else:
        command += ["+set", "si_gameType", "singleplayer", "+map", map_name]
    (save / "command.json").write_text(json.dumps(command, indent=1), encoding="utf-8")
    failures = []
    started = time.monotonic()
    with (save / "stdout.txt").open("w") as out:
        process = subprocess.Popen(command, cwd=exe.parent, stdout=out, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: int | str = process.wait(timeout=opts.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = "timeout"
    if code != 0:
        failures.append(f"{name}: exit {code}")
    log_path = game_dir / "logs" / "ren16.log"
    log = re.sub(r"\^[0-9:]", "", log_path.read_text(errors="replace")) if log_path.exists() else ""
    if not log:
        failures.append(f"{name}: no log")
    if "Invalid config size" in log:
        failures.append(f"{name}: the console refused a configuration")
    if str(settings.get("r_vkValidation", 0)) == "1" and opts.api == "vulkan" and "Vulkan: validation enabled" not in log:
        failures.append(f"{name}: the validation layer did not load")
    for line in log.splitlines():
        if any(token in line for token in FAILURE_TOKENS):
            failures.append(f"{name}: {line.strip()[:200]}")
    print(f"  {name}: exit {code}, {time.monotonic() - started:.0f} s", flush=True)
    return game_dir, log, failures[:20]


def furnish(scene: str) -> list[str]:
    """What a scene adds to its map."""
    if scene == "q4dm1_camera":
        return camera_screens() + ["wait 30"]
    # they land and start to breathe
    return characters() + ["wait 120"] if scene == "q4dm1_characters" else []


def prepare(opts, scene: str = "") -> list[str]:
    lines = ["wait 60", "god", "notarget", "noclip", "g_showHud 0", "ui_showGun 0", "wait 30"] + furnish(scene)
    return lines + ([] if opts.multiplayer else ["g_stopTime 1", "wait 5"])


def views_of(opts, scene: str) -> list[str]:
    return opts.view or SCENES[scene][1]


def select(stage: str, mode: int) -> list[str]:
    return [f"{key} {value}" for key, value in STAGES[stage].items()] + [f"r_occlusionCulling {mode}"]


def shot(name: str) -> str:
    return f"screenshot screenshots/{name}.tga"


def blank(path: Path) -> bool:
    import numpy as np
    from PIL import Image
    return float(np.asarray(Image.open(path).convert("RGB")).std()) < 2.0


def compare(game_dir: Path, reference: str, other: str) -> str | None:
    """None when both pictures are the same bytes, otherwise what differs."""
    a, b = (game_dir / "screenshots" / f"{n}.tga" for n in (reference, other))
    if not a.exists() or not b.exists():
        return f"{other}: picture missing"
    if blank(a):
        return f"{reference}: shows nothing"
    if hashlib.sha256(a.read_bytes()).digest() == hashlib.sha256(b.read_bytes()).digest():
        return None
    import numpy as np
    from PIL import Image
    pa, pb = (np.asarray(Image.open(p).convert("RGB"), dtype=np.int16) for p in (a, b))
    if pa.shape != pb.shape:
        return f"{other}: size {pb.shape} instead of {pa.shape}"
    delta = np.abs(pa - pb).max(axis=2)
    ys, xs = np.nonzero(delta)
    return f"{other} differs from {reference}: {len(xs)} pixels, at most {delta.max()}, x {xs.min()}-{xs.max()} y {ys.min()}-{ys.max()}"


def outlined(game_dir: Path, name: str) -> int:
    """Pixels in the colour that case_live() gives the outlines of team mates."""
    import numpy as np
    from PIL import Image
    path = game_dir / "screenshots" / f"{name}.tga"
    if not path.exists():
        return 0
    r, g, b = np.moveaxis(np.asarray(Image.open(path).convert("RGB"), dtype=np.int16), 2, 0)
    return int(((r - g > 80) & (b - g > 80)).sum())


STATUS_RE = re.compile(r"views=(\d+) small=(\d+) resting=(\d+) special=(\d+) avgCpu=([\d.]+) us maxCpu=([\d.]+) us.*?\n"
                       r"\s*entities=(\d+)/(\d+) culled, lights=(\d+)/(\d+) culled, worldSurfs=(\d+)/(\d+) culled", re.S)
MORE_RE = re.compile(r"animated=(\d+) culled, subviews=(\d+) with (\d+) objects culled")
GPU_RE = re.compile(r"depth\(cmds=(\d+) cands=(\d+) frustum=(\d+) p1Pass=(\d+) p1Occ=(\d+) p2Rescue=(\d+) p2Conf=(\d+)\)")


def counted(log: str, label: str) -> tuple[int, int, int]:
    """Animated entities culled, subviews, and objects culled in them, at an OCC marker."""
    found = MORE_RE.search(re.split(rf"OCC_STATUS {label}\b", log)[-1].partition("OCC_STATUS ")[0])
    return (int(found[1]), int(found[2]), int(found[3])) if found else (0, 0, 0)


def statuses(log: str) -> list[str]:
    """One short line per rendererOcclusionStatus that follows an OCC marker."""
    out = []
    for part in log.split("OCC_STATUS ")[1:]:
        label = part.split(None, 1)[0]
        text = [label]
        sw, gpu, more = STATUS_RE.search(part), GPU_RE.search(part), MORE_RE.search(part)
        governor = re.search(r"governor (\w+) \(cost ([\d.]+) us, saving ([\d.]+) us\)", part)
        if sw:
            views = max(int(sw[1]), 1)
            text.append(f"views {sw[1]} small {sw[2]} rest {sw[3]} special {sw[4]}, cpu {sw[5]} us (max {sw[6]}), "
                        f"per view: entities {int(sw[7]) / views:.1f}, lights {int(sw[9]) / views:.1f}, surfaces {int(sw[11]) / views:.1f}, "
                        f"asked {(int(sw[8]) + int(sw[10]) + int(sw[12])) / views:.1f}")
        if more and int(more[1]):
            text.append(f"animated {int(more[1]) / max(int(sw[1]), 1):.1f}")
        if more and int(more[2]):
            text.append(f"subviews {more[2]}, {int(more[3]) / int(more[2]):.1f} culled in each")
        if governor:
            text.append(f"{governor[1]} {governor[2]}/{governor[3]} us")
        if gpu and int(gpu[2]):
            text.append(f"gpu depth of {gpu[2]}: frustum {gpu[3]}, occluded {gpu[7]}, rescued {gpu[6]}")
        out.append(" | ".join(text))
    return out


def status(label: str) -> list[str]:
    return [f"echo OCC_STATUS {label}", "rendererOcclusionStatus reset"]


def case_parity(opts, scene: str) -> list[str]:
    lines = prepare(opts, scene)
    pairs = []
    for v, view in enumerate(views_of(opts, scene)):
        lines += [f"setviewpos {view}", "r_occlusionCulling 0"] + EXPIRE + ["wait 20", shot(f"v{v}_off")]
        for stage, mode in [(s, 2) for s in opts.stages] + [("both", 1)]:
            name = f"v{v}_{stage}_m{mode}"
            lines += select(stage, mode) + EXPIRE + ["wait 40", "rendererOcclusionStatus reset", "wait 20"] + status(name) + [shot(name)]
            pairs.append((f"v{v}_off", name))
        lines += ["r_occlusionCulling 0"] + EXPIRE + ["wait 20", shot(f"v{v}_off2")]
        pairs.append((f"v{v}_off", f"v{v}_off2"))
    game_dir, log, failures = launch(opts, f"parity-{opts.api}-{scene}", scene, lines, checks(opts))
    for line in statuses(log):
        print("    " + line)
    for stage in opts.stages:
        text = "\n".join(part for part in log.split("OCC_STATUS ")[1:] if f"_{stage}_m2" in part.split(None, 1)[0])
        if STAGES[stage]["r_occlusionSoftware"] and not re.search(r"views=[1-9]\d* small=", text):
            failures.append(f"{stage}: the software stage never ran")
        if STAGES[stage]["r_occlusionGpuDriven"] and not re.search(r"cands=[1-9]", text):
            failures.append(f"{stage}: the GPU stage never ran")
    if scene == "q4dm1_camera":
        for v in range(len(views_of(opts, scene))):
            for stage in opts.stages:
                if STAGES[stage]["r_occlusionSoftware"] and not counted(log, f"v{v}_{stage}_m2")[2]:
                    failures.append(f"v{v} {stage}: nothing was culled in the camera's view")
    return failures + [d for d in (compare(game_dir, a, b) for a, b in pairs) if d]


def checks(opts) -> dict[str, object]:
    return {"r_vkValidation": 1, "r_ignoreGLErrors": 0} if opts.validate else {"r_ignoreGLErrors": 0}


def sweep_path(views: list[str], steps: int) -> list[str]:
    path = []
    for view in views:
        x, y, z, pitch, yaw, _ = map(float, view.split())
        for i in range(steps):
            # turns of 37 to 143 degrees and jumps of up to 120 units
            turn = yaw + (i * 37 if i % 3 else i * 143)
            side = (-1) ** i * (i % 4) * 40
            path.append(f"{x + side:.1f} {y - side * 0.7:.1f} {z + (i % 3) * 12:.1f} {pitch + (i % 5 - 2) * 9:.1f} {turn % 360:.1f} 0")
        # and one fast turn of 12 degrees a frame while moving sideways
        for i in range(30):
            path.append(f"{x + i * 4:.1f} {y - i * 3:.1f} {z:.1f} {pitch:.1f} {(yaw + i * 12) % 360:.1f} 0")
    return path


def recorded_frames(path: Path) -> list[bytes]:
    """The pictures of a Motion JPEG AVI, in their order."""
    data = path.read_bytes() if path.exists() else b""
    frames: list[bytes] = []

    def walk(at: int, end: int) -> None:
        while at + 8 <= end:
            tag, size = data[at:at + 4], int.from_bytes(data[at + 4:at + 8], "little")
            if tag in (b"RIFF", b"LIST"):
                walk(at + 12, min(at + 8 + size, end))
            elif tag == b"00dc":
                frames.append(data[at + 8:at + 8 + size])
            at += 8 + size + (size & 1)

    walk(0, len(data))
    return frames


def case_sweep(opts, scene: str) -> list[str]:
    path = sweep_path(views_of(opts, scene), opts.steps)
    lines = prepare(opts, scene)
    runs = [("off", ["r_occlusionCulling 0"]), ("off2", ["r_occlusionCulling 0"]), ("m2", select("both", 2)), ("m1", select("both", 1)),
            ("gpu", select("gpu", 2)), ("software", select("software", 2))]
    # The first recording of a session starts its codec and its clock, and the
    # first visit to a place loads what is seen there; its pictures are not
    # compared. The console takes no configuration of more than 64 KB, so each
    # stretch of the path has one of its own.
    stretches = [path[i:i + 100] for i in range(0, len(path), 100)]
    configs = {f"path{i}.cfg": [part for pose in stretch for part in (f"setviewpos {pose}", "wait 1")] for i, stretch in enumerate(stretches)}
    for name, commands in [("first", ["r_occlusionCulling 0"])] + runs:
        # A recording at a fixed rate runs one tic for each picture and keeps
        # every picture that is shown, so also the first after each jump.
        lines += commands + [f"setviewpos {path[-1]}", "wait 60", "rendererOcclusionStatus reset", f"recordVideo {name}", "wait 4"]
        lines += [f"exec {config}" for config in configs]
        lines += ["wait 4", "stopVideo"] + status(name) + ["waitMsec 1500"]
    cvars = checks(opts) | {"fs_videoPath": "savepath", "com_videoFormat": "avi", "com_videoEncoder": "builtin", "com_videoQuality": 100, "com_videoAudio": 0,
                            "com_videoFPS": 60, "com_videoTiming": "fixed", "com_videoHeight": 0,
                            # the notice of a saved film would show in the next one
                            "ui_retained": 0,
                            # how long a distant entity keeps its shadow depends on the number of the frame
                            "r_lod_shadows": 0}
    game_dir, log, failures = launch(opts, f"sweep-{opts.api}-{scene}", scene, lines, cvars, configs=configs)
    for line in statuses(log):
        print("    " + line)
    if scene == "q4dm1_characters" and not counted(log, "m2")[0]:
        failures.append(f"sweep-{opts.api}-{scene}: no character was ever culled")
    films = {name: recorded_frames(game_dir / "videos" / f"{name}.avi") for name, _ in runs}
    off = films["off"]
    moves = sum(a != b for a, b in zip(off, off[1:]))
    print(f"    {len(off)} frames in a row, {moves} of them with a new picture")
    if moves < len(path) * 0.9:
        failures.append(f"sweep-{opts.api}-{scene}: {len(path)} poses gave {moves} new pictures")
    for name, _ in runs[1:]:
        if len(films[name]) != len(off):
            failures.append(f"{name}: {len(films[name])} frames instead of {len(off)}")
        bad = [k for k, (a, b) in enumerate(zip(off, films[name])) if a != b]
        if bad:
            for k in bad[:3]:
                (game_dir / f"{name}_{k:03d}_off.jpg").write_bytes(off[k])
                (game_dir / f"{name}_{k:03d}_on.jpg").write_bytes(films[name][k])
            failures.append(f"{name}: {len(bad)} of {len(off)} frames differ from those without culling, first {bad[:8]}")
    return failures


def case_live(opts, scene: str) -> list[str]:
    lines = ["wait 60"]
    if opts.bots:
        # A player sees the outline of every team mate through the walls. The
        # command line has no room for these.
        lines += ["cl_player_outline_team 1", "cl_player_outline_width 6", 'cl_player_visibility_team_color "1 0 1"',
                  "cl_player_outline_distance_fade 0", "r_playerOutlineOccludedAlpha 1", "g_showPlayerVisibilityEffects 1"]
        lines += ["addbot"] * opts.bots + ["waitMsec 5000"]
    lines += ["god", "notarget", "noclip", "g_showHud 0", "ui_showGun 0"] + furnish(scene)
    # Every picture is a frame of its own, drawn at its own time. Stopping the
    # clock for the length of the commands that take them holds the camera and
    # everything that moves on the tic; multiplayer has no such stop, so there
    # nothing is drawn between tics, and a tic lasts ten times as long.
    hold, release = (["timescale 0.1"], ["timescale 1"]) if opts.multiplayer else (["g_stopTime 1"], ["g_stopTime 0"])
    if opts.multiplayer:
        lines.append("g_presentationInterpolation 0")
    names = []
    for v, view in enumerate(views_of(opts, scene)):
        lines += [f"setviewpos {view}"] + select("both", 2)
        lines += ["wait 30", "rendererOcclusionStatus reset", f"benchmarkViewSweep 720 {opts.steps * 250}"]
        for i in range(opts.steps):
            name = f"v{v}_{i:03d}"
            on, off = [shot(name + "_on"), "r_occlusionCulling 0"], [shot(name + "_off")]
            # Without a stop of the clock the picture with culling has to lie
            # between the two that show whether time went on.
            # With it, a lamp that flickers can still be one frame late in the
            # first picture, with or without culling: the second takes its place.
            order = ["r_occlusionCulling 0"] + off + ["r_occlusionCulling 2"] + on if opts.multiplayer else on[:1] + on + off
            if opts.bots:
                # last, so that it stands for the background of all of them
                order += ["r_skipPlayerVisibilityEffects 1", shot(name + "_plain"), "r_skipPlayerVisibilityEffects 0"]
            lines += ["wait 17"] + hold + order + [shot(name + "_off2"), "r_occlusionCulling 2"] + release
            names.append(name)
        lines += status(f"v{v}")
    game_dir, log, failures = launch(opts, f"live-{opts.api}-{scene}", scene, lines, checks(opts))
    for line in statuses(log):
        print("    " + line)
    if opts.bots:
        # Players never hold still for three pictures, but an outline that is
        # drawn before and after a picture is in it as well.
        rings = [[outlined(game_dir, f"{name}_{which}") - outlined(game_dir, name + "_plain") for which in ("off", "on", "off2")] for name in names]
        shown = [(name, ring) for name, ring in zip(names, rings) if min(ring[0], ring[2]) > 100]
        print(f"    {len(shown)} of {len(names)} triples show an outline, pixels off/on/off: " + " ".join("/".join(map(str, ring)) for _, ring in shown))
        if len(shown) < 4:
            failures.append(f"live-{opts.api}-{scene}: too few outlines were in view")
        return failures + [f"{name}: an outline of {ring[0]} pixels is {ring[1]} with culling" for name, ring in shown if ring[1] * 2 < min(ring[0], ring[2])]
    if scene == "q4dm1_characters" and not any(counted(log, f"v{v}")[0] for v in range(len(views_of(opts, scene)))):
        failures.append(f"live-{opts.api}-{scene}: no character was ever culled")
    # Two pictures without culling that differ show that time went on between
    # them: such a triple says nothing about culling, so it is counted apart.
    held = [name for name in names if not compare(game_dir, name + "_off", name + "_off2")]
    print(f"    {len(held)} of {len(names)} triples show one moment")
    if len(held) * 2 < len(names):
        failures.append(f"live-{opts.api}-{scene}: only {len(held)} of {len(names)} triples show one moment")
    return failures + [d for d in (compare(game_dir, name + "_off", name + "_on") for name in held) if d]


def case_rollback(opts, scene: str) -> list[str]:
    if opts.baseline is None:
        return ["rollback needs --baseline"]
    title = f"rollback-{opts.api}-{scene}"
    # Two launches never stop the clock at the same tic: a "wait" also ends with
    # any window event. So all load one save, with the clock stopped from the
    # start, and draw the same moment.
    game_dir, _, failures = launch(opts, title + "-save", scene, prepare(opts) + ["saveGame ren16", "wait 30"],
                                   {"r_ignoreGLErrors": 0}, opts.baseline)
    saves = sorted((game_dir / "savegames").glob("ren16.*"))
    if failures or not any(path.suffix == ".save" for path in saves):
        return failures + [f"{title}: no save to compare with"]
    # The save holds what prepare() switches: once more would undo it.
    lines = ['g_autoExecAfterMapLoad ""', "loadGame ren16", "g_showHud 0", "ui_showGun 0", "wait 90"]
    names = []
    for v, view in enumerate(views_of(opts, scene)):
        lines += [f"setviewpos {view}", "r_occlusionCulling 0", "wait 20", shot(f"v{v}_never")]
        lines += select("both", 2) + ["wait 40", "r_occlusionCulling 0", "wait 4", shot(f"v{v}_after")]
        names += [f"v{v}_never", f"v{v}_after"]

    def pictures(label: str, binary: Path) -> dict[str, str]:
        game_dir, _, bad = launch(opts, f"{title}-{label}", scene, lines, {"r_ignoreGLErrors": 0, "g_stopTime": 1}, binary, saves=saves)
        failures.extend(bad)
        hashes = {}
        for name in names:
            path = game_dir / "screenshots" / f"{name}.tga"
            if not path.exists() or blank(path):
                failures.append(f"{label} {name}: picture missing or empty")
            hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest() if path.exists() else f"missing {label}"
        return hashes

    # Both builds sort entities by the address of their model, which differs
    # between launches and can change how glows that overlap are rounded: one
    # view of hub2 has four pictures. So the baseline runs until it has shown
    # each picture, twelve times at most. A picture still has to be the bytes of
    # one that the baseline drew.
    candidate = pictures("candidate", opts.binary)
    baseline: list[dict[str, str]] = []
    while len(baseline) < 12 and not all(any(run[name] == candidate[name] for run in baseline) for name in names):
        baseline.append(pictures(f"baseline{len(baseline) + 1}", opts.baseline))
    for name in names:
        drawn = [run[name] for run in baseline]
        same = candidate[name] in drawn
        print(f"    {name}: {candidate[name][:16]} {'same' if same else 'DIFFERENT'}, baseline drew {len(set(drawn))} in {len(drawn)} launches")
        if not same:
            failures.append(f"{name} differs from the baseline")
        if candidate[name] != candidate[name.replace("after", "never")]:
            failures.append(f"{name} differs from the picture before culling was on")
    return failures


def case_lifetime(opts, scene: str) -> list[str]:
    view = views_of(opts, scene)[0]
    other = "mcc_1" if scene != "mcc_1" else "airdefense1"
    lines = prepare(opts) + [f"setviewpos {view}"] + select("both", 2) + ["wait 30"]
    pairs = []

    def pair(name: str) -> None:
        nonlocal lines
        lines += ["wait 30"] + status(name) + [shot(name + "_on"), "r_occlusionCulling 0", "wait 3", shot(name + "_off"), "r_occlusionCulling 2"]
        pairs.append((name + "_off", name + "_on"))

    pair("start")
    lines += ["vid_restart", "wait 30"]
    pair("vid_restart")
    lines += ["r_customWidth 800", "r_customHeight 600", "r_windowWidth 800", "r_windowHeight 600", "vid_restart", "wait 30"]
    pair("resized")
    # Not by g_autoExecAfterMapLoad: the old map can still draw a frame after it
    # is set, and the script would run there.
    lines += ['g_autoExecAfterMapLoad ""', "g_stopTime 0", f"map {SCENES[other][0]}"] + prepare(opts) + [f"setviewpos {SCENES[other][1][0]}"]
    pair("map")
    game_dir, log, failures = launch(opts, f"lifetime-{opts.api}-{scene}", scene, lines, checks(opts))
    if f"maps/{SCENES[other][0]}" not in log.split("OCC_STATUS resized")[-1]:
        failures.append(f"lifetime-{opts.api}-{scene}: the second map was not loaded")
    for line in statuses(log):
        print("    " + line)
    return failures + [d for d in (compare(game_dir, a, b) for a, b in pairs) if d]


def frame_times(path: Path) -> list[float]:
    with path.open(newline="") as f:
        return [float(row["totalMs"]) for row in csv.DictReader(f)][2:]


def percentile(values: list[float], p: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(p * len(ordered)))]


def case_timing(opts, scene: str) -> list[str]:
    failures: list[str] = []
    lines = ["wait 60", "god", "notarget", "noclip", "g_showHud 0", "ui_showGun 0"]
    if not opts.sweep_camera and not opts.multiplayer:
        lines += ["wait 30", "g_stopTime 1"]
    views = opts.view or SCENES[scene][1][:1]
    legs = []
    for v, stage, mode in [(v, *timed) for v in range(len(views)) for timed in opts.timed]:
        lines += [f"setviewpos {views[v]}", "waitMsec 1500"] if (stage, mode) == opts.timed[0] else []
        for i, on in enumerate((False, True, True, False) * opts.rounds):
            name = f"v{v}_{stage}{mode}_{i}_{'on' if on else 'off'}"
            legs.append((f"v{v} {stage} mode {mode}", i, on, name))
            lines += select(stage, mode if on else 0) + ["r_rendererMetrics 0", f"waitMsec {opts.settle}", "r_rendererMetrics 1", "rendererOcclusionStatus reset"]
            if opts.sweep_camera:
                lines.append(f"benchmarkViewSweep 360 {opts.leg}")
            lines += [f"profileFrameWork 60000 diagnostics/{name}.csv", f"waitMsec {opts.leg}", "profileFrameWork 0"]
            lines += [f"echo OCC_LEG {name}", "rendererBenchmarkCapture"] + (status(name) if on else [])
    cvars = {"r_vkValidation": 0, "r_rendererGpuTimers": 1, "r_rendererMetrics": 0}
    w, h = opts.size
    game_dir, log, failures = launch(opts, f"timing-{opts.api}-{scene}-{w}x{h}", scene, lines, cvars)
    results: dict[str, dict[bool, list[tuple[float, float, float]]]] = {}
    for group, i, on, name in legs:
        path = game_dir / "diagnostics" / f"{name}.csv"
        if not path.exists():
            failures.append(f"{name}: no trace")
            continue
        times = frame_times(path)
        gpu = re.search(rf"OCC_LEG {name}\b.*?gpuP50Us=(-?\d+)", log, re.S)
        cpu = re.search(rf"OCC_LEG {name}\b.*?cpuP50Us=(\d+)", log, re.S)
        results.setdefault(group, {True: [], False: []})[on].append(
            (statistics.median(times), statistics.fmean(times), percentile(times, 0.99), int(gpu[1]) / 1000 if gpu else -1.0,
             int(cpu[1]) / 1000 if cpu else -1.0, len(times)))
    for group, legs_of in results.items():
        off, on = legs_of[False], legs_of[True]
        if not off or not on:
            continue
        row = []
        for k, what in enumerate(("median", "mean", "p99", "gpu", "cpu")):
            a, b = statistics.fmean(x[k] for x in off), statistics.fmean(x[k] for x in on)
            row.append(f"{what} {a:.3f} -> {b:.3f} ms ({(b - a) / a * 100:+.2f}%)")
        drift = (max(x[0] for x in off) - min(x[0] for x in off)) / statistics.fmean(x[0] for x in off) * 100
        drift_gpu = (max(x[3] for x in off) - min(x[3] for x in off)) / statistics.fmean(x[3] for x in off) * 100
        print(f"    {opts.api} {scene} {w}x{h} {group}: " + ", ".join(row) + f", drift {drift:.2f}% (gpu {drift_gpu:.2f}%), frames {[x[5] for x in off + on]}")
        print("      medians off " + " ".join(f"{x[0]:.3f}" for x in off) + " on " + " ".join(f"{x[0]:.3f}" for x in on))
        if opts.rounds > 1:
            # A burst of other work on the machine spoils a round or two, not the median of all.
            for k, what in ((1, "mean"), (2, "p99")):
                gains, idle = [], []
                for i in range(0, min(len(off), len(on)) - 1, 2):
                    base = (off[i][k] + off[i + 1][k]) / 2
                    gains.append(((on[i][k] + on[i + 1][k]) / 2 / base - 1) * 100)
                    idle.append((off[i + 1][k] - off[i][k]) / base * 100)
                print(f"      {what} per round: median {statistics.median(gains):+.1f}% (" + " ".join(f"{x:+.1f}" for x in gains)
                      + "), second off leg against the first: " + " ".join(f"{x:+.1f}" for x in idle))
    for line in statuses(log):
        print("    " + line)
    return failures


def case_phases(opts, scene: str) -> list[str]:
    lines = prepare(opts)
    names = []
    for v, view in enumerate(views_of(opts, scene)):
        lines += [f"setviewpos {view}"]
        for stage, mode in [("both", 0), *opts.timed]:
            name = f"v{v}_{stage}{mode}"
            names.append(name)
            lines += select(stage, mode) + ["wait 60", "rendererOcclusionStatus reset", f"echo OCC_PHASE {name}", "r_vkGpuPhaseProfile 240", "wait 260"]
            lines += status(name) if mode else []
    lines.append("echo OCC_PHASE end")
    w, h = opts.size
    game_dir, log, failures = launch(opts, f"phases-{opts.api}-{scene}-{w}x{h}", scene, lines, {"r_vkValidation": 0})
    for name in names:
        part = re.search(rf"OCC_PHASE {name}\s*\n(.*?)OCC_PHASE ", log, re.S)
        found = dict(re.findall(r"GPU phase=(\w+) samples=[1-9]\d* mean_us=([\d.]+)", part[1])) if part else {}
        if not found:
            failures.append(f"{name}: no phases")
        trace = " ".join(f"{key} {float(value):.1f}" for key, value in found.items() if key.startswith("occlusion") or key in ("worldDepth", "worldView"))
        print(f"    {scene} {w}x{h} {name}: {trace}")
    for line in statuses(log):
        print("    " + line)
    return failures


CASES = {"phases": case_phases, "parity": case_parity, "sweep": case_sweep, "live": case_live, "rollback": case_rollback, "lifetime": case_lifetime, "timing": case_timing}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--case", choices=CASES, default="parity")
    parser.add_argument("--api", choices=("gl", "vulkan"), default="vulkan")
    parser.add_argument("--map", nargs="+", choices=SCENES, default=["mcc_1"])
    parser.add_argument("--view", action="append", default=[], help="x y z pitch yaw roll, instead of the map's own views")
    parser.add_argument("--size", default="960x540", type=lambda s: tuple(map(int, s.split("x"))))
    parser.add_argument("--binary", type=Path, default=ROOT / ".install/openQ4-client_x64.exe")
    parser.add_argument("--baseline", type=Path, help="client of an unchanged build, for the rollback case")
    parser.add_argument("--basepath", help="Quake 4 installation, when the client cannot find it")
    parser.add_argument("--awakening-root", help="installation with the q4xbase campaign")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/ren16-occlusion")
    parser.add_argument("--stages", nargs="+", choices=STAGES, default=list(STAGES))
    parser.add_argument("--timed", nargs="+", default=["both:1", "both:2"], help="stage:mode pairs of the timing case")
    parser.add_argument("--steps", type=int, default=12)
    parser.add_argument("--rounds", type=int, default=1)
    parser.add_argument("--settle", type=int, default=1200, help="milliseconds before a timed leg")
    parser.add_argument("--leg", type=int, default=2500, help="milliseconds of a timed leg")
    parser.add_argument("--sweep-camera", action="store_true", help="turn the camera and let the world run while timing")
    parser.add_argument("--multiplayer", action="store_true", help="start a listen server, in which time cannot be frozen")
    parser.add_argument("--bots", type=int, default=0, help="players of two teams to add, with --multiplayer")
    parser.add_argument("--shadow-maps", action="store_true")
    parser.add_argument("--preset", default="enhanced", help="performance preset whose shadows and effects are drawn")
    parser.add_argument("--haze", type=int, default=0, metavar="LIGHTS", help="volumetric haze of at most so many lights")
    parser.add_argument("--no-validation", dest="validate", action="store_false")
    parser.add_argument("--msaa", type=int, default=0)
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--timeout", type=int, default=300)
    opts = parser.parse_args()
    opts.output = opts.output.resolve()
    opts.timed = [(s.split(":")[0], int(s.split(":")[1])) for s in opts.timed]
    furnished = {"q4dm1_camera", "q4dm1_characters"} & set(opts.map)
    if furnished and opts.case not in ("parity", "sweep", "live"):
        parser.error(f"--case {opts.case} would run {', '.join(sorted(furnished))} without what it adds to q4dm1; use parity, sweep or live")

    failures = []
    for scene in opts.map:
        print(f"{opts.case} {opts.api} {scene}", flush=True)
        failures += CASES[opts.case](opts, scene)
    for failure in failures:
        print("FAIL " + failure)
    print(f"renderer_occlusion_culling {opts.case} {opts.api}: {'FAILED' if failures else 'ok'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
