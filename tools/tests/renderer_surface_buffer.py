#!/usr/bin/env python3
"""REN-23 surface buffer, and the ambient occlusion and reflections drawn from it.

Opt-in, local and hardware-bound. Each case launches a staged client into a
stock map (hidden window, frozen game time, no synthesized input):

- identity: with r_surfaceBuffer 0 the SSAO, HBAO and GTAO frames, lit and as
  occlusion, and the frame with r_rendererSSR, before and after the buffer was
  on in the same process; with
  --baseline-root each frame must match one an unmodified runtime drew, byte
  for byte;
- quality: GTAO with and without the buffer against the brute-force reference
  that sees the bump normals (r_surfaceBuffer 1, r_ssaoMethod 3) and against
  the one that rebuilds normals from depth: mean error, silhouette darkening
  and the change under a small move;
- reflections: r_rendererSSR with the buffer changes no pixel of a surface past
  r_screenReflectionMaxRoughness and does change polished ones; history, size,
  a camera step and baked room cubes; the two backends against each other;
- lifecycle: resize, vid_restart, multisampling, half resolution, resolution
  scale and a map change with everything on, back to the first frame;
- motion: everything on beside smoke lighting and shadow maps, an animated
  crowd and the game clock running: right after the clock stops the occlusion and
  the reflections on the still surfaces beside the crowd are closer to the settled
  ones than a frame without history, the buffer in passes of its own draws the
  same bytes, and so does the frame once all of it is off;
- levels: in a view whose smaller depth levels have odd sizes, joined and
  separate passes store the same levels and draw the same pictures;
- automatic: with automatic PBR materials (r_pbrInferFromLegacyMaterials) the
  buffer holds the material that lights the surface, alike on both backends,
  the occlusion view still shows occlusion and bent normals reach the ambient
  light;
- cost: GPU time without the buffer, with it, without the depth levels, in a
  pass of its own and with history. Run it alone on the machine.

Every log must be free of validation and OpenGL errors.

    python tools/tests/renderer_surface_buffer.py --runtime-root .install \\
        --baseline-root .tmp/runtime/baseline --output-dir .tmp/surface-buffer --case identity
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

import numpy as np
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parent))
import renderer_ao_reference as ao  # noqa: E402
import renderer_shared_domain_qualification as shared_domains  # noqa: E402
from renderer_parallel_frontend import crowd  # noqa: E402

# a second client beside a running one
MULTIPLE = "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances"

ROOT = Path(__file__).resolve().parents[2]
POSES = {
    **ao.POSES,
    'airdefense1': ('game/airdefense1', None),
    # The subview rooms of the shared-domain fixture, beside whose reflection,
    # mirror, remote-camera and nested mirror views the main view has the buffer.
    'subviews': (shared_domains.FIXTURE_MAP, (0, -100, 128, 0, 90, 0)),
    'nested-mirrors': (shared_domains.FIXTURE_MAP, (0, 700, 128, 0, 90, 0)),
}
QUALITY, ULTRA = ao.QUALITY, ao.ULTRA
OFF = {'r_surfaceBuffer': '0', 'r_gtaoTemporal': '0', 'r_gtaoDepthMips': '1', 'r_gtaoBentNormals': '1',
       'r_surfaceBufferMerge': '1', 'r_surfaceBufferDebug': '0'}
ON = {**OFF, 'r_surfaceBuffer': '1'}
LIT = {'r_ssaoDebug': '0'}
SSR = {'r_rendererSSR': '1'}
ERRORS = re.compile(r'Validation Error|VUID-|GL_INVALID_|GL_OUT_OF_MEMORY|GL error|^ERROR:|FATAL|shader compile|failed to link',
                    re.IGNORECASE)


def method(index: int, tier: dict, *extra: dict) -> dict:
    merged = {**OFF, 'r_rendererSSR': '0', 'r_ssao': '1', 'r_ssaoDebug': '1', 'r_ssaoMethod': str(index), **tier}
    for settings in extra:
        merged.update(settings)
    return merged


# (capture, settings, moved pose)
IDENTITY = [
    (f'{name}-{view}{suffix}', method(index, QUALITY, {'r_ssaoDebug': '1' if view == 'ao' else '0'}), False)
    for suffix in ('', '-again')
    for index, name in enumerate(('ssao', 'hbao', 'gtao'))
    for view in ('ao', 'lit')
]
NO_AO = {'r_ssao': '0', 'r_ssaoDebug': '0'}
IDENTITY[6:6] = [('ssr-lit', method(0, QUALITY, NO_AO, SSR), False),
                 ('on-lit', method(2, QUALITY, ON, LIT), False),
                 ('on-ssr', method(2, QUALITY, ON, LIT, SSR), False)]
IDENTITY.append(('ssr-lit-again', method(0, QUALITY, NO_AO, SSR), False))
IDENTITY_CASES = [('noao', {**OFF, 'r_ssao': '0', 'r_ssaoDebug': '0'}, False), *IDENTITY]

QUALITY_CASES = [
    ('off', {**OFF, 'r_ssao': '0', 'r_ssaoDebug': '0'}, False),
    ('gtao-quality', method(2, QUALITY), False),
    ('gtao-ultra', method(2, ULTRA), False),
    ('reference', method(3, ULTRA), False),
    ('surface-quality', method(2, QUALITY, ON), False),
    ('surface-ultra', method(2, ULTRA, ON), False),
    ('surface-ultra-nomips', method(2, ULTRA, ON, {'r_gtaoDepthMips': '0'}), False),
    ('surface-ultra-own', method(2, ULTRA, ON, {'r_surfaceBufferMerge': '0'}), False),
    ('surface-reference', method(3, ULTRA, ON), False),
    ('surface-quality-temporal', method(2, QUALITY, ON, {'r_gtaoTemporal': '1'}), False),
    ('surface-quality-temporal-next', method(2, QUALITY, ON, {'r_gtaoTemporal': '1'}), False),
    ('surface-quality-temporal-step', method(2, QUALITY, ON, {'r_gtaoTemporal': '1'}), True),
    ('gtao-quality-moved', method(2, QUALITY), True),
    ('surface-quality-moved', method(2, QUALITY, ON), True),
    ('reference-moved', method(3, ULTRA), True),
    ('surface-reference-moved', method(3, ULTRA, ON), True),
    ('surface-quality-temporal-moved', method(2, QUALITY, ON, {'r_gtaoTemporal': '1'}), True),
    ('gtao-lit', method(2, QUALITY, LIT), False),
    ('surface-lit', method(2, QUALITY, ON, LIT), False),
    ('surface-lit-nobent', method(2, QUALITY, ON, LIT, {'r_gtaoBentNormals': '0'}), False),
    *[(f'debug-{view}', method(2, ULTRA, ON, LIT, {'r_surfaceBufferDebug': str(view)}), False) for view in range(1, 12)],
    ('gtao-quality-again', method(2, QUALITY), False),
]

REFLECT = method(0, QUALITY, NO_AO, ON, SSR)
REFLECTIONS = [
    ('plain', method(0, QUALITY, NO_AO), False),
    ('tail', method(0, QUALITY, NO_AO, SSR), False),
    # The presentation r_rendererSSR brings with it, without a reflection.
    ('tail-none', {'r_screenReflectionIntensity': '0'}, False),
    ('surface', {**REFLECT, 'r_screenReflectionIntensity': '0.35'}, False),
    ('surface-next', REFLECT, False),
    ('surface-full', {**REFLECT, 'r_screenReflectionResolution': '1'}, False),
    ('surface-frame', {**REFLECT, 'r_screenReflectionResolution': '2', 'r_screenReflectionTemporal': '0'}, False),
    ('surface-polished', {'r_screenReflectionMaxRoughness': '0.42'}, False),
    ('surface-none', {'r_screenReflectionMaxRoughness': '0.1'}, False),
    ('surface-frame-moved', {'r_screenReflectionMaxRoughness': '0.6'}, True),
    ('surface-step', {'r_screenReflectionTemporal': '1'}, True),
    ('surface-moved', {}, True),
    ('alone', {'r_surfaceBufferDebug': '12'}, False),
    *[(name, {'r_surfaceBufferDebug': str(view)}, False) for name, view in (('normals', 1), ('roughness', 2), ('metalness', 3), ('kind', 4))],
    ('surface-gtao', method(2, QUALITY, ON, LIT, SSR), False),
    ('surface-rooms', {**REFLECT, 'r_screenReflectionRoomCubes': '1'}, False),
    ('alone-rooms', {'r_surfaceBufferDebug': '12'}, False),
    # With no surface smooth enough only glass knows the room's cube.
    ('glass-rooms', {'r_surfaceBufferDebug': '0', 'r_screenReflectionMaxRoughness': '0.1'}, False),
    ('glass', {'r_screenReflectionRoomCubes': '0'}, False),
    ('surface-norooms', {'r_screenReflectionMaxRoughness': '0.6'}, False),
    ('tail-again', method(0, QUALITY, NO_AO, SSR), False),
    ('plain-again', method(0, QUALITY, NO_AO), False),
]

AUTOMATIC = {'r_pbrInferFromLegacyMaterials': '1'}
AUTOMATIC_CASES = [
    *[(name, method(0, QUALITY, NO_AO, ON, SSR, {'r_pbrInferFromLegacyMaterials': infer, 'r_surfaceBufferDebug': view}), False)
      for name, infer, view in (('stock-roughness', '0', '2'), ('stock-metalness', '0', '3'), ('roughness', '1', '2'), ('metalness', '1', '3'))],
    ('reflections', {'r_surfaceBufferDebug': '0'}, False),
    ('occlusion', method(2, QUALITY, ON, LIT, AUTOMATIC, {'r_surfaceBufferDebug': '6'}), False),
    # Stock maps have no baked light grid: the analytic environment stands in for the ambient light that bends.
    ('bent', method(2, QUALITY, ON, LIT, AUTOMATIC, {'r_pbrIBL': '1', 'r_pbrAnalyticEnvironment': '1'}), False),
    ('straight', {'r_gtaoBentNormals': '0'}, False),
]

# Frames between the settings and the capture where the default would hide what
# it shows: the same history a few frames on, and right after a camera step.
SETTLE = {'surface-quality-temporal-next': 2, 'surface-quality-temporal-step': 1, 'surface-next': 2, 'surface-step': 1}

# (capture, console commands before it)
SURFACE = method(2, QUALITY, ON, LIT, SSR, {'r_gtaoTemporal': '1'})
LIFECYCLE = [
    # With the room's cube, which must outlive every restart below.
    ('first', ['wait 30', 'bakeRoomCubes 64 here']),
    ('restart', ['vid_restart']),
    ('small', ['r_customWidth 960', 'r_customHeight 600', 'r_windowWidth 960', 'r_windowHeight 600', 'vid_restart']),
    ('resized', ['r_customWidth 1280', 'r_customHeight 800', 'r_windowWidth 1280', 'r_windowHeight 800', 'vid_restart partial']),
    ('msaa', ['r_multiSamples 4', 'vid_restart']),
    ('msaa-half', ['r_ssaoResolution 2']),
    ('scaled', ['r_multiSamples 0', 'r_ssaoResolution 0', 'vid_restart', 'r_resolutionScaleMode 1', 'r_screenFraction 67']),
    ('unscaled', ['r_screenFraction 100']),
    # The game rebuilds its targets for a new sample count without a restart.
    ('msaa-live', ['r_multiSamples 4']),
    ('msaa-live-off', ['r_multiSamples 0']),
    ('off', ['r_surfaceBuffer 0']),
    ('on', ['r_surfaceBuffer 1']),
    ('taa', ['r_temporalAA 1']),
    ('taa-off', ['r_temporalAA 0']),
    ('other-map', ['set g_autoExecAfterMapLoad ""', 'g_stopTime 0', 'map game/hub2', 'wait 60', 'god', 'notarget', 'noclip', 'g_stopTime 1']),
]

NEIGHBOURS = {'r_smokeLighting': '1', 'r_useShadowMap': '1'}
HISTORY_OFF = {'r_gtaoTemporal': '0', 'r_screenReflectionTemporal': '0'}
HISTORY_ON = {'r_gtaoTemporal': '1', 'r_screenReflectionTemporal': '1'}
# What the histories hold, shown alone: in the lit frame a trail drowns in the
# dark. Rough surfaces reflect here too, so the ground shows the crowd.
TRAILS = {'occlusion': {'r_surfaceBufferDebug': '6'}, 'reflections': {'r_surfaceBufferDebug': '12', 'r_screenReflectionMaxRoughness': '1'}}
# (capture, settings, frames before the capture); the game clock runs before a "running" one
MOTION = [
    *[step for name, settings in TRAILS.items() for step in (
        (f'{name}-running', method(2, QUALITY, ON, LIT, SSR, NEIGHBOURS, HISTORY_ON, settings), 45),
        (f'{name}-settled', {}, 40), (f'{name}-kind', {'r_surfaceBufferDebug': '4'}, 3), (f'{name}-single', {**settings, **HISTORY_OFF}, 5))],
    ('running', method(2, QUALITY, ON, LIT, SSR, NEIGHBOURS, HISTORY_ON, {'r_screenReflectionMaxRoughness': '0.6'}), 45),
    ('single', HISTORY_OFF, 5),
    ('single-again', {}, 5),
    ('single-own', {'r_surfaceBufferMerge': '0'}, 5),
    ('off', method(2, QUALITY, LIT, SSR, NEIGHBOURS), 20),
    ('off-smoke', {'r_smokeLighting': '0'}, 20),
    ('off-shadow', {'r_smokeLighting': '1', 'r_useShadowMap': '0'}, 20),
    ('on-again', method(2, QUALITY, ON, LIT, SSR, NEIGHBOURS, HISTORY_OFF), 20),
    ('off-again', method(2, QUALITY, LIT, SSR, NEIGHBOURS), 20),
]

# 1366x790 halves to 683x395, 342x198 and 171x99: two of the levels have an odd size.
ODD_SIZE = {'r_customWidth': '1366', 'r_customHeight': '790', 'r_windowWidth': '1366', 'r_windowHeight': '790'}
LEVELS = {
    **{f'level{view - 7}': method(2, ULTRA, ON, LIT, {'r_surfaceBufferDebug': str(view)}) for view in range(7, 12)},
    'occlusion': method(2, ULTRA, ON, {'r_ssaoResolution': '1'}),
    'reflections': method(0, QUALITY, NO_AO, ON, SSR, {'r_screenReflectionTemporal': '0'}),
}

COST_CASES = [
    ('noao', {**OFF, 'r_ssao': '0', 'r_ssaoDebug': '0'}),
    ('gtao', method(2, ULTRA, LIT, {'r_ssaoResolution': '1'})),
    ('surface', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1'})),
    ('surface-nomips', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1', 'r_gtaoDepthMips': '0'})),
    ('surface-own', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1', 'r_surfaceBufferMerge': '0'})),
    ('surface-temporal', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1', 'r_gtaoTemporal': '1'})),
    ('surface-wide', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1', 'r_ssaoRadius': '96'})),
    ('surface-wide-nomips', method(2, ULTRA, ON, LIT, {'r_ssaoResolution': '1', 'r_ssaoRadius': '96', 'r_gtaoDepthMips': '0'})),
    ('gtao-half', method(2, QUALITY, LIT, {'r_ssaoResolution': '2'})),
    ('surface-half', method(2, QUALITY, ON, LIT, {'r_ssaoResolution': '2'})),
    ('ssr-tail', method(0, ULTRA, NO_AO, SSR)),
    ('ssr-surface', method(0, ULTRA, NO_AO, ON, SSR)),
    ('ssr-surface-full', method(0, ULTRA, NO_AO, ON, SSR, {'r_screenReflectionResolution': '1'})),
    ('ssr-surface-gtao', method(2, QUALITY, ON, LIT, SSR, {'r_ssaoResolution': '2', 'r_screenReflectionResolution': '2'})),
    ('noao-again', method(0, ULTRA, NO_AO)),
]


def marker(name: str) -> str:
    # The console prints a dash as a token of its own.
    return 'SURFACE_' + name.replace('-', '_')


def assign(settings: dict) -> list[str]:
    return [f'set {name} "{value}"' for name, value in settings.items()]


def launch(args: argparse.Namespace, runtime: Path, backend: str, pose_name: str, label: str, body: list[str],
           extra: dict | None = None) -> dict:
    map_name, pose = POSES[pose_name]
    save = args.output_dir / label
    if save.exists():
        raise SystemExit(f'refusing to reuse {save}')
    (save / 'baseoq4').mkdir(parents=True)
    (save / 'baseoq4/config.spec').write_text('')
    if map_name == shared_domains.FIXTURE_MAP:
        if not shared_domains.FIXTURE_FILES:
            shared_domains.FIXTURE_FILES.update(shared_domains.prepare_fixture(args.runtime_root, args.output_dir, args.timeout))
        for relative, content in shared_domains.FIXTURE_FILES.items():
            target = save / 'baseoq4' / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
    cvars = {**ao.BASE, 'r_renderApi': backend, 'fs_game': 'baseoq4', 'fs_savepath': str(save), 'fs_devpath': str(save),
             'r_vkValidation': '1' if backend == 'vulkan' and not args.no_validation else '0', 'r_ignoreGLErrors': '0',
             'r_vkRenderThread': args.render_thread, MULTIPLE: '1', 'com_hiddenWindowCap': '0',
             'g_autoExecAfterMapLoad': 'surface_buffer.cfg', 'g_autoExecAfterMapLoadDelayMs': '500', **(extra or {})}
    for item in args.set:
        name, _, value = item.partition('=')
        cvars[name] = value
    if args.basepath:
        cvars['fs_basepath'] = str(args.basepath)
    (save / 'baseoq4/autoexec.cfg').write_text('\n'.join(assign(cvars)) + '\n')
    (save / 'baseoq4/surface_buffer.cfg').write_text('\n'.join([
        'wait 30', 'god', 'notarget', 'noclip', 'g_stopTime 1',
        *(['setviewpos ' + ' '.join(map(str, pose))] if pose else []), 'wait 30', *body, 'wait 5', 'quit']) + '\n')
    early = [name for name in ('fs_game', 'fs_basepath', 'fs_savepath', 'fs_devpath', 'r_renderApi', 'r_fullscreen', 'r_hiddenWindow',
                               'r_vkValidation', MULTIPLE, 'in_mouse', 's_noSound', 'logFile', 'logFileName')
             if name in cvars]
    exe = next(path for path in runtime.glob('openQ4-client_*') if path.suffix in ('', '.exe'))
    command = [str(exe), *[part for name in early for part in ('+set', name, cvars[name])], '+exec', 'autoexec.cfg', '+map', map_name]
    (save / 'command.json').write_text(json.dumps(command, indent=2))
    start = time.monotonic()
    with (save / 'process.log').open('w') as out:
        process = subprocess.Popen(command, cwd=runtime, stdout=out, stderr=subprocess.STDOUT)
        try:
            code = process.wait(timeout=args.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = 124
    log_path = save / 'baseoq4/logs/openq4.log'
    log = log_path.read_text(errors='replace') if log_path.is_file() else (save / 'process.log').read_text(errors='replace')
    failures = [] if code == 0 else [f'{label}: engine exited {code}']
    errors = [line.strip() for line in log.splitlines() if ERRORS.search(line)]
    failures += [f'{label}: {len(errors)} error lines, first: {errors[0][:240]}'] if errors else []
    return {'save': save, 'seconds': round(time.monotonic() - start, 1), 'log': log, 'failures': failures}


def moved(pose):
    return (pose[0], pose[1] - 1.5, *pose[2:]) if pose else None


def captures(cases, pose, settle: int) -> list[str]:
    body = []
    for name, settings, shifted in cases:
        target = moved(pose) if shifted else pose
        if shifted and name in SETTLE:
            # The capture before this one can end the history on its own. Let
            # it build up again before the camera moves, so only the step
            # itself is measured.
            body += [*assign(settings), 'setviewpos ' + ' '.join(map(str, pose)), 'wait 24'] if pose else ['wait 24']
        body += ['setviewpos ' + ' '.join(map(str, target))] if target else []
        body += [*assign(settings), f'wait {SETTLE.get(name, settle)}', f'echo {marker(name)}', 'surfaceBufferInfo', f'screenshot "screenshots/{name}.tga"']
    return body


def load(result: dict, name: str, mode: str = 'L') -> np.ndarray | None:
    path = result['save'] / f'baseoq4/screenshots/{name}.tga'
    return np.asarray(Image.open(path).convert(mode), dtype=np.float64) if path.is_file() else None


def state(result: dict, name: str) -> str:
    """What surfaceBufferInfo printed right before the capture."""
    return re.split(rf'(?m)^{marker(name)}\s*$', result['log'], maxsplit=1)[-1].strip().split('Wrote ', 1)[0].strip()


def undrawn(result: dict, name: str, history: bool = False) -> list[str]:
    text = state(result, name)
    if not re.match(r'surface buffer: \w+: drawn', text) or (history and 'history on' not in text.split('reflection drawn')[0]):
        return [f'{name}: the view had no surface buffer{" with a history" if history else ""}: {text[:200]!r}']
    return []


def digest(result: dict, name: str) -> str | None:
    path = result['save'] / f'baseoq4/screenshots/{name}.tga'
    return hashlib.sha256(path.read_bytes()).hexdigest() if path.is_file() else None


def run_identity(args, backend: str, pose_name: str) -> dict:
    pose = POSES[pose_name][1]
    body = captures(IDENTITY_CASES, pose, 12)
    # No delay in real time: with a fixed tic every launch then stops the game
    # in the same frame.
    still = {'g_autoExecAfterMapLoadDelayMs': '0'}
    result = launch(args, args.runtime_root, backend, pose_name, f'identity-{backend}-{pose_name}', body, still)
    failures = list(result['failures'])
    hashes = {name: digest(result, name) for name, _, _ in IDENTITY_CASES}
    failures += [f'missing capture {name}' for name, value in hashes.items() if value is None]
    for name, value in hashes.items():
        if name.endswith('-again') and value != hashes[name[:-len('-again')]]:
            failures.append(f'{name} differs from the frame before the buffer was on')
    failures += undrawn(result, 'on-lit') + undrawn(result, 'on-ssr')
    if hashes['on-lit'] == hashes['gtao-lit'] or hashes['on-ssr'] == hashes['on-lit']:
        failures.append('the buffer changed nothing')
    if args.baseline_root:
        # The unmodified runtime has no surface buffer: skip its capture and command.
        plain = [(name, {k: v for k, v in settings.items() if k not in OFF}, shifted)
                 for name, settings, shifted in IDENTITY_CASES if name not in ('on-lit', 'on-ssr')]
        # The unmodified runtime does not always draw one frame the same way
        # twice: on OpenGL a few hundred pixels of a lit frame can round one
        # level differently from launch to launch. A capture passes when some
        # launch of that runtime drew exactly its bytes, so launch it until
        # every capture has been seen or the attempts run out.
        lines = [line for line in captures(plain, pose, 12) if line != 'surfaceBufferInfo']
        seen: dict[str, dict[str, int]] = {name: {} for name, _, _ in plain}
        for attempt in range(args.baseline_launches):
            baseline = launch(args, args.baseline_root, backend, pose_name, f'identity-{backend}-{pose_name}-baseline{attempt}', lines, still)
            failures += baseline['failures']
            for name in seen:
                value = digest(baseline, name) or 'missing'
                seen[name][value] = seen[name].get(value, 0) + 1
            if attempt and all(hashes[name] in seen[name] for name in seen):
                break
        varied = [name for name in seen if len(seen[name]) > 1]
        for name in seen:
            if hashes[name] not in seen[name]:
                before, after = load(baseline, name, 'RGB'), load(result, name, 'RGB')
                detail = 'missing' if before is None or after is None else \
                    f'{int((before != after).any(axis=2).sum())} pixels, up to {int(np.abs(before - after).max())} levels'
                failures.append(f'{name} differs from {attempt + 1} launches of the unmodified runtime ({detail}), '
                                f'which drew it {len(seen[name])} ways')
        return {'seconds': result['seconds'], 'hashes': hashes, 'baselineLaunches': attempt + 1,
                'baselineVaried': varied, 'failures': failures}
    return {'seconds': result['seconds'], 'hashes': hashes, 'failures': failures}


def run_quality(args, backend: str, pose_name: str) -> dict:
    result = launch(args, args.runtime_root, backend, pose_name, f'quality-{backend}-{pose_name}',
                    captures(QUALITY_CASES, POSES[pose_name][1], 16))
    failures = list(result['failures'])
    images = {name: load(result, name) for name, _, _ in QUALITY_CASES}
    missing = [name for name, image in images.items() if image is None]
    if missing:
        return {'failures': failures + [f'missing captures: {", ".join(missing)}']}
    for name, settings, _ in QUALITY_CASES:
        if settings['r_surfaceBuffer'] == '1':
            failures += undrawn(result, name, history=settings['r_gtaoTemporal'] == '1')
    surface, depth = images['surface-reference'], images['reference']
    covered = (surface < 254.5) | (depth < 254.5) | (images['gtao-ultra'] < 254.5) | (images['surface-ultra'] < 254.5)
    band = ao.silhouette_band(images['off']) & covered

    def against(name: str, reference: np.ndarray) -> dict:
        image = images[name]
        return {'meanAbsError': round(float(np.abs(image - reference)[covered].mean()), 3),
                'meanSignedError': round(float((image - reference)[covered].mean()), 3),
                'p95AbsError': round(float(np.percentile(np.abs(image - reference)[covered], 95)), 1),
                'haloDarkening': round(float(np.maximum(reference - image, 0)[band].mean()) if band.any() else 0.0, 3)}

    metrics = {f'{name} vs {label}': against(name, reference)
               for name in ('gtao-quality', 'gtao-ultra', 'surface-quality', 'surface-quality-temporal', 'surface-ultra',
                            'surface-ultra-nomips', 'surface-ultra-own')
               for label, reference in (('surface reference', surface), ('depth reference', depth))}
    metrics['merged against own pass'] = {
        'pixels': int((images['surface-ultra'] != images['surface-ultra-own']).sum()),
        'maxLevels': int(np.abs(images['surface-ultra'] - images['surface-ultra-own']).max())}
    if metrics['merged against own pass']['pixels']:
        failures.append(f'joined passes draw other pixels than separate ones: {metrics["merged against own pass"]}')
    change = {'gtao-quality': 'reference', 'surface-quality': 'surface-reference', 'surface-quality-temporal': 'surface-reference'}
    for name, reference in change.items():
        expected = images[f'{reference}-moved'] - images[reference]
        metrics[f'{name} crawl'] = round(float(np.abs(images[f'{name}-moved'] - images[name] - expected)[covered].mean()), 3)
    metrics['temporal, frame to frame'] = round(float(np.abs(
        images['surface-quality-temporal-next'] - images['surface-quality-temporal'])[covered].mean()), 3)
    # History that outlived its surface would show right after the step.
    for name in ('surface-quality-moved', 'surface-quality-temporal-step', 'surface-quality-temporal-moved'):
        metrics[f'{name} vs its reference'] = round(float(np.abs(images[name] - images['surface-reference-moved'])[covered].mean()), 3)
    if metrics['surface-quality-temporal-step vs its reference'] > metrics['surface-quality-temporal-moved vs its reference'] + 0.5:
        failures.append('a camera step leaves history of other surfaces behind')
    metrics['coveredPixels'], metrics['bandPixels'] = int(covered.sum()), int(band.sum())
    for tier in ('quality', 'ultra'):
        new, old = (metrics[f'{name}-{tier} vs surface reference'] for name in ('surface', 'gtao'))
        if new['meanAbsError'] >= old['meanAbsError']:
            failures.append(f'{tier}: GTAO with bump normals is not closer to their reference than without')
        # Each against the reference of its own normals: the halo is the kernel's.
        halo_old = metrics[f'gtao-{tier} vs depth reference']['haloDarkening']
        if new['haloDarkening'] > halo_old + 0.5:
            failures.append(f'{tier}: silhouettes darken by {new["haloDarkening"]} levels, today {halo_old}')
    if not np.array_equal(images['gtao-quality'], images['gtao-quality-again']):
        failures.append('GTAO after the buffer is not byte-identical to GTAO before')
    return {'seconds': result['seconds'], 'metrics': metrics, 'failures': failures}


def run_reflections(args, backend: str, pose_name: str) -> dict:
    lines = captures(REFLECTIONS, POSES[pose_name][1], 24)
    # The cube is baked from the settled view, right before the capture that first uses it.
    lines.insert(next(i for i, line in enumerate(lines) if marker('surface-rooms') in line) - 1, 'bakeRoomCubes 64 here\nwait 24')
    # No delay in real time, so both backends stop the game in the same frame.
    result = launch(args, args.runtime_root, backend, pose_name, f'reflections-{backend}-{pose_name}', lines,
                    {'g_autoExecAfterMapLoadDelayMs': '0'})
    failures = list(result['failures'])
    images = {name: load(result, name, 'RGB') for name, _, _ in REFLECTIONS}
    missing = [name for name, image in images.items() if image is None]
    if missing:
        return {'failures': failures + [f'missing captures: {", ".join(missing)}']}
    for name in ('surface', 'surface-next', 'surface-full', 'surface-frame', 'surface-moved', 'surface-gtao', 'surface-rooms', 'surface-norooms'):
        text = state(result, name)
        drew = re.search(r'reflection drawn (\d+)x(\d+), history ([^,]+), room cube (\w+)', text)
        if not drew:
            failures.append(f'{name}: no reflections in {text[:300]!r}')
            continue
        if drew.group(3).startswith('on') == (name == 'surface-frame'):
            failures.append(f'{name}: history {drew.group(3)}')
        if (drew.group(4) == 'yes') != (name == 'surface-rooms'):
            failures.append(f'{name}: room cube {drew.group(4)}')
    roughness, kind = images['roughness'][..., 0], images['kind']
    limit = 0.6 * 255.0
    covered = kind.max(axis=2) > 127
    world = covered & (kind[..., 0] < 127)
    # The gun, the sky and what is as rough as the limit; two levels either way are rounding.
    matte = ~world | (roughness > limit + 2)
    past = ~world | (roughness > 0.42 * 255.0 + 2)
    everywhere = np.ones_like(world)
    # Automatic materials are rougher than the smoothest stock guess: at least a tenth of the view counts.
    glossy = world & (roughness < max(0.36 * 255.0 - 2, np.percentile(roughness[world], 10) + 1))

    def change(name: str, against: str, where: np.ndarray) -> dict:
        difference = np.abs(images[name] - images[against]).max(axis=2)[where]
        if not difference.size:
            return {'pixels': 0}
        return {'pixels': int(difference.size), 'changed': int((difference > 0).sum()), 'mean': round(float(difference.mean()), 3),
                'max': int(difference.max())}

    # Against the same presentation without a reflection: on OpenGL r_rendererSSR alone moves some pixels.
    metrics = {'surface, matte': change('surface', 'tail-none', matte), 'presentation alone': change('tail-none', 'plain', everywhere),
               'only polished ones, the rest': change('surface-polished', 'surface-none', past),
               'nothing smooth enough, against no reflections': change('surface-none', 'tail-none', everywhere),
               'surface, glossy': change('surface', 'tail-none', glossy),
               'tail, matte': change('tail', 'plain', matte), 'tail, glossy': change('tail', 'plain', glossy),
               'full against half size': change('surface-full', 'surface', world),
               'frame to frame': change('surface-next', 'surface', world),
               'one frame against history': change('surface-frame', 'surface', world),
               'after a step': change('surface-step', 'surface-frame-moved', world),
               'settled after a step': change('surface-moved', 'surface-frame-moved', world),
               'room cubes': change('surface-rooms', 'surface-norooms', world),
               'glass with a room cube': change('glass-rooms', 'glass', everywhere),
               'reflecting pixels, screen only': int((images['alone'].max(axis=2) > 0).sum()),
               'reflecting pixels, with a room cube': int((images['alone-rooms'].max(axis=2) > 0).sum())}
    for name in ('surface, matte', 'only polished ones, the rest', 'nothing smooth enough, against no reflections'):
        if metrics[name].get('changed'):
            failures.append(f'reflections on matte surfaces: {name}: {metrics[name]}')
    if not metrics['surface, glossy'].get('changed'):
        failures.append('polished surfaces reflect nothing')
    if metrics['room cubes'].get('changed') is None or metrics['room cubes']['changed'] == 0:
        failures.append('the room cube shows nowhere')
    # The windows on the left of storage2; the other views have no such glass.
    if pose_name == 'storage2' and not metrics['glass with a room cube']['changed']:
        failures.append('glass does not take the room cube')
    for name in ('tail', 'plain'):
        if digest(result, name) != digest(result, f'{name}-again'):
            failures.append(f'{name} after the reflections is not byte-identical to {name} before')
    return {'seconds': result['seconds'], 'metrics': metrics, 'failures': failures, 'images': images}


def compare_reflections(gl: dict, vk: dict) -> dict:
    """The backends' difference with reflections beside what it is without."""
    report = {}
    for name in ('plain', 'surface', 'surface-full', 'alone', 'surface-rooms'):
        difference = np.abs(gl['images'][name] - vk['images'][name]).max(axis=2)
        report[name] = {'mean': round(float(difference.mean()), 3), 'p99': round(float(np.percentile(difference, 99)), 1)}
    limit = report['plain']['mean'] + 0.5
    return {'metrics': report, 'failures': [f'{name}: the backends differ by {report[name]["mean"]} levels, {report["plain"]["mean"]} without'
                                            for name in ('surface', 'surface-full', 'surface-rooms') if report[name]['mean'] > limit]}


