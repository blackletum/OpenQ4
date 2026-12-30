#!/usr/bin/env python3
"""Live qualification of cinematic depth of field, one scene at a time (REN-13).

Each scene is one campaign cinematic: the map it plays on, the console commands
that start it the way the map does, and the camera frames to capture. A run
freezes the game on each of those frames and captures it with depth of field on,
with r_depthOfField 0 and with g_cinematicDof 0, and checks the camera, the
direction rule, the subject in focus, that both "off" pictures are identical,
and that neither the renderer nor Vulkan validation reported an error.

  renderer_cinematic_dof.py --list
  renderer_cinematic_dof.py --scenes hangar1 waste --backends vk
  renderer_cinematic_dof.py --scenes mcc_1 --backends gl --survey 24

--survey N plays the whole cinematic instead, capturing every N camera frames
into a contact sheet with the subject and focus distance under each picture.
Captures and sheets go to <out>/<scene>_<backend>/; <out>/report.json keeps the
latest result of every scene, and the OpenGL/Vulkan comparison runs once both
backends of a scene have been captured from the same runtime.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_RUNTIME = ROOT / ".install"
EXE, LIB = (".exe", ".dll") if os.name == "nt" else ("", ".so")
DEFAULT_OUT = ROOT / ".tmp" / "renderer-cinematic-dof"

CAMERA_FPS = 24
TIC_MSEC = 16
# How far, in camera frames, a capture may land from the frame it asks for.
FRAME_TOLERANCE = 3
BASELINE_ATTEMPTS = 3
TIMED_OUT = -1000
# Tics drawn before a capture, so textures and pipelines the shot needs are there.
DRAWN_TICS = 60


@dataclass(frozen=True)
class Shot:
    tag: str
    frame: int						# camera animation frame, as cinematicDofStatus counts them
    rule: str						# the direction rule that must be in force
    subject: str = ""				# the entity that must be in focus; "" accepts any
    effect: bool = True				# False: the picture must match depth of field off exactly
    visible: int = 12				# with effect: the least change, of 255, the lens must make somewhere
    live: int = 0					# seconds before the shot played at normal speed; see play
    near: float = 0.0				# focus distance bounds in world units; 0 = unchecked
    far: float = 0.0
    camera: str = ""				# when it is not the scene's own camera


@dataclass(frozen=True)
class Scene:
    map: str
    camera: str
    frames: int						# length of the camera animation; see animated
    cuts: tuple[int, ...]			# its authored cuts
    start: tuple[str, ...]			# commands that start the cinematic
    lead: int						# tics from those commands to the camera's frame 0
    shots: tuple[Shot, ...]
    settle: int = 60				# tics of play before the start commands
    scripted: bool = False			# also check that sys.setDepthOfField takes over
    game: str = "baseoq4"
    needs: str = ""					# user-supplied content this scene depends on
    animated: bool = True			# False: fixed cameras a script switches; frames count from the start commands


SCENES: dict[str, Scene] = {
    "dispersal": Scene(
        map="game/dispersal", camera="cin_camera_tactical_intro_1", frames=512, cuts=(242, 302, 366, 401, 450),
        start=(), lead=0, settle=0, scripted=True,
        shots=(
            Shot("kane", 99, "dispersal_tactical_intro", "dispersal_stroggified_kane_1"),
            Shot("rack", 190, "dispersal_tactical_rack", near=110, far=300),
            Shot("end", 480, "dispersal_tactical_intro", "dispersal_stroggified_kane_1"),
        )),
    "airdefense1": Scene(
        map="game/airdefense1", camera="cin_camera_intro_cin_1", frames=3452,
        cuts=(1570, 1663, 1697, 1785, 1821, 1886, 1926, 2014, 2052, 2130, 2310, 2472, 2499, 2546, 2605, 2629, 2672,
              2756, 2808, 2891, 2945, 3005, 3109, 3118, 3185, 3287, 3340, 3384, 3412),
        start=(), lead=0, settle=0,
        shots=(
            Shot("space", 20, "airdefense1_intro_space_start", effect=False, near=4000),
            Shot("soldier", 350, "airdefense1_intro_soldier", "ad_intro_parts_1"),
            Shot("mothership", 1340, "airdefense1_intro_motherships", "env_destroyer_1"),
            Shot("strauss", 2653, "airdefense1_intro_dropship"),
            Shot("voss", 2829, "airdefense1_intro_dropship"),
            Shot("chase", 3315, "airdefense1_intro_chase", "env_dropship_mini_b_1"),
        )),
    "airdefense1_wakeup": Scene(
        map="game/airdefense1", camera="cin_opening", frames=1066, cuts=(),
        start=(), lead=8904, settle=0,
        shots=(
            Shot("medic", 340, "airdefense1_crash_wakeup", "char_marine_wounded_medic"),
            Shot("marine", 673, "airdefense1_crash_wakeup", "ad_intro_char_marine_5"),
            Shot("harvester", 1007, "airdefense1_crash_wakeup", "monster_harvester_1"),
        )),
    "mcc_1": Scene(
        map="game/mcc_1", camera="cin_camera_mcc1_briefing_1", frames=2732,
        cuts=(319, 387, 453, 557, 624, 763, 898, 968, 1077, 1161, 1308, 1401, 1468, 1568, 1939, 1987, 2149, 2288,
              2381, 2427, 2504, 2566),
        start=("trigger trigger_once_61",), lead=0,
        shots=(
            Shot("kane", 143, "mcc1_briefing", "cin_mcc1_player"),
            Shot("rhodes", 420, "mcc1_briefing", "cin_mcc1_rhodes"),
            Shot("hologram", 840, "mcc1_hologram", effect=False),
            Shot("wide", 1116, "mcc1_voss_wide", "cin_mcc1_voss"),
            Shot("voss", 1272, "mcc1_briefing", "cin_mcc1_voss"),
            Shot("map", 1657, "mcc1_screen_map", effect=False),
            Shot("end", 2560, "mcc1_briefing", "cin_mcc1_voss"),
        )),
    "mcc_2": Scene(
        map="game/mcc_2", camera="cin_camera_mcc2_briefing", frames=3064,
        cuts=(320, 404, 473, 537, 579, 664, 824, 891, 956, 1160, 1283, 1387, 1511, 1751, 1817, 1986, 2206, 2305,
              2460, 2540, 2679, 2745, 2838, 2963),
        # The player wakes from surgery first, behind three fades of the whole
        # screen, and his sight takes another six seconds to clear.
        start=("trigger trigger_once_76",), lead=0, settle=1900,
        shots=(
            # nearly black: only the glint on the floor shows the lens
            Shot("door", 12, "mcc2_door", near=80, far=95, visible=5),
            Shot("boots", 108, "mcc2_kane_enters", "cin_mcc2_player_1"),
            Shot("harper", 756, "mcc2_briefing", "cin_mcc2_harper"),
            Shot("screen", 1333, "mcc2_screen", effect=False),
            Shot("morris", 2988, "mcc2_briefing", "cin_mcc2_morris", live=10),
        )),
    "hangar1": Scene(
        map="game/hangar1", camera="cin_gunner_intro_cam", frames=210, cuts=(80, 154),
        start=("trigger trigger_once_corey_2_corey_new",), lead=16,
        shots=(
            Shot("kane", 12, "hangar1_gunner_kane", "cinematicPlayerA"),
            Shot("rack", 48, "hangar1_gunner_rack", near=150, far=680),
            Shot("gunner", 120, "hangar1_gunner_intro", "first_gunner"),
        )),
    "convoy2b": Scene(
        map="game/convoy2b", camera="cin_cam", frames=469, cuts=(161, 237, 442),
        start=("trigger trigger_once_72",), lead=13,
        shots=(
            # vistas with nothing near the camera: the lens is on, and all of it is in focus
            Shot("tanks", 98, "convoy2b_tanks", "cin_gev1", visible=0),
            Shot("harvester", 217, "convoy2b_harvester", "cin_harvester", visible=0),
            Shot("stride", 311, "convoy2b_harvester", "cin_harvester"),
        )),
    "hub2_protectors": Scene(
        map="game/hub2", camera="cin_hub2cam2", frames=534, cuts=(199, 270, 306, 392),
        start=("trigger trigger_once_32",), lead=0,
        shots=(
            Shot("kane", 123, "hub2_secondary", "kane"),
            Shot("protector", 337, "hub2_secondary", "plant_sp1"),
            Shot("ambush", 440, "hub2_secondary", "kane_4"),
        )),
    "hub2_makron": Scene(
        map="game/hub2", camera="cin_hub2cam_1", frames=300, cuts=(),
        start=("script map_hub2::makron_hurtme()",), lead=125,
        shots=(
            # his head is out of the picture and a console hides most of the rest:
            # the leg that shows is sharp
            Shot("arrival", 98, "hub2_makron_capture", "cinematic_makron", near=225, far=258),
            Shot("head_out", 112, "hub2_makron_capture", "cinematic_makron", near=218, far=250),
            # the picture fades to black soon after
            Shot("face", 150, "hub2_makron_capture", "cinematic_makron"),
        )),
    "medlabs_voss": Scene(
        map="game/medlabs", camera="cin_cam", frames=503, cuts=(122, 217, 265, 411, 436, 450, 467),
        start=("trigger cin_trigger", "wait 60", "trigger cin_trigger_1"), lead=0,
        shots=(
            Shot("arrival", 98, "medlabs_voss", "cin_voss"),
            Shot("kane", 247, "medlabs_voss", "cin_kane"),
            Shot("voss", 320, "medlabs_voss", "cin_voss"),
        )),
    "medlabs_anderson": Scene(
        map="game/medlabs", camera="cin_med_anderson", frames=1114,
        cuts=(96, 284, 393, 453, 521, 561, 580, 599, 636, 740, 802, 838, 909, 997),
        start=("trigger trigger_once_132",), lead=16,
        shots=(
            Shot("lurker", 235, "medlabs_anderson_lurker", "adeath_sci"),
            Shot("table", 504, "medlabs_anderson_death", "adeath_anderson_2"),
            Shot("glass", 688, "medlabs_anderson_death", "adeath_anderson_2"),
        )),
    "recomp": Scene(
        map="game/recomp", camera="cin_recomp_cam_1", frames=224, cuts=(60, 92, 146, 165),
        # the first trigger arms it, as the map's own does
        start=("trigger light_tankcin_trig", "wait 4", "trigger light_tankcin_trig"), lead=0,
        shots=(
            Shot("kane", 24, "recomp_kane", "recomp_character_kane_1"),
            Shot("rack", 48, "recomp_lighttank_rack", near=80, far=460),
            Shot("tank", 121, "recomp_lighttank", "lighttank_cin"),
        )),
    "putra_doorsmash": Scene(
        map="game/putra", camera="cin_putra_doorsmash_cam_1", frames=279, cuts=(50, 168, 209),
        start=("script map_putra::fattyAcidBath()",), lead=63,
        shots=(
            # it fills the hall and nothing stands near the camera
            Shot("roar", 118, "putra_doorsmash", "monster_fatty", visible=0),
            Shot("door", 241, "putra_doorsmash", "monster_fatty"),
        )),
    "putra_explode": Scene(
        map="game/putra", camera="cin_putra_explode_cam_1", frames=545, cuts=(),
        start=("script map_putra::feedFatty()",), lead=0,
        shots=(
            Shot("window", 30, "putra_explode", "monster_fatty"),
            # past the control room's window there is only the creature
            Shot("belly", 310, "putra_explode", "monster_fatty", visible=0),
            Shot("death", 400, "putra_explode", "monster_fatty", visible=0),
        )),
    "waste": Scene(
        map="game/waste", camera="cin_waste_bb_cam_1", frames=581, cuts=(85,),
        start=("trigger triggerBoss",), lead=0,
        shots=(
            Shot("hall", 60, "waste_bossbuddy_entry", "monster_bossbuddy_1", near=600, far=900),
            Shot("voss", 180, "waste_bossbuddy", "monster_bossbuddy_1"),
        )),
    "storage2": Scene(
        map="game/storage2", camera="cin_camera_iron_maiden_1", frames=619, cuts=(125, 216, 430, 474, 530),
        start=("trigger trigger_relay_32",), lead=0,
        shots=(
            Shot("kane", 60, "storage2_kane", "storage_stroggified_kane_1"),
            Shot("rack", 107, "storage2_casket_rack", near=140, far=620),
            Shot("maiden", 200, "storage2_iron_maiden", "tsd_maiden"),
        )),
    "core2_kane": Scene(
        map="game/core2", camera="cam_gameEnd_1", frames=650, cuts=(140, 509),
        start=("script map_core::playEndingCinematic()",), lead=0,
        shots=(
            Shot("walk", 98, "core2_outro_1", "npc_kane_1"),
            Shot("face", 196, "core2_outro_1", "npc_kane_1"),
            Shot("leave", 565, "core2_outro_1", "npc_kane_1"),
        )),
    "core2_squad": Scene(
        map="game/core2", camera="cam_gameEnd_2", frames=1805, cuts=(190, 717, 1050, 1256, 1532),
        start=("script map_core::playEndingCinematic()",), lead=1690,
        shots=(
            Shot("landing", 289, "core2_outro_landing", "outro_dropship"),
            Shot("strauss", 826, "core2_outro_2", "npc_strauss"),
            Shot("rack", 1470, "core2_outro_harper_rack", near=30, far=100),
            Shot("kane", 1614, "core2_outro_2", "npc_kane"),
        )),
    "awakening_m01": Scene(
        map="game/m01_stranarus_trench1", camera="intro_unit1_seq_6_cam_1", frames=330 * CAMERA_FPS, cuts=(),
        start=(), lead=0, settle=0, game="q4xbase", needs="The Awakening", animated=False,
        shots=(
            Shot("darnell", 72 * CAMERA_FPS, "none", "intro_unit1_seq_2_m01_darnell", camera="intro_cam_2"),
            Shot("markswell", 170 * CAMERA_FPS, "awakening_m01_markswell", "intro_unit1_seq_6_markswell",
                 camera="intro_unit1_seq_6_cam_2"),
            Shot("atkins", 186 * CAMERA_FPS, "awakening_m01_atkins", "intro_unit1_seq_6_atkins",
                 camera="intro_unit1_seq_6_cam_3"),
            Shot("orders", 208 * CAMERA_FPS, "none", "intro_unit1_seq_6_markswell_sitting",
                 camera="intro_unit1_seq_6_cam_11"),
            Shot("repair", 251 * CAMERA_FPS, "none", "m04_trench_unit1_seq_1_tak", camera="m04_trench_unit1_seq_1_cam_3"),
        )),
}


def frames_shown(frame: int, cuts: tuple[int, ...]) -> int:
    """Frames played before `frame`: the camera skips one animation frame at each cut."""
    shown = 0
    while True:
        current = shown
        for cut in cuts:
            if current < cut:
                break
            current += 1
        if current >= frame:
            return shown
        shown += 1


def tic_of(frame: int, cuts: tuple[int, ...]) -> int:
    return -(-frames_shown(frame, cuts) * 1000 // (CAMERA_FPS * TIC_MSEC))


def play(tics: int, live: int = 0) -> list[str]:
    """Let the game run; a long stretch goes without drawing the 3D view until shortly before its end.

    Without drawing, the game runs several times faster than the sound, so lines
    from earlier in the scene are still being spoken. A shot whose subject is
    whoever speaks has its last `live` seconds played at normal speed.
    """
    if tics <= 0:
        return []
    if live:
        slow = min(tics, live * 1000 // TIC_MSEC)
        return play(tics - slow) + [f"com_maxfps {1000 // TIC_MSEC}", f"wait {slow}", "com_maxfps 0"]
    if tics <= 2 * DRAWN_TICS:
        return [f"wait {tics}"]
    return ["r_skipRender 1", f"wait {tics - DRAWN_TICS}", "r_skipRender 0", f"wait {DRAWN_TICS}"]


def capture_block(tag: str, scripted: bool) -> list[str]:
    lines = [
        "g_stopTime 1", "wait 4", f"echo CINDOF_SHOT {tag}", "cinematicDofStatus",
        f"screenshot screenshots/{tag}_on.png", "wait 2",
        # before g_cinematicDof 0, which forgets the subject
        "r_dofDebug 1", "wait 3", f"screenshot screenshots/{tag}_focus.png", "wait 2",
        "r_dofDebug 0", "r_depthOfField 0", "wait 3", f"screenshot screenshots/{tag}_off.png", "wait 2",
        "r_depthOfField 1", "g_cinematicDof 0", "wait 3", f"screenshot screenshots/{tag}_gdof0.png", "wait 2",
        "g_cinematicDof 1", "wait 3",
    ]
    if scripted:
        # a script's own lens takes over from the automatic one, and hands it back
        lines += [
            "script sys.setDepthOfField(42, 1.4, 0)",
            "wait 3", f"echo CINDOF_SCRIPTED {tag}", "cinematicDofStatus",
            f"screenshot screenshots/{tag}_scripted.png", "wait 2",
            "script sys.clearDepthOfField(0)",
            "wait 3", f"echo CINDOF_CLEARED {tag}", "cinematicDofStatus",
        ]
    return lines + ["g_stopTime 0"]


def shot_config(scene: Scene) -> list[str]:
    lines, now = play(scene.settle) + list(scene.start), 0
    for index, shot in enumerate(scene.shots):
        due = scene.lead + tic_of(shot.frame, scene.cuts)
        if due <= now:
            raise ValueError(f"{shot.tag}: shots must be in playing order")
        lines += play(due - now, shot.live) + capture_block(shot.tag, scene.scripted and index == 0)
        now = due
    return lines + ["quit"]


def survey_config(scene: Scene, step: int, first: int) -> list[str]:
    lines, now = ["g_cinematicDofDebug 1", *play(scene.settle), *scene.start], 0
    due = scene.lead + 2 + tic_of(first, scene.cuts)
    end = scene.lead + tic_of(scene.frames, scene.cuts) + 30
    stride = max(1, step * 1000 // (CAMERA_FPS * TIC_MSEC))
    index = 0
    while due < end:
        lines += play(due - now) + [f"echo CINDOF_SHOT s{index:03d}", "cinematicDofStatus",
                                    f"screenshot screenshots/s{index:03d}_on.png"]
        now = max(now, due)
        due += stride
        index += 1
    return lines + ["quit"]


def run_scene(args: argparse.Namespace, backend: str, name: str, scene: Scene, runtime: Path | None = None,
              suffix: str = "") -> tuple[int, str, Path, float]:
    runtime = runtime or args.runtime
    savepath = args.out / f"{name}_{backend}{suffix}"
    base_dir = savepath / scene.game
    base_dir.mkdir(parents=True, exist_ok=True)
    # A capture that fails writes no file and the run still quits cleanly:
    # clear the last run's shots and log so they cannot stand in for this run's.
    shots = base_dir / "screenshots"
    log = base_dir / "logs" / "cindof.log"
    if shots.is_dir() and not shots.is_symlink():
        for stale in shots.glob("*.png"):
            if stale.is_file():
                stale.unlink()
    log.unlink(missing_ok=True)
    cfg_name = f"cindof_{name}.cfg"
    lines = survey_config(scene, args.survey, args.survey_from) if args.survey else shot_config(scene)
    (base_dir / cfg_name).write_text("\n".join(lines) + "\n", encoding="ascii")

    width, height = (640, 360) if args.survey else (1280, 720)
    cmd = [
        str(runtime / f"openQ4-client_x64{EXE}"),
        *(["+set", "fs_basepath", str(args.basepath)] if args.basepath else []),
        "+set", "fs_savepath", str(savepath),
        # generated images and pipelines, so later scenes start faster
        "+set", "fs_cachepath", str(args.out / f"cache_{backend}{suffix}"),
        "+set", "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances", "1",
        "+set", "r_renderApi", backend,
        "+set", "r_hiddenWindow", "1",
        "+set", "r_fullscreen", "0",
        "+set", "r_mode", "-1",
        "+set", "r_customWidth", str(width),
        "+set", "r_customHeight", str(height),
        "+set", "r_multiSamples", "0",
        "+set", "r_temporalAA", "0",
        "+set", "r_hdrToneMap", "0",
        "+set", "r_screenshotFormat", "1",
        "+set", "r_vkValidation", "1" if backend == "vk" else "0",
        "+set", "r_ignoreGLErrors", "0",
        "+set", "in_mouse", "0",
        "+set", "in_joystick", "0",
        # Scripts and speech wait for the lengths their sounds report, which
        # s_noSound 1 makes zero and which could move the cinematics off the
        # tics the scene configs wait for: the sound system stays on, mixing
        # into OpenAL Soft's null backend (see env).
        "+set", "s_noSound", "0",
        "+set", "s_volume_dB", "-60",
        # A hidden window never has the focus. Muting it would stop the sound
        # world, and an actor's line would never end for the speaker detection.
        "+set", "s_muteUnfocused", "0",
        # Sounds play on while the game is frozen for a capture. Lamps that follow
        # one's loudness must not flicker between the pictures being compared.
        "+set", "s_constantAmplitude", "0.5",
        "+set", "com_fixedTic", "1",
        "+set", "com_maxfps", "0",
        "+set", "com_hiddenWindowCap", "0",
        "+set", "com_skipLoadingContinue", "1",
        "+set", "g_autoSkipCinematics", "0",
        "+set", "com_performancePreset", "quality",
        "+set", "r_depthOfField", "1",
        "+set", "g_cinematicDof", "1",
        "+set", "g_cinematicDofTable", "1",
        "+set", "g_showHud", "0",
        "+set", "con_noPrint", "1",
        "+set", "ui_autoJoin", "0",
        "+set", "logfile", "2",
        "+set", "logFileName", "logs/cindof.log",
        "+set", "g_autoExecAfterMapLoadDelayMs", "0",
        "+set", "g_autoExecAfterMapLoad", cfg_name,
    ]
    if args.baseline:
        # effects follow the wall clock, so no two runs draw them alike
        cmd += ["+set", "bse_enabled", "0"]
    if scene.needs:
        cmd += ["+set", "fs_awakeningpath", str(args.awakening), "+set", "fs_game", scene.game,
                "+set", "si_gameType", "singleplayer", "+set", "com_loadingContinueAutoAdvance", "1"]
    cmd += ["+map", scene.map]
    # no audio device: OpenAL Soft mixes to its null backend and SDL audio is the dummy driver
    env = dict(os.environ, ALSOFT_DRIVERS="null", SDL_AUDIODRIVER="dummy")
    t0 = time.time()
    try:
        rc = subprocess.run(cmd, cwd=str(runtime), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                            timeout=args.timeout, env=env).returncode
    except subprocess.TimeoutExpired:
        rc = TIMED_OUT
    elapsed = time.time() - t0
    text = log.read_text(errors="ignore") if log.is_file() else ""
    return rc, text, shots, elapsed


def parse_status(line: str) -> dict[str, str]:
    kv: dict[str, str] = {}
    for tok in line[line.find("cinematicDof:") + len("cinematicDof:"):].split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            kv[k] = v
    return kv


def statuses_by_marker(log_text: str) -> dict[str, dict[str, str]]:
    """The status line that follows each CINDOF_<kind> <tag> marker, by "<kind> <tag>"."""
    out: dict[str, dict[str, str]] = {}
    marker = ""
    for line in log_text.splitlines():
        found = re.search(r"CINDOF_(SHOT|SCRIPTED|CLEARED) (\w+)", line)
        if found:
            marker = f"{found.group(1)} {found.group(2)}"
        elif marker and "cinematicDof:" in line:
            out[marker] = parse_status(line)
            marker = ""
    return out


def subject_of(status: dict[str, str]) -> str:
    return re.sub(r"\(-?\d+\)$", "", status.get("subject", "none"))


def renderer_errors(log_text: str) -> list[str]:
    markers = ("VUID-", "Validation Error", "Vulkan validation:", "GL_CheckErrors:")
    return [l for l in log_text.splitlines() if any(marker in l for marker in markers)]


def screenshot_failures(log_text: str) -> list[str]:
    # R_ScreenShot_f and TakeScreenshot report a frame they did not write
    markers = ("TakeScreenshot:", "screenshot: bad dimensions", "screenshot: the window changed")
    return [l for l in log_text.splitlines() if any(marker in l for marker in markers)]


def load_rgb(path: Path) -> np.ndarray:
    with Image.open(path) as image:
        return np.asarray(image.convert("RGB"), dtype=np.int16)


def subject_delta(effect: np.ndarray, status: dict[str, str]) -> float | None:
    """How much depth of field changes the picture right around the subject; None without one."""
    if subject_of(status) == "none" or "," not in status.get("screen", ""):
        return None
    x, y = (float(value) for value in status["screen"].split(","))
    if abs(x) > 1.0 or abs(y) > 1.0:
        return None
    height, width = effect.shape[:2]
    column, row = int((x + 1.0) * 0.5 * (width - 1)), int((1.0 - y) * 0.5 * (height - 1))
    reach = height // 60
    patch = effect[max(0, row - reach):row + reach + 1, max(0, column - reach):column + reach + 1]
    return float(patch.mean())


def check_shot(shots: Path, shot: Shot, scene: Scene, status: dict[str, str]) -> tuple[dict[str, Any], list[str]]:
    paths = {kind: shots / f"{shot.tag}_{kind}.png" for kind in ("on", "off", "gdof0")}
    missing = [path.name for path in paths.values() if not path.is_file()]
    if missing:
        return {"status": status}, [f"no capture {name}" for name in missing]

    problems: list[str] = []
    on, off, gdof0 = (load_rgb(paths[kind]) for kind in ("on", "off", "gdof0"))
    effect = np.abs(on - off)
    result: dict[str, Any] = {
        "status": status,
        "mean_delta": float(effect.mean()),
        "max_delta": int(effect.max()),
        "pct_gt4": float((effect.max(axis=2) > 4).mean() * 100.0),
        "rollback_max": int(np.abs(off - gdof0).max()),
        "subject_delta": subject_delta(effect, status),
    }
    if result["rollback_max"] != 0:
        problems.append(f"r_depthOfField 0 and g_cinematicDof 0 differ by {result['rollback_max']}")
    if off.max() < 24:
        problems.append("the picture is black")
    if shot.effect and result["max_delta"] < shot.visible:
        problems.append(f"no visible depth of field (max {result['max_delta']})")
    if not shot.effect and result["max_delta"] != 0:
        problems.append(f"expected an untouched picture, got max {result['max_delta']}")

    if not status:
        return result, problems + ["no cinematicDofStatus line"]
    camera = shot.camera or scene.camera
    if status.get("activeCamera") != camera:
        problems.append(f"camera {status.get('activeCamera')}, expected {camera}")
    if scene.animated and abs(int(status.get("frame", "-1")) - shot.frame) > FRAME_TOLERANCE:
        problems.append(f"camera frame {status.get('frame')}, expected {shot.frame}")
    if status.get("rule") != shot.rule:
        problems.append(f"rule {status.get('rule')}, expected {shot.rule}")
    if shot.subject and subject_of(status) != shot.subject:
        problems.append(f"subject {subject_of(status)}, expected {shot.subject}")
    focus = float(status.get("focus", "0"))
    if (shot.near and focus < shot.near) or (shot.far and focus > shot.far):
        problems.append(f"focus {focus:.1f}, expected {shot.near:.0f} to {shot.far:.0f}")
    return result, problems


def check_scripted(statuses: dict[str, dict[str, str]], tag: str) -> list[str]:
    problems = []
    if statuses.get(f"SCRIPTED {tag}", {}).get("scripted") != "1":
        problems.append(f"{tag}: sys.setDepthOfField did not take over from the automatic lens")
    if statuses.get(f"CLEARED {tag}", {}).get("scripted") != "0":
        problems.append(f"{tag}: sys.clearDepthOfField did not hand the lens back")
    return problems


def contact_sheet(tiles: list[tuple[Path, str]], out: Path, columns: int, size: tuple[int, int]) -> None:
    if not tiles:
        return
    band = 14
    rows = -(-len(tiles) // columns)
    sheet = Image.new("RGB", (columns * size[0], rows * (size[1] + band)), (24, 24, 24))
    draw = ImageDraw.Draw(sheet)
    for index, (path, caption) in enumerate(tiles):
        x, y = (index % columns) * size[0], (index // columns) * (size[1] + band)
        if path.is_file():
            with Image.open(path) as image:
                sheet.paste(image.convert("RGB").resize(size, Image.Resampling.LANCZOS), (x, y))
        draw.text((x + 2, y + size[1] + 1), caption, fill=(230, 230, 230))
    sheet.save(out)


def write_survey(args: argparse.Namespace, name: str, backend: str, log_text: str, shots: Path) -> None:
    statuses = statuses_by_marker(log_text)
    tiles = []
    for path in sorted(shots.glob("s*_on.png")):
        status = statuses.get(f"SHOT {path.name[:4]}", {})
        view = f"{status.get('frame')}/{status.get('cut')}" if status.get("frame") != "-1" else status.get("activeCamera")
        tiles.append((path, f"{view} {subject_of(status)[:30]} "
                            f"{status.get('focus')} f{status.get('fStop')} n{status.get('candidates')}"))
    for part in range(0, len(tiles), 20):
        sheet = args.out / f"survey_{name}_{backend}_{part // 20}.png"
        contact_sheet(tiles[part:part + 20], sheet, 4, (480, 270))
        print(f"  sheet {sheet}")
    timeline = [l[l.find("CIN_DOF"):] for l in log_text.splitlines() if "CIN_DOF t=" in l]
    (args.out / f"survey_{name}_{backend}.txt").write_text("\n".join(timeline) + "\n", encoding="utf-8")


def compare_backends(args: argparse.Namespace, name: str, scene: Scene) -> tuple[dict[str, Any], list[str]]:
    parity: dict[str, Any] = {}
    problems: list[str] = []
    for shot in scene.shots:
        images = {}
        for backend in ("vk", "gl"):
            shots = args.out / f"{name}_{backend}" / scene.game / "screenshots"
            for kind in ("on", "off"):
                path = shots / f"{shot.tag}_{kind}.png"
                if not path.is_file():
                    return parity, [f"{shot.tag}: no {backend} capture to compare"]
                images[backend, kind] = load_rgb(path)
        d_on = np.abs(images["vk", "on"] - images["gl", "on"])
        d_off = np.abs(images["vk", "off"] - images["gl", "off"])
        d_dof = np.abs((images["vk", "on"] - images["vk", "off"]) - (images["gl", "on"] - images["gl", "off"]))
        result = {
            "mean": float(d_on.mean()),
            "p95": float(np.percentile(d_on, 95)),
            "max": int(d_on.max()),
            "off_mean": float(d_off.mean()),
            "dof_delta_mean": float(d_dof.mean()),
            "dof_delta_p95": float(np.percentile(d_dof, 95)),
        }
        parity[shot.tag] = result
        print(f"  parity {shot.tag}: mean={result['mean']:.3f} off_mean={result['off_mean']:.3f} "
              f"dof_delta_mean={result['dof_delta_mean']:.3f} p95={result['p95']:.1f} max={result['max']}")
        # Gunfire lights some scenes at random and dust drifts, and the lens
        # spreads what already differs: allow a tenth of that difference.
        if result["dof_delta_mean"] > max(1.5, 0.1 * result["off_mean"]):
            problems.append(f"{shot.tag}: depth of field differs between OpenGL and Vulkan: {result}")
        elif result["off_mean"] <= 1.5 and result["mean"] > 1.5:
            problems.append(f"{shot.tag}: OpenGL and Vulkan pictures differ: {result}")
    return parity, problems


def compare_baseline(args: argparse.Namespace, name: str, scene: Scene, backend: str) -> tuple[dict[str, Any], list[str]]:
    """With the setting off, a cutscene must look as it does in the unmodified build.

    Gunfire and the like can differ between two runs of one build, so a shot that
    differs is played again; each build must have drawn a picture of the other.
    """
    seen: dict[str, dict[str, set[str]]] = {shot.tag: {"new": set(), "old": set()} for shot in scene.shots}
    problems: list[str] = []
    for attempt in range(BASELINE_ATTEMPTS):
        for kind, runtime in (("new", args.runtime), ("old", args.baseline)):
            rc, _, shots, _ = run_scene(args, backend, name, scene, runtime, f"_{kind}")
            if rc != 0:
                problems.append(f"{name} {backend} {kind}: exit {rc}")
            for shot in scene.shots:
                path = shots / f"{shot.tag}_off.png"
                if path.is_file():
                    seen[shot.tag][kind].add(hashlib.sha256(path.read_bytes()).hexdigest()[:16])
        if all(kinds["new"] & kinds["old"] for kinds in seen.values()):
            break
    for tag, kinds in seen.items():
        if not kinds["new"] & kinds["old"]:
            problems.append(f"{name} {backend} {tag}: off differs from the baseline build in {attempt + 1} runs")
    print(f"{name} {backend}: off against the baseline build: {'FAIL' if problems else 'PASS'} ({len(seen)} shots, {attempt + 1} runs)")
    return {"runs": attempt + 1, "shots": {tag: {k: sorted(v) for k, v in kinds.items()} for tag, kinds in seen.items()}}, problems


def runtime_identity(runtime: Path) -> dict[str, str]:
    files = (f"openQ4-client_x64{EXE}", f"renderer-gl_x64{LIB}", f"renderer-vk_x64{LIB}", f"baseoq4/game_x64{LIB}")
    return {name: hashlib.sha256((runtime / name).read_bytes()).hexdigest()[:16]
            for name in files if (runtime / name).is_file()}


def run_backend(args: argparse.Namespace, name: str, scene: Scene, backend: str) -> dict[str, Any] | None:
    rc, log_text, shots, elapsed = run_scene(args, backend, name, scene)
    errors = renderer_errors(log_text)
    print(f"[{name}/{backend}] exit={rc} elapsed={elapsed:.1f}s renderer_errors={len(errors)}")
    if args.survey:
        write_survey(args, name, backend, log_text, shots)
        return None
    problems = [f"no exit within {args.timeout} s" if rc == TIMED_OUT else f"exit code {rc}"] if rc else []
    problems += [f"renderer error: {line.strip()}" for line in errors[:3]]
    problems += [f"screenshot: {line.strip()}" for line in screenshot_failures(log_text)[:3]]
    statuses = statuses_by_marker(log_text)
    results: dict[str, Any] = {}
    tiles = []
    for shot in scene.shots:
        status = statuses.get(f"SHOT {shot.tag}", {})
        results[shot.tag], shot_problems = check_shot(shots, shot, scene, status)
        problems += [f"{shot.tag}: {problem}" for problem in shot_problems]
        line = (f"{shot.tag} frame={status.get('frame')} cut={status.get('cut')} rule={status.get('rule')} "
                f"subject={subject_of(status)} focus={status.get('focus')} f{status.get('fStop')}")
        print(f"  {line} max={results[shot.tag].get('max_delta')} "
              f"gt4={results[shot.tag].get('pct_gt4', 0.0):.1f}% rollback={results[shot.tag].get('rollback_max')}")
        tiles += [(shots / f"{shot.tag}_on.png", f"ON {line}"),
                  (shots / f"{shot.tag}_off.png", "OFF"),
                  (shots / f"{shot.tag}_focus.png", "r_dofDebug: green sharp, orange nearer, blue farther")]
    if scene.scripted:
        problems += check_scripted(statuses, scene.shots[0].tag)
    contact_sheet(tiles, args.out / f"review_{name}_{backend}.png", 3, (640, 360))
    for problem in problems:
        print(f"  FAIL {problem}")
    return {"passed": not problems, "problems": problems, "renderer_errors": len(errors), "shots": results}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--runtime", type=Path, default=DEFAULT_RUNTIME)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--basepath", type=Path, help="retail Quake 4 folder; default: the engine's own discovery")
    ap.add_argument("--backends", nargs="+", default=["vk", "gl"], choices=("vk", "gl"))
    ap.add_argument("--scenes", nargs="+", metavar="SCENE", help="default: every scene whose content is available")
    ap.add_argument("--survey", type=int, default=0, metavar="N", help="contact sheet every N camera frames")
    ap.add_argument("--survey-from", type=int, default=0, metavar="F", help="start the contact sheet at camera frame F")
    ap.add_argument("--awakening", type=Path, help="user-supplied The Awakening content, for its scenes")
    ap.add_argument("--timeout", type=int, default=600, help="seconds for one scene on one backend")
    ap.add_argument("--baseline", type=Path, help="unmodified runtime: only compare the pictures with the setting off")
    ap.add_argument("--list", action="store_true", help="list the scenes and their shots")
    args = ap.parse_args()

    if args.list:
        for name, scene in SCENES.items():
            print(f"{name}: {scene.map} {scene.camera}" + (f" (needs {scene.needs} content)" if scene.needs else ""))
            for shot in scene.shots:
                print(f"    {shot.tag}: frame {shot.frame} {shot.rule} {shot.subject}")
        return 0

    names = args.scenes or [name for name, scene in SCENES.items() if not scene.needs or args.awakening]
    unknown = [name for name in names if name not in SCENES]
    if unknown:
        ap.error(f"unknown scenes {unknown}; choose from {list(SCENES)}")
    if any(SCENES[name].needs for name in names) and not args.awakening:
        ap.error("the Awakening scenes need --awakening")

    args.runtime = args.runtime.resolve()
    args.out = args.out.resolve()
    if args.awakening:
        args.awakening = args.awakening.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    report_path = args.out / "report.json"
    identity = runtime_identity(args.runtime)
    report: dict[str, Any] = {}
    if report_path.is_file():
        report = json.loads(report_path.read_text(encoding="utf-8"))
    if report.get("runtime") != identity:
        report = {"runtime": identity, "scenes": {}, "parity": {}}

    failed = 0
    if args.baseline:
        args.baseline = args.baseline.resolve()
        for name in names:
            for backend in args.backends:
                report.setdefault("baseline", {})[f"{name}_{backend}"], problems = compare_baseline(args, name, SCENES[name], backend)
                failed += len(problems)
                for problem in problems:
                    print(f"  FAIL {problem}")
        names = []
    for name in names:
        scene = SCENES[name]
        for backend in args.backends:
            result = run_backend(args, name, scene, backend)
            if result is not None:
                report["scenes"].setdefault(name, {})[backend] = result
                failed += len(result["problems"])
        if not args.survey and {"vk", "gl"} <= set(report["scenes"][name]):
            report["parity"][name], problems = compare_backends(args, name, scene)
            failed += len(problems)
            for problem in problems:
                print(f"  FAIL {problem}")
    if args.survey:
        return 0

    report_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"renderer_cinematic_dof: {f'FAIL ({failed})' if failed else 'PASS'} ({report_path})")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
