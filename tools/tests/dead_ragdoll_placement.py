#!/usr/bin/env python3
"""A script cannot drag the running ragdoll of a dead monster (#325).

Network 2's boss script sets the Tower Guard's origin on every frame of his
crash landing. Killed in it, he was still placed every frame, which woke his
ragdoll each time: with corpses that stay, he lay on the roof and wiggled for
good. The two handlers run here as they are. The contracts below them hold who
gets the rule: monsters only, and only through the script events.
"""
from __future__ import annotations
import argparse
import os
from pathlib import Path
import shutil
import subprocess

from awakening_gameplay_contract import function_body
from campaign_runtime import ROOT, task_path

GAME = ROOT/'src/game'
EVENTS = ('SetOrigin', 'SetWorldOrigin')


def check_contracts(ai: str, entity: str) -> None:
    table = ai[ai.index('CLASS_DECLARATION( idActor, idAI )'):]
    table = ''.join(table[:table.index('END_CLASS')].split())
    for event in EVENTS:
        if f'EVENT(EV_{event},idAI::Event_{event})' not in table:
            raise AssertionError(f'idAI does not answer {event} itself')
        # items, movers, vehicles and players keep the unconditional move
        body = function_body(entity, f'void idEntity::Event_{event}(', 'Entity.cpp')
        if 'if' in body or body.count('SetOrigin(') != 1:
            raise AssertionError(f'idEntity::Event_{event} must always move the entity')
    others = [path for path in GAME.rglob('*.cpp') if path.name not in ('Entity.cpp', 'AI_events.cpp')
              and any(f'EVENT( EV_{event},' in path.read_text(encoding='utf-8-sig', errors='replace') for event in EVENTS)]
    if others:
        raise AssertionError(f'another class overrides the placement events: {others}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, default=ROOT/'.tmp/dead-ragdoll-placement')
    output = task_path(parser.parse_args().output)
    output.mkdir(parents=True, exist_ok=True)
    compiler = shutil.which('clang++') or shutil.which('g++')
    if not compiler:
        raise RuntimeError('clang++ or g++ required')
    ai = (GAME/'ai/AI_events.cpp').read_text(encoding='utf-8-sig')
    check_contracts(ai, (GAME/'Entity.cpp').read_text(encoding='utf-8-sig'))
    fixture = (ROOT/'tools/tests/native/DeadRagdollPlacement.cpp').read_text(encoding='utf-8')
    for mark, event in zip(('// @LOCAL@', '// @WORLD@'), EVENTS):
        fixture = fixture.replace(mark, function_body(ai, f'void idAI::Event_{event}(', 'AI_events.cpp'))
    projection = output/'placement.cpp'
    projection.write_text(fixture, encoding='utf-8')
    binary = output/('placement.exe' if os.name == 'nt' else 'placement')
    env = {**os.environ, 'TMP': str(output), 'TEMP': str(output), 'TMPDIR': str(output)}
    build = subprocess.run([compiler, '-std=c++17', '-O1', '-Wall', '-Wextra', '-Werror', str(projection), '-o', str(binary)],
                           cwd=output, env=env, text=True, capture_output=True)
    if build.returncode:
        raise SystemExit(build.stdout+build.stderr)
    raise SystemExit(subprocess.run([str(binary)], cwd=output, env=env).returncode)


if __name__ == '__main__':
    main()
