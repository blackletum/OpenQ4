#!/usr/bin/env python3
"""Run the production idPhysics_Monster::Evaluate on moving pushers (#326).

A marine that dropped onto Nexus Core's descending lift stopped in the world
frame. The first push then read as an upward velocity, so it hopped, landed and
hopped again, never counted as on the ground, and held its drop pose until the
scripted jump gave up. A marine on a lamp bound to the lift did the same, since
that carries nobody. The methods run here as they are and without the rules,
which must bring the fault back.
"""
from __future__ import annotations
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from awakening_gameplay_contract import function_body
from campaign_runtime import ROOT, task_path

SOURCE = ROOT/'src/game/physics/Physics_Monster.cpp'
RULE = '\tif ( !current.onGround && !fly && !forceDeltaMove && gravityNormal != vec3_zero ) {'
# The landing rule adds nothing to the campaign save or the state that carries it.
SAVED = ('state.atRest', 'state.onGround', 'state.origin', 'state.velocity', 'state.localOrigin',
         'state.pushVelocity', 'state.lastPushVelocity')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT/'.tmp/monster-pusher-landing')
    output = task_path(parser.parse_args().output)
    output.mkdir(parents=True, exist_ok=True)
    compiler = shutil.which('clang++') or shutil.which('g++')
    if not compiler:
        raise RuntimeError('clang++ or g++ required')
    source = SOURCE.read_text(encoding='utf-8-sig')
    for signature, call in (('void idPhysics_Monster_SavePState(', 'savefile->Write'),
                            ('void idPhysics_Monster_RestorePState(', 'savefile->Read')):
        lines = [line.split('(')[1].split(')')[0].strip()
                 for line in function_body(source, signature, SOURCE.name).splitlines() if call in line]
        if tuple(lines) != SAVED:
            raise AssertionError(f'{signature} changed the saved monster state: {lines}')

    evaluate = function_body(source, 'bool idPhysics_Monster::Evaluate(', SOURCE.name)
    bodies = {mark: function_body(source, signature, SOURCE.name) for mark, signature in {
        '// @SINKING@': 'int idPhysics_Monster::SinkingBoundFloor(',
        '// @FOLLOW@': 'void idPhysics_Monster::FollowBoundFloor(',
        '// @SETDELTA@': 'void idPhysics_Monster::SetDelta('}.items()}
    if evaluate.count(RULE) != 1:
        raise AssertionError('idPhysics_Monster::Evaluate lost the landing rule (#326)')
    start = evaluate.index(RULE)
    end = evaluate.index('\n\t}\n', start) + len('\n\t}\n')
    fixture = (ROOT/'tools/tests/native/MonsterPusherLanding.cpp').read_text(encoding='utf-8')
    for mark, body in bodies.items():
        fixture = fixture.replace(mark, body)
    projection = output/'landing.cpp'
    projection.write_text(fixture.replace('// @WITH_RULE@', evaluate)
                          .replace('// @WITHOUT_RULE@', evaluate[:start]+evaluate[end:]), encoding='utf-8')
    binary = output/('landing.exe' if os.name == 'nt' else 'landing')
    env = {**os.environ, 'TMP': str(output), 'TEMP': str(output), 'TMPDIR': str(output)}
    build = subprocess.run([compiler, '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', '-ffp-contract=off',
                            str(projection), '-o', str(binary)], cwd=output, env=env, text=True, capture_output=True)
    if build.returncode:
        raise SystemExit(build.stdout+build.stderr)
    raise SystemExit(subprocess.run([str(binary)], cwd=output, env=env).returncode)


if __name__ == '__main__':
    main()