def run_automatic(args, backend: str, pose_name: str) -> dict:
    result = launch(args, args.runtime_root, backend, pose_name, f'automatic-{backend}-{pose_name}',
                    captures(AUTOMATIC_CASES, POSES[pose_name][1], 24), {'g_autoExecAfterMapLoadDelayMs': '0'})
    failures = list(result['failures'])
    images = {name: load(result, name, 'RGB') for name, _, _ in AUTOMATIC_CASES}
    missing = [name for name, image in images.items() if image is None]
    if missing:
        return {'failures': failures + [f'missing captures: {", ".join(missing)}']}
    native = {name: int((re.search(r'native PBR (\d+)', state(result, name)) or [0, -1])[1]) for name in images}
    changed = {name: int((np.abs(images[a] - images[b]).max(axis=2) > 0).sum())
               for name, a, b in (('roughness', 'roughness', 'stock-roughness'), ('metalness', 'metalness', 'stock-metalness'),
                                  ('bent normals', 'bent', 'straight'))}
    occluded = float((images['occlusion'] < 250).any(axis=2).mean())
    if native['roughness'] <= native['stock-roughness']:
        failures.append(f'the buffer knows no automatic material: {native}')
    failures += [f'automatic materials leave the {name} alone' for name, pixels in changed.items() if not pixels]
    if occluded < 0.01:
        failures.append('the occlusion view shows no occlusion')
    return {'seconds': result['seconds'], 'metrics': {'native surfaces': native, 'changed pixels': changed, 'occluded share': round(occluded, 4)},
            'failures': failures, 'images': images}


