#!/usr/bin/env python3
"""Run vkParallelRecordBench in a real map and check what it writes (VK-09).

    python tools/tests/renderer_vulkan_parallel_record_bench.py --self-test
    python tools/tests/renderer_vulkan_parallel_record_bench.py \\
        [--runtime .install] [--basepath <Quake 4>] [--out .tmp/parallel-record-bench] \\
        [--repeats 3] [--draws 512,1024,2048] [--workers 2,4,8] [--iterations 64] [--validate]
    python tools/tests/renderer_vulkan_parallel_record_bench.py --check <game folder of a finished run>

The command repeats the draw lists the view really records to each draw count
and records them with each number of workers into command buffers that are never
submitted. The scene is frozen, and a capture before and after the requests must
be the same picture.

Fails on a missing, malformed or implausible result, a console error or a
changed picture. Speed is printed and never fails: the numbers belong to one
machine, and lavapipe records to memory without a driver in between.

--check judges the bench*.json files (and the log and captures, if they are
there) of a run that something else launched, with the same --draws and
--workers.

The client runs with a hidden window; on a system without a display, start this
under xvfb-run. Needs Quake 4's own paks (--basepath or OPENQ4_QUAKE4_BASEPATH).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = "openq4-vulkan-record-bench-1"
PASSES = ("shproj", "shpoint", "depth", "inter")
ROW_TIMES = ("p50Us", "p95Us", "minUs", "busyUs", "longestUs", "nsPerDraw", "speedup")
BASEPATHS = (r"E:\SteamLibrary\steamapps\common\Quake 4", r"C:\Program Files (x86)\Steam\steamapps\common\Quake 4",
             "~/.steam/steam/steamapps/common/Quake 4", "~/.local/share/Steam/steamapps/common/Quake 4", "/usr/local/games/quake4", "/usr/share/games/quake4")
LOG_ERROR = re.compile(r"VUID-|SYNC-HAZARD|Validation Error|VK_ERROR_|^ERROR:|FATAL|unknown command", re.I | re.M)
# Lists of every pass: shadow maps for both kinds of light, drawn anew each
# frame, and lights drawn one by one instead of from clusters.
SCENE_CVARS = {"r_useShadowMap": "1", "r_shadowMapPointLights": "1", "r_shadowMapStaticCache": "0", "r_vkClusteredForwardPlus": "0", "r_vkParallelRecord": "1"}


def finite(value: object) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def check(report: dict, draws: list[int], workers: list[int]) -> list[str]:
    """The rules one result file has to keep."""
    bad: list[str] = []
    if report.get("schema") != SCHEMA:
        return [f"schema is {report.get('schema')!r}"]
    if not isinstance(report.get("device"), str) or not report["device"]:
        bad.append("no device name")
    if not isinstance(report.get("recordingThreads"), int) or report["recordingThreads"] < 2:
        bad.append(f"recordingThreads {report.get('recordingThreads')!r}")
    for table in ("forkJoinUs", "forkJoinAwakeUs"):
        fork_join = report.get(table, {})
        for count in workers:
            if not finite(fork_join.get(str(count))) or fork_join[str(count)] <= 0:
                bad.append(f"{table} of {count} workers is {fork_join.get(str(count))!r}")
    passes = {entry.get("pass"): entry for entry in report.get("passes", [])}
    if sorted(passes) != sorted(PASSES):
        bad.append(f"passes {sorted(map(str, passes))}")
    measured = [entry for entry in passes.values() if entry.get("state") == "measured"]
    if not measured:
        bad.append("no pass was measured")
    for entry in passes.values():
        name = entry.get("pass")
        if entry.get("state") not in ("measured", "no-list"):
            bad.append(f"{name}: state {entry.get('state')!r}")
        if entry.get("state") != "measured":
            continue
        if entry.get("sourceItems", 0) < 1 or entry.get("itemBytes", 0) < 1:
            bad.append(f"{name}: source list of {entry.get('sourceItems')} items, {entry.get('itemBytes')} bytes each")
        if not finite(entry.get("executeUs")) or entry["executeUs"] < 0:
            bad.append(f"{name}: executeUs {entry.get('executeUs')!r}")
        rows = {(row.get("draws"), row.get("workers")): row for row in entry.get("rows", [])}
        if sorted(rows) != sorted((d, w) for d in draws for w in [1, *workers]) or len(rows) != len(entry["rows"]):
            bad.append(f"{name}: rows {sorted(rows)}")
            continue
        for key, row in rows.items():
            if not all(finite(row.get(field)) and row[field] > 0 for field in ROW_TIMES):
                bad.append(f"{name} {key}: {row}")
            elif not row["minUs"] <= row["p50Us"] <= row["p95Us"]:
                bad.append(f"{name} {key}: minimum, median and 95th percentile out of order")
            # The slowest command buffer is part of the wall time and of the sum.
            elif row["longestUs"] > row["p95Us"] * 1.01 or row["longestUs"] > row["busyUs"] * 1.01:
                bad.append(f"{name} {key}: one command buffer took longer than all of them")
        # More draws are more work, whatever the machine does next to it.
        if not bad and len(draws) > 1:
            small, large = rows[(min(draws), 1)], rows[(max(draws), 1)]
            if large["minUs"] <= small["minUs"]:
                bad.append(f"{name}: {max(draws)} draws recorded no slower than {min(draws)}")
        for table, keys in (("breakEvenDraws", workers), ("serialFraction", draws)):
            if sorted(entry.get(table, {})) != sorted(map(str, keys)) or not all(finite(v) and v >= -1 for v in entry[table].values()):
                bad.append(f"{name}: {table} {entry.get(table)}")
    return bad


def spread(reports: list[dict]) -> list[tuple[str, int, int, float, float, float]]:
    """(pass, draws, workers, median of the runs' p50, their relative spread, speedup) per row."""
    table: dict[tuple[str, int, int], list[tuple[float, float]]] = {}
    for report in reports:
        for entry in report["passes"]:
            for row in entry["rows"]:
                table.setdefault((entry["pass"], row["draws"], row["workers"]), []).append((row["p50Us"], row["speedup"]))
    out = []
    for key, values in table.items():
        times = sorted(value[0] for value in values)
        middle = times[len(times) // 2]
        out.append((*key, middle, (times[-1] - times[0]) / middle, sorted(value[1] for value in values)[len(values) // 2]))
    return out


def default_basepath() -> str:
    env = os.environ.get("OPENQ4_QUAKE4_BASEPATH")
    if env:
        return env
    for candidate in BASEPATHS:
        path = Path(candidate).expanduser()
        if (path / "q4base").is_dir():
            return str(path)
    return ""


def run(args: argparse.Namespace) -> int:
    clients = [p for p in sorted(args.runtime.resolve().glob("openQ4-client_*")) if p.suffix in ("", ".exe")]
    if not clients:
        print(f"no openQ4 client in {args.runtime}", file=sys.stderr)
        return 2
    if not args.basepath or not (Path(args.basepath) / "q4base").is_dir():
        print("no Quake 4 installation: pass --basepath or set OPENQ4_QUAKE4_BASEPATH", file=sys.stderr)
        return 2
    home = args.out.resolve()
    shutil.rmtree(home, ignore_errors=True)
    game = home / "baseoq4"
    (game / "logs").mkdir(parents=True)
    lines = ["wait 60", "god", "notarget", "noclip", "g_showHud 0", "wait 30"]
    lines += [f"setviewpos {args.view}"] if args.view else []
    lines += ["waitMsec 1500", "g_stopTime 1", "wait 30", "screenshot screenshots/before.tga", "wait 3"]
    for index in range(args.repeats):
        lines += [f"vkParallelRecordBench all {args.draws} {args.workers} {args.iterations} bench{index}.json", "wait 5"]
    lines += ["wait 30", "screenshot screenshots/after.tga", "wait 5", "quit"]
    (game / "recordbench.cfg").write_text("\n".join(lines) + "\n", encoding="ascii")
    width, height = args.size.split("x")
    cvars = {
        "fs_basepath": args.basepath, "fs_savepath": str(home), "fs_homepath": str(home), "fs_devpath": str(home),
        "logFile": "2", "logFileName": "logs/openq4.log", "developer": "1", "s_noSound": "1", "in_mouse": "0", "in_joystick": "0", "in_nograb": "1",
        "win_allowMultipleInstances" if os.name == "nt" else "sys_allowMultipleInstances": "1",
        "com_skipLoadingContinue": "1", "com_loadingContinueAutoAdvance": "1", "com_skipLogoVideos": "1", "com_allowConsole": "1",
        "g_autoSkipCinematics": "1", "g_autoScreenshot": "0", "sv_cheats": "1", "net_allowCheats": "1", "si_pure": "0", "net_ip": "127.0.0.1", "net_enableIPv6": "0",
        "r_renderApi": "vulkan", "r_fullscreen": "0", "r_fullscreenDesktop": "0", "r_borderless": "0", "r_borderlessDefaultMigrated": "1",
        "r_hiddenWindow": "1", "com_hiddenWindowCap": "0", "r_mode": "-1", "r_customWidth": width, "r_customHeight": height, "r_windowWidth": width, "r_windowHeight": height,
        "r_swapInterval": "0", "com_maxfps": "0", "com_performancePreset": args.preset,
        "g_autoExecAfterMapLoad": "recordbench.cfg", "g_autoExecAfterMapLoadDelayMs": "0", **SCENE_CVARS,
    }
    if args.validate:
        cvars["r_vkValidation"] = "1"
    cvars.update(item.split("=", 1) for item in args.set)
    command = [str(clients[0])]
    for name, value in cvars.items():
        command += ["+set", name, value]
    command += ["+map", args.map]
    with (home / "console.log").open("wb") as console:
        process = subprocess.Popen(command, cwd=clients[0].parent, stdin=subprocess.DEVNULL, stdout=console, stderr=subprocess.STDOUT,
                                   creationflags=subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0)
        try:
            code: object = process.wait(args.timeout)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            code = "timeout"
    return judge(game, args, args.repeats, [] if code == 0 else [f"the client ended with {code}"])


def judge(game: Path, args: argparse.Namespace, repeats: int, bad: list[str]) -> int:
    """Print and check what a run left in its game folder; repeats 0 takes the files that are there."""
    draws = sorted(set(map(int, args.draws.split(","))))
    workers = sorted(set(map(int, args.workers.split(","))) - {1})
    log_path = game / "logs/openq4.log"
    log = log_path.read_text(encoding="latin-1", errors="replace") if log_path.is_file() else ""
    bad += [f"log: {line[:200]}" for line in dict.fromkeys(line for line in log.splitlines() if LOG_ERROR.search(line))]
    if args.validate and "validation enabled" not in log.lower():
        bad.append("the validation layer did not start")
    reports = []
    paths = [game / f"bench{index}.json" for index in range(repeats)] or sorted(game.glob("bench*.json"))
    if not paths:
        bad.append(f"no result in {game}")
    for path in paths:
        try:
            reports.append(json.loads(path.read_text(encoding="utf-8")))
        except (OSError, ValueError) as error:
            bad.append(f"{path.name}: {error}")
            continue
        bad += [f"{path.name}: {problem}" for problem in check(reports[-1], draws, workers)]
    shots = [game / "screenshots" / f"{name}.tga" for name in ("before", "after")]
    if repeats and not all(shot.is_file() for shot in shots):
        bad.append("a capture is missing")
    elif all(shot.is_file() for shot in shots) and shots[0].read_bytes() != shots[1].read_bytes():
        bad.append("the benchmark changed the picture")
    good = [report for report in reports if report.get("schema") == SCHEMA]
    if good:
        first = good[0]
        print(f"{first.get('device')}: {first.get('recordingThreads')} recording threads, fork and join {first.get('forkJoinUs')} us, with the workers awake {first.get('forkJoinAwakeUs')} us")
        print(f"{'pass':8} {'draws':>6} {'workers':>7} {'p50 us':>9} {'spread':>7} {'speedup':>7}")
        for name, count, worker, middle, wide, speedup in spread(good):
            print(f"{name:8} {count:6} {worker:7} {middle:9.1f} {wide:7.1%} {speedup:7.2f}")
        for entry in first.get("passes", []):
            print(f"{entry.get('pass')}: {entry.get('state')}, {entry.get('sourceItems')} draws in the view, {entry.get('executeUs')} us to execute, break-even {entry.get('breakEvenDraws')}, serial fraction {entry.get('serialFraction')}")
    for problem in bad:
        print("FAIL:", problem)
    print(f"parallel recording benchmark: {'ok' if not bad else 'failed'} ({game})")
    return 1 if bad else 0


def synthetic(draws: list[int], workers: list[int]) -> dict:
    def row(count: int, worker: int) -> dict:
        wall = 0.1 * count / worker + (0 if worker == 1 else 12)
        return {"draws": count, "workers": worker, "p50Us": wall, "p95Us": wall * 1.2, "minUs": wall * 0.9, "busyUs": 0.1 * count, "longestUs": 0.1 * count / worker,
                "nsPerDraw": wall * 1000 / count, "speedup": 0.1 * count / wall}
    entry = {"state": "measured", "sourceItems": 90, "itemBytes": 128, "executeUs": 8.0, "rows": [row(d, w) for d in draws for w in [1, *workers]],
             "breakEvenDraws": {str(w): 200 for w in workers}, "serialFraction": {str(d): 0.1 for d in draws}}
    empty = {"pass": "shpoint", "state": "no-list", "sourceItems": 0, "itemBytes": 0, "executeUs": 0.0, "rows": [], "breakEvenDraws": {}, "serialFraction": {}}
    return {"schema": SCHEMA, "device": "test", "recordingThreads": 8, "forkJoinUs": {str(w): 9.5 for w in workers}, "forkJoinAwakeUs": {str(w): 1.5 for w in workers},
            "passes": [dict(entry, **{"pass": name}) for name in PASSES if name != "shpoint"] + [empty]}


def self_test() -> int:
    draws, workers = [512, 1024], [2, 4]
    assert check(synthetic(draws, workers), draws, workers) == []

    def rejects(change) -> bool:
        report = json.loads(json.dumps(synthetic(draws, workers)))
        change(report)
        return bool(check(report, draws, workers))
    assert rejects(lambda r: r.update(schema="other"))
    assert rejects(lambda r: r["passes"].pop(0)), "a missing pass"
    assert rejects(lambda r: r["passes"][0]["rows"].pop()), "a missing row"
    assert rejects(lambda r: r["passes"][0]["rows"][0].update(p50Us=float("nan"))), "a time that is no number"
    assert rejects(lambda r: r["passes"][0]["rows"][0].update(p50Us=0)), "a time of nothing"
    assert rejects(lambda r: r["passes"][0]["rows"][1].update(longestUs=1.0e6)), "a part longer than the whole"
    assert rejects(lambda r: r["passes"][0].update(state="failed")), "a pass the driver refused"
    assert rejects(lambda r: r["passes"][0]["breakEvenDraws"].clear()), "no break-even"
    assert rejects(lambda r: r["forkJoinUs"].clear()), "no fork and join"
    assert rejects(lambda r: r["passes"][0].pop("executeUs")), "no execute time"
    assert rejects(lambda r: [entry.update(state="no-list") for entry in r["passes"]]), "nothing measured"
    table = spread([synthetic(draws, workers), synthetic(draws, workers)])
    assert len(table) == 3 * 6 and all(entry[4] == 0 for entry in table)
    assert LOG_ERROR.search("x\nERROR: y") and not LOG_ERROR.search("0 errors")
    print("parallel recording benchmark self-test: ok")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--check", type=Path, metavar="DIR", help="judge a finished run instead of launching one")
    parser.add_argument("--runtime", type=Path, default=ROOT / ".install")
    parser.add_argument("--basepath", default=default_basepath())
    parser.add_argument("--out", type=Path, default=ROOT / ".tmp/parallel-record-bench")
    parser.add_argument("--map", default="game/hub2")
    parser.add_argument("--view", default="3568 -5780 -296 0 90 0", help="setviewpos arguments; empty keeps the spawn view")
    parser.add_argument("--size", default="1280x720")
    parser.add_argument("--preset", default="quality")
    parser.add_argument("--set", action="append", default=[], metavar="CVAR=VALUE")
    parser.add_argument("--draws", default="512,1024,2048,4096")
    parser.add_argument("--workers", default="2,3,4,6,8")
    parser.add_argument("--iterations", type=int, default=64)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--validate", action="store_true")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    return judge(args.check.resolve(), args, 0, []) if args.check else run(args)


if __name__ == "__main__":
    raise SystemExit(main())
