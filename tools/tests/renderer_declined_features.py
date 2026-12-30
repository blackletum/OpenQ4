#!/usr/bin/env python3
"""Features a small renderer cannot draw: each has to decline by name and leave the picture alone.

One client per context enters a stock map, stops the game and switches every
feature on and off again. With a feature declined, the three captures must be
the same bytes, the feature must say why, and the log must hold no error.

Contexts:
  gles   the OpenGL ES renderer module (build with -Dbuild_renderer_gles=enabled)
  gl21   Mesa held to OpenGL 2.1 and GLSL 1.20, treated like Apple's (Linux only)

Example on Linux with software drivers:
  LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a python3 tools/tests/renderer_declined_features.py \\
    --binary .install/openQ4-client_x64 --basepath /games/quake4 --context gles gl21
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path

import renderer_auto_pbr as client

ROOT = Path(__file__).resolve().parents[2]
CONTEXTS = {
    "gles": ("gles", {}, {}),
    "gl21": ("gl", {"r_forceAppleGL21InteractionCorridor": 1}, {
        "MESA_GL_VERSION_OVERRIDE": "2.1", "MESA_GLSL_VERSION_OVERRIDE": "120",
        "MESA_EXTENSION_OVERRIDE": "-GL_ARB_compute_shader -GL_ARB_shader_storage_buffer_object "
                                   "-GL_ARB_shader_image_load_store -GL_ARB_multi_draw_indirect -GL_ARB_tessellation_shader"}),
}
VERSIONS = {"gles": r"OpenGL ES ", "gl21": r"2\.1\b"}
# feature: (settings of all three captures, settings that switch it on, status command, how the log names the decline)
FEATURES = {
    "surface-buffer": ({"r_ssao": 1, "r_ssaoMethod": 2}, {"r_surfaceBuffer": 1}, "surfaceBufferInfo", r"surface buffer: opengl-es-module|surface buffer: \S+: (?!drawn)[^\n]+"),
    "automatic-pbr": ({}, {"r_pbrInferFromLegacyMaterials": 1, "r_pbrSidecarMaps": 1}, "pbrAuto status", r"Automatic PBR[^\n]*(?:needs|has no)[^\n]*"),
    "volumetric": ({"r_rendererModernQuality": 1}, {"r_rendererFroxelVolumetrics": 1}, "rendererVolumetricStatus",
                   r"Volumetric lighting \S+: effective=0[^\n]*decline=(?!none|off)\S+"),
    "reflections": ({"r_rendererModernQuality": 1}, {"r_rendererSSR": 1}, None, None),
    "bounce-light": ({"r_rendererModernQuality": 1}, {"r_rendererSSGI": 1}, None, None),
    "depth-of-field": ({}, {"r_dof": 1, "r_dofFocusSpeed": 0}, None, None),
    "light-profile": ({}, {"r_lightProfiles": 1}, "listLightProfiles", r"[^\n]*are not drawn with[^\n]*"),
}
LIGHT = "lights/openq4test/declined"
MATERIAL = f"""{LIGHT}
{{
	openQ4LightProfile
	{{
		ies "lights/ies/declined.ies"
	}}
	lightFalloffImage	makeintensity( lights/squarelight1a )
	{{
		forceHighQuality
		map lights/squarelight1
		colored
		zeroClamp
	}}
}}
"""


def script(pose: str) -> list[str]:
    lines = ["god", "notarget", "noclip", "wait 120", f"setviewpos {pose}", "wait 5",
             f"spawn light name declined_light texture {LIGHT} light_radius \"300 300 300\"", "wait 5",
             "g_stopTime 1", "wait 20", f"setviewpos {pose}", "wait 20"]
    for name, (ground, on, status, _) in FEATURES.items():
        off = {key: 0 for key in on}
        lines += [f"set {key} {value}" for key, value in {**ground, **off}.items()] + ["wait 20", *client.shot(f"{name}-off")]
        lines += [f"echo DECLINE_BEGIN {name}", *(f"set {key} {value}" for key, value in on.items()), "wait 20"]
        lines += [status, "wait 2"] if status else []
        lines += [*client.shot(f"{name}-on"), f"echo DECLINE_END {name}"]
        lines += [f"set {key} {value}" for key, value in off.items()] + ["wait 20", *client.shot(f"{name}-back")]
        lines += [f"set {key} 0" for key in ground]
    return lines + ["gfxInfo", "echo DECLINE_COMPLETE", "wait 3", "quit"]


def run(context: str, args: argparse.Namespace) -> tuple[dict, list[str]]:
    api, cvars, environment = CONTEXTS[context]
    out = args.output / context
    client.write(out / "baseoq4/materials/declined_light.mtr", MATERIAL)
    client.write(out / "baseoq4/lights/ies/declined.ies", (ROOT / "tools/tests/data/light_profiles/bilateral.ies").read_bytes())
    os.environ.update(environment)
    try:
        code, text = client.run_client(args, out, api, args.map, script(args.pose),
                                       cvars={"bse_enabled": 0, **cvars, **dict(pair.split("=", 1) for pair in args.set)})
    finally:
        for key in environment:
            os.environ.pop(key, None)
    report: dict = {"exit": code, "renderer": re.findall(r"GL_(?:RENDERER|VERSION): *([^\n]*)", text)[:2]}
    # without the module or Mesa, the client draws with a renderer that has every feature
    if not any(re.match(VERSIONS[context], line) for line in report["renderer"]):
        return report, [f"{context}: the client did not get this context but {report['renderer']}"]
    failures = [f"{context}: {line}" for line in client.bad_lines(text)[:8]]
    if code != 0 or "DECLINE_COMPLETE" not in text:
        failures.append(f"{context}: the client did not finish (exit {code})")
    for name, (_, _, _, reason) in FEATURES.items():
        shots = {kind: client.digest(client.picture(out, f"{name}-{kind}")) for kind in ("off", "on", "back")}
        section = re.search(rf"DECLINE_BEGIN {name}\s*\n(.*?)DECLINE_END {name}", text, re.S)
        # A renderer that never starts a feature says so once, when the map loads.
        said = re.findall(reason, section.group(1) if section else "") or re.findall(reason, text) if reason else []
        report[name] = {**{kind: value[:12] for kind, value in shots.items()}, "said": said[:2]}
        if "missing" in shots.values() or len(set(shots.values())) != 1:
            failures.append(f"{context}/{name}: the captures differ: {shots}")
        if reason and not said:
            failures.append(f"{context}/{name}: no reason was given: {section.group(1).strip()[:400] if section else 'no section'}")
    return report, failures


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--basepath")
    parser.add_argument("--output", type=Path, default=ROOT / ".tmp/declined-features")
    parser.add_argument("--context", nargs="+", choices=CONTEXTS, default=list(CONTEXTS))
    parser.add_argument("--map", default="game/hangar1")
    parser.add_argument("--pose", default="96 448 -5180 0 90 0")
    parser.add_argument("--width", type=int, default=640)
    parser.add_argument("--height", type=int, default=360)
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    args.output = args.output.resolve()  # the client runs in its own folder
    reports, failures = {}, []
    for context in args.context:
        reports[context], more = run(context, args)
        failures += more
    print(json.dumps({"contexts": reports, "failures": failures}, indent=2))
    print(f"renderer_declined_features: {'FAIL' if failures else 'PASS'}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