def compare_automatic(gl: dict, vk: dict) -> dict:
    """The stored material must not depend on the backend: automatic ones differ no more than stock ones."""
    report = {}
    for name in ('stock-roughness', 'roughness', 'stock-metalness', 'metalness', 'reflections', 'occlusion', 'bent', 'straight'):
        difference = np.abs(gl['images'][name] - vk['images'][name]).max(axis=2)
        report[name] = {'mean': round(float(difference.mean()), 3), 'share past 4 levels': round(float((difference > 4).mean()), 5)}
    return {'metrics': report, 'failures': [
        f'{name}: the backends store {report[name]["mean"]} levels apart, {report["stock-" + name]["mean"]} without automatic materials'
        for name in ('roughness', 'metalness') if report[name]['mean'] > report['stock-' + name]['mean'] + 0.5]}


def run_lifecycle(args, backend: str, pose_name: str) -> dict:
    pose = POSES[pose_name][1]
    body = assign(SURFACE)
    for name, commands in LIFECYCLE:
        place = POSES['hub2'][1] if name == 'other-map' else pose
        body += [*commands, 'wait 30', *(['setviewpos ' + ' '.join(map(str, place))] if place else []), 'wait 30',
                 f'echo {marker(name)}', 'surfaceBufferInfo', f'screenshot "screenshots/{name}.tga"']
    result = launch(args, args.runtime_root, backend, pose_name, f'lifecycle-{backend}-{pose_name}-rt{args.render_thread}', body)
    failures = list(result['failures'])
    first = load(result, 'first', 'RGB')
    report = {}
    for name, _ in LIFECYCLE:
        image = load(result, name, 'RGB')
        if image is None or first is None:
            failures.append(f'missing capture {name}')
            continue
        report[name] = {'size': image.shape[1::-1], 'state': state(result, name).split('\n')}
        if name in ('msaa', 'msaa-live') and ', own depth' not in state(result, name):
            failures.append(f'{name}: the scene is not multisampled: {state(result, name)[:300]!r}')
        if 'r_rendererModernVisible=1' in args.set and ': modern-visible-path, 0 bytes' in state(result, name):
            # The modern path owns this view: it has no classic depth prepass to fill the buffer in.
            report[name]['owner'] = 'modern path'
        elif name != 'off':
            failures += undrawn(result, name, history=True)
            cube = 'none' if name == 'other-map' else 'yes'
            if f', history on, room cube {cube}' not in state(result, name):
                failures.append(f'{name}: no reflections with a history and room cube {cube}: {state(result, name)[:300]!r}')
        elif 'drawn' in state(result, name) or ' 0 bytes' not in state(result, name):
            failures.append(f'{name}: the buffer kept its images: {state(result, name)[:200]!r}')
        if name in ('restart', 'resized', 'unscaled', 'msaa-live-off', 'on', 'taa-off'):
            kept = [re.search(r', (\d+) bytes', state(result, which)) for which in ('first', name)]
            if not all(kept) or kept[0].group(1) != kept[1].group(1):
                failures.append(f'{name}: the buffer keeps other images than at first: {state(result, name)[:120]!r}')
            difference = float(np.abs(image - first).mean()) if image.shape == first.shape else 255.0
            report[name]['meanAbsAgainstFirst'] = round(difference, 3)
            if difference > 1.0:
                failures.append(f'{name}: the frame differs from the first by {difference:.2f} levels on average')
    return {'seconds': result['seconds'], 'frames': report, 'failures': failures}


