#!/usr/bin/env python3
"""Occlusion culling (REN-16) in VR against the openQ4 OpenXR test runtime
(requires a staged client built with OpenXR, and retail assets).

The eyes of a headset look through off-axis frustums, each from a place of its
own. With game time stopped in mp/q4dm1, where walls hide most of what the
portals let through, the smoke captures both eyes without culling, with every
stage in every view, with each stage alone, in auto mode, and without it again.
Every eye picture has to be the same bytes as the one without culling, and each
stage has to have culled something. The log must hold no OpenGL error or Vulkan
validation message.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

from mp_round_remote_smoke import verify_runtime_is_current

ROOT = Path(__file__).resolve().parents[2]
MAP, POSES = "mp/q4dm1", ("-3100 3673 260 0 78 0", "-3136 3704 284 0 164 0")
# name, r_occlusionCulling, software stage, GPU stage
STEPS = (("off", 0, 1, 1), ("both", 2, 1, 1), ("software", 2, 1, 0), ("gpu", 2, 0, 1), ("auto", 1, 1, 1), ("again", 0, 1, 1))
ERRORS = re.compile(r"Validation Error|VUID-|GL_INVALID_|GL_OUT_OF_MEMORY|^ERROR:|failed to link", re.IGNORECASE)
SOFTWARE = re.compile(r"views=(\d+) small=\d+.*?entities=(\d+)/\d+ culled, lights=(\d+)/\d+ culled, worldSurfs=(\d+)/\d+ culled", re.DOTALL)
GPU = re.compile(r"depth\(cmds=\d+ cands=(\d+) .*?p2Conf=(\d+)\)")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--basepath", type=Path, required=True, help="installed retail Quake 4 assets")
    parser.add_argument("--runtime-dir", type=Path, default=ROOT / ".install")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "builddir",
                        help="build directory holding openq4_xr_test_runtime.json")
    parser.add_argument("--output-dir", type=Path, default=ROOT / ".tmp/openxr-vr-occlusion-smoke")
    parser.add_argument("--timeout", type=int, default=240)
    parser.add_argument("--render-api", choices=("gl", "vulkan"), default="gl")
    options = parser.parse_args()
    import numpy as np
    from PIL import Image

    staged = options.runtime_dir.resolve()
    executable = "openQ4-client_x64.exe" if os.name == "nt" else "openQ4-client_x64"
    manifest = (options.build_dir / "openq4_xr_test_runtime.json").resolve()
    if not (staged / executable).is_file() or not options.basepath.is_dir():
        parser.error("a staged client and installed Quake 4 assets are required")
    if not manifest.is_file():
        parser.error(f"the OpenXR test runtime is not built: {manifest}")
    verify_runtime_is_current(staged, executable)
    profile = options.output_dir.resolve() / options.render_api
    if profile.exists():
        parser.error(f"refusing to reuse {profile}")
    game = profile / "baseoq4"
    game.mkdir(parents=True)

    settle = ["wait 3", "waitMsec 400", "wait 3"]
    commands = ["waitMsec 2000", "god", "notarget", "noclip", "g_stopTime 1", "waitMsec 500"]
    script = []
    names = [(f"v{v}_{step[0]}", pose, step) for v, pose in enumerate(POSES) for step in STEPS]
    for name, pose, (step, mode, software, gpu) in names:
        commands += [f"setviewpos {pose}"] if step == "off" else []
        commands += [f"r_occlusionSoftware {software}", f"r_occlusionGpuDriven {gpu}", f"r_occlusionCulling {mode}", "wait 60",
                     "rendererOcclusionStatus reset", "wait 20", f"echo VR_OCC_{name}", "rendererOcclusionStatus", f"condump vr_marker_{name}.txt", *settle]
        script.append(f"when {game / f'vr_marker_{name}.txt'} capture {profile / f'xr_{name}'}")
    commands += ["echo VR_OCC_COMPLETE", "quit"]
    (game / "occlusion_vr.cfg").write_text("\n".join(commands) + "\n", encoding="utf-8")
    (profile / "xr_script.txt").write_text("\n".join(script) + "\n", encoding="utf-8")
    settings = {
        "in_mouse": "0", "in_joystick": "0", "r_fullscreen": "0", "r_borderless": "0", "r_borderlessDefaultMigrated": "1",
        "r_hiddenWindow": "1", "r_windowWidth": "1280", "r_windowHeight": "720", "r_mode": "-1",
        "r_customWidth": "1280", "r_customHeight": "720", "r_swapInterval": "0", "com_maxfps": "60",
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": "1",
        "fs_game": "baseoq4", "fs_basepath": str(options.basepath.resolve()), "fs_savepath": str(profile), "fs_devpath": str(profile),
        "logFile": "2", "logFileName": "logs/openq4.log",
        "g_autoExecAfterMapLoad": "occlusion_vr.cfg", "g_autoExecAfterMapLoadDelayMs": "1000",
        "g_autoSkipCinematics": "1", "com_skipLoadingContinue": "1", "com_loadingContinueAutoAdvance": "1",
        "com_allowConsole": "1", "s_noSound": "1", "ui_showGun": "0", "g_showHud": "0", "g_screenShake": "0",
        "vr_enable": "1", "vr_setupDone": "1", "vr_debug": "1", "vr_aimMode": "1", "vr_roomScale": "0", "vr_aimLaser": "0",
        "vr_comfortVignette": "0", "r_temporalAA": "0", "r_multiSamples": "0", "r_postAA": "0", "r_bloom": "0",
        # a slow machine would otherwise pick a preset without shadows
        "com_performancePreset": "enhanced", "r_useShadowMap": "0",
        "r_vkValidation": "1" if options.render_api == "vulkan" else "0", "r_ignoreGLErrors": "0",
        "r_renderApi": options.render_api, "si_gameType": "singleplayer", "si_pure": "0", "sv_cheats": "1",
    }
    command = [str(staged / executable)]
    for key, value in settings.items():
        command += ["+set", key, value]
    command += ["+map", MAP]
    (profile / "command.json").write_text(json.dumps(command, indent=2), encoding="utf-8")
    environment = {k: v for k, v in os.environ.items() if not k.startswith("OPENQ4_XR_TEST_")}
    environment.update({"XR_RUNTIME_JSON": str(manifest), "OPENQ4_XR_TEST_EYE_SIZE": "800x880",
                        "OPENQ4_XR_TEST_RATE": "60", "OPENQ4_XR_TEST_LOG": str(profile / "xr.jsonl"),
                        "OPENQ4_XR_TEST_SCRIPT": str(profile / "xr_script.txt")})
    with (profile / "process.log").open("w", encoding="utf-8") as log:
        result = subprocess.run(command, cwd=staged, stdout=log, stderr=subprocess.STDOUT, env=environment, timeout=options.timeout)
    text = re.sub(r"\^[0-9:]", "", (game / "logs/openq4.log").read_text(encoding="utf-8", errors="replace"))
    assert result.returncode == 0 and "VR_OCC_COMPLETE" in text, "the smoke did not complete"
    assert "OpenXR: presenting to the headset" in text, "the session never began"
    errors = [line for line in text.splitlines() if ERRORS.search(line)]
    assert not errors, f"{len(errors)} error lines, first: {errors[0][:240]}"

    def eye(name: str, side: str) -> Path:
        return profile / f"xr_{name}_{side}.tga"

    problems, culled_by_gpu = [], 0
    for name, _, (step, mode, software, gpu) in names:
        view = name.partition("_")[0]
        state = re.split(rf"VR_OCC_{name}\b", text)[-1].partition("VR_OCC_")[0]
        row = SOFTWARE.search(state)
        candidates = GPU.search(state)
        print(f"{name}: " + (f"{row[1]} views, culled {row[2]} entities, {row[3]} lights, {row[4]} surfaces" if row else "no status")
              + (f"; GPU culled {candidates[2]} of {candidates[1]}" if candidates else ""))
        if mode == 2 and software and not (row and int(row[1]) >= 2 and int(row[2]) and int(row[3]) and int(row[4])):
            problems.append(f"{name}: the software stage culled nothing")
        if mode == 2 and gpu and not (candidates and int(candidates[1])):
            problems.append(f"{name}: the GPU stage never ran")
        if step == "gpu" and candidates:
            culled_by_gpu += int(candidates[2])
        for side in ("left", "right"):
            data, reference = eye(name, side).read_bytes(), eye(f"{view}_off", side).read_bytes()
            if hashlib.sha256(data).digest() != hashlib.sha256(reference).digest():
                with Image.open(eye(name, side)) as a, Image.open(eye(f"{view}_off", side)) as b:
                    delta = np.abs(np.asarray(a.convert("RGB"), dtype=np.int16) - np.asarray(b.convert("RGB"), dtype=np.int16)).max(axis=2)
                problems.append(f"{name}: the {side} eye differs from the one without culling in {int((delta > 0).sum())} pixels, at most {int(delta.max())}")
    if not culled_by_gpu:
        problems.append("the GPU stage alone culled nothing in any pose")
    for v in range(len(POSES)):
        left, right = (np.asarray(Image.open(eye(f"v{v}_off", side)).convert("RGB"), dtype=np.int16) for side in ("left", "right"))
        if left.std() < 8.0 or right.std() < 8.0:
            problems.append(f"v{v}: an eye shows nothing")
        if not np.abs(left - right).any():
            problems.append(f"v{v}: both eyes show one picture")
    assert not problems, "\n".join(problems)
    print(f"OpenXR VR occlusion culling smoke ({options.render_api}): PASS; evidence={profile}")


if __name__ == "__main__":
    main()