def run_motion(args, backend: str, pose_name: str) -> dict:
    """A crowd in Air Defense 1 whatever the pose: the clock runs, stops for the captures and runs again."""
    views = ('9400 -6700 72 0 90 0', '9400 -6700 72 0 270 0')
    body = [*crowd(), 'g_stopTime 0', 'wait 30']
    for index, view in enumerate(views):
        for name, settings, frames in MOTION:
            body += [*assign(settings),
                     # The clock stops one frame before the capture: its history comes from moving frames.
                     *([f'setviewpos {view}', 'g_stopTime 0', f'wait {frames}', 'g_stopTime 1', 'wait 1'] if name.endswith('running') else [f'wait {frames}']),
                     f'echo {marker(f"{name}-{index}")}', 'surfaceBufferInfo', f'screenshot "screenshots/{name}-{index}.tga"']
    result = launch(args, args.runtime_root, backend, 'airdefense1', f'motion-{backend}-rt{args.render_thread}', body,
                    {'com_fixedTic': '4'})  # four game frames a picture, so the crowd moves far enough to leave a trail
    failures, metrics = list(result['failures']), {}
    for index in range(len(views)):
        images = {name: load(result, f'{name}-{index}', 'RGB') for name, _, _ in MOTION}
        missing = [name for name, image in images.items() if image is None]
        if missing:
            failures.append(f'view {index}: missing captures: {", ".join(missing)}')
            continue
        failures += undrawn(result, f'running-{index}', history=True)
        # On Vulkan the levels always come from one dispatch.
        for name, built in (('single', 'in one dispatch'), ('single-own', 'one by one' if backend == 'gl' else 'in one dispatch')):
            if f'depth levels 4 {built}' not in state(result, f'{name}-{index}'):
                failures.append(f'view {index}: {name}: the depth levels were not built {built}: {state(result, f"{name}-{index}")[:400]!r}')
        moving = int((re.search(r'moving (\d+)', state(result, f'running-{index}')) or [0, 0])[1])
        # The kind view: still surfaces green, moving ones blue. A trail stands on the still ones
        # beside those; the moving ones have no history and change with the pattern of the frame.
        beside, moved = {}, {}
        for name in TRAILS:
            kind = images[f'{name}-kind']
            moved[name] = (kind[..., 2] > 127) & (kind[..., 1] < 127)
            wide = {reach: moved[name] for reach in (2, 12)}
            for reach in wide:
                for axis in (0, 1):
                    wide[reach] = np.logical_or.reduce([np.roll(wide[reach], shift, axis) for shift in range(-reach, reach + 1)])
            beside[name] = wide[12] & ~wide[2]
        everywhere = np.ones(images['single'].shape[:2], bool)

        def change(name: str, against: str, where: np.ndarray) -> float:
            return round(float(np.abs(images[name] - images[against]).max(axis=2)[where].mean()), 3) if where.any() else 0.0

        metrics[f'view {index}'] = row = {
            'moving surfaces': moving, 'pixels beside moving ones': {name: int(where.sum()) for name, where in beside.items()},
            **{f'{name}, {what} against settled': change(f'{name}-{what}', f'{name}-settled', beside[name]) for name in TRAILS for what in ('running', 'single')},
            **{f'{name}, {what} against settled, moving': change(f'{name}-{what}', f'{name}-settled', moved[name]) for name in TRAILS for what in ('running', 'single')},
            'buffer against none': change('single', 'off', everywhere),
            'lit smoke': change('off', 'off-smoke', everywhere), 'shadow maps': change('off', 'off-shadow', everywhere)}
        if moving < 10 or min(where.mean() for where in beside.values()) < 0.01:
            failures.append(f'view {index}: no crowd in view: {row}')
        # What history is for: closer to the settled frame than one frame alone. Without the clamp
        # to the frame around it the reflections in the first view end up twice as far.
        failures += [f'view {index}: the history of {name} trails what moves: {row}' for name in TRAILS
                     if row[f'{name}, running against settled'] > row[f'{name}, single against settled'] + 0.05]
        # The pattern alone moves the occlusion on the monsters by 1.1 to 1.5 levels, history of another place by 2.7.
        if row['occlusion, running against settled, moving'] > 2.0:
            failures.append(f'view {index}: moving surfaces took history: {row}')
        # Smoke stands in the second view alone.
        failures += [f'view {index}: {name}: nothing changed' for name in ('buffer against none', 'shadow maps', *(['lit smoke'] if index else []))
                     if not row[name]]
        for name, other in (('single', 'single-again'), ('single', 'single-own'), ('single', 'on-again'), ('off', 'off-again')):
            if digest(result, f'{name}-{index}') != digest(result, f'{other}-{index}'):
                failures.append(f'view {index}: {other} differs from {name}: mean {change(name, other, everywhere)} levels')
    return {'seconds': result['seconds'], 'metrics': metrics, 'failures': failures}


def run_levels(args, backend: str, pose_name: str) -> dict:
    cases = [(f'{name}{suffix}', {**settings, 'r_surfaceBufferMerge': merge}, False)
             for name, settings in LEVELS.items() for suffix, merge in (('', '1'), ('-own', '0'))]
    result = launch(args, args.runtime_root, backend, pose_name, f'levels-{backend}-{pose_name}', captures(cases, POSES[pose_name][1], 8), ODD_SIZE)
    failures, pictures = list(result['failures']), set()
    for name, settings, _ in cases:
        image = load(result, name, 'RGB')
        if image is None or image.shape[1::-1] != (1366, 790):
            failures.append(f'{name}: {"no capture" if image is None else image.shape[1::-1]}')
            continue
        built = 'one by one' if backend == 'gl' and settings['r_surfaceBufferMerge'] == '0' else 'in one dispatch'
        if f'depth levels 4 {built}' not in state(result, name):
            failures.append(f'{name}: the depth levels were not built {built}: {state(result, name)[:400]!r}')
    for name in LEVELS:
        joined, own = load(result, name, 'RGB'), load(result, f'{name}-own', 'RGB')
        pictures.add(digest(result, name))
        if joined is not None and own is not None and not np.array_equal(joined, own):
            failures.append(f'{name}: joined and separate passes differ in {int((joined != own).any(axis=2).sum())} pixels')
    if len(pictures) != len(LEVELS):
        failures.append(f'only {len(pictures)} of {len(LEVELS)} views show something of their own')
    return {'seconds': result['seconds'], 'views': len(pictures), 'failures': failures}


def run_cost(args, backend: str, pose_name: str) -> dict:
    body = ['r_rendererMetrics 0', 'wait 60']
    for name, settings in COST_CASES * args.rounds:
        body += [*assign(settings), 'wait 30', 'r_rendererGpuTimers 1', 'r_rendererMetrics 1',
                 f'echo {marker(name)}', *(['r_vkGpuPhaseProfile 150'] if backend == 'vulkan' else []), 'wait 170',
                 'rendererBenchmarkCapture', 'r_rendererMetrics 0', 'surfaceBufferInfo', 'wait 4']
    args.no_validation = True
    width, _, height = args.size.partition('x')
    result = launch(args, args.runtime_root, backend, pose_name, f'cost-{backend}-{pose_name}', body,
                    {'r_customWidth': width, 'r_customHeight': height, 'r_windowWidth': width, 'r_windowHeight': height,
                     'r_ignoreGLErrors': '1', 'com_fixedTic': '0'})
    frames: dict[str, list[float]] = {}
    levels: dict[str, set[str]] = {}
    phases: dict[str, dict[str, list[float]]] = {}
    current = None
    for line in result['log'].splitlines():
        begin = re.match(r'^SURFACE_(\S+)$', line.strip())
        if begin:
            current = begin.group(1).replace('_', '-')
        elif current:
            phase = re.match(r'^Vulkan GPU phase=(\S+) samples=(\d+) mean_us=([0-9.]+)', line.strip())
            if phase and int(phase.group(2)) and phase.group(1).startswith(('surface', 'ssao', 'worldDepth', 'worldView', 'post')):
                phases.setdefault(current, {}).setdefault(phase.group(1), []).append(float(phase.group(3)))
            timing = re.search(r'OPENQ4_FRAME_TIMING_V1.*?\bgpuP50Us=(\d+)', line)
            if timing:
                frames.setdefault(current, []).append(float(timing.group(1)))
            built = re.search(r'depth levels 4 (one by one|in one dispatch)', line)
            if built:
                levels.setdefault(current, set()).add(built.group(1))
    # A driver that draws the levels one by one gives timings of something else.
    failures = [f'{name}: depth levels built {levels.get(name)}, not {built}'
                for name, built in (('surface', 'in one dispatch'), ('surface-own', 'one by one' if backend == 'gl' else 'in one dispatch'))
                if levels.get(name) != {built}]
    return {'seconds': result['seconds'], 'size': args.size,
            'gpuP50Us': frames,
            'phaseMeanUs': {name: {phase: round(statistics.median(values), 1) for phase, values in table.items()}
                            for name, table in phases.items()},
            'failures': result['failures'] + failures}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--runtime-root', type=Path, default=ROOT / '.install')
    parser.add_argument('--baseline-root', type=Path, help='an unmodified runtime for the identity case')
    parser.add_argument('--baseline-launches', type=int, default=5, help='most launches of the unmodified runtime per pose')
    parser.add_argument('--basepath', type=Path, help='Quake 4 install; the engine finds its own when omitted')
    parser.add_argument('--output-dir', type=Path, required=True)
    parser.add_argument('--case', choices=('identity', 'quality', 'reflections', 'automatic', 'lifecycle', 'motion', 'levels', 'cost'), required=True)
    parser.add_argument('--api', choices=('gl', 'vk'), nargs='+', default=['gl', 'vk'])
    parser.add_argument('--pose', choices=tuple(POSES), nargs='+', default=['storage2'])
    parser.add_argument('--render-thread', default='0', help='r_vkRenderThread')
    parser.add_argument('--no-validation', action='store_true')
    parser.add_argument('--set', action='append', default=[], metavar='CVAR=VALUE')
    parser.add_argument('--size', default='2560x1440', help='window of the cost case')
    parser.add_argument('--rounds', type=int, default=2, help='passes over the cost settings')
    parser.add_argument('--timeout', type=int, default=600)
    args = parser.parse_args()
    args.output_dir = args.output_dir.resolve()
    args.runtime_root = args.runtime_root.resolve()
    if args.baseline_root:
        args.baseline_root = args.baseline_root.resolve()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    run = {'identity': run_identity, 'quality': run_quality, 'reflections': run_reflections,
           'automatic': run_automatic, 'lifecycle': run_lifecycle, 'motion': run_motion, 'levels': run_levels, 'cost': run_cost}[args.case]
    report, failures = {}, []
    for pose in args.pose:
        verdicts = {}
        for api in args.api:
            verdicts[api] = run(args, {'gl': 'gl', 'vk': 'vulkan'}[api], pose)
        compare = {'reflections': compare_reflections, 'automatic': compare_automatic}.get(args.case)
        if compare and all('images' in verdicts.get(api, {}) for api in ('gl', 'vk')):
            verdicts['gl against vk'] = compare(verdicts['gl'], verdicts['vk'])
        for api, verdict in verdicts.items():
            verdict.pop('images', None)
            report[f'{args.case}/{pose}/{api}'] = verdict
            failures += [f'{pose}/{api}: {failure}' for failure in verdict['failures']]
            print(f'{args.case} {pose}/{api}: {json.dumps(verdict, indent=1, default=str)}', flush=True)
    (args.output_dir / f'{args.case}.json').write_text(json.dumps(report, indent=2, default=str))
    print('Failures: ' + ('none' if not failures else '\n  '.join(['', *failures])))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
