#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run isolated stock suites and retain logs, including all failing cases."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
PHONES = ("el71", "s75", "cx70", "sl65")
SUITES = ("order", "roundtrip", "driver-cuts", "phone-cuts")


def report(directory):
    files = sorted(directory.glob("*.status"))
    if not files:
        raise SystemExit(f"No stock results in {directory}")
    for f in files:
        print(f"{f.stem:24} {f.read_text().strip()}", flush=True)
    return int(any(f.read_text().strip() != "PASS" for f in files))


def fixed_clock(tools):
    """Use perf.sh's fixed virtual clock with an unmodified local emulator build."""
    root = Path(os.getenv("PMB_EMU", ROOT.parent / "pmb887x-emu-master")).resolve()
    qemu = root / "build/qemu-install/bin/qemu-system-arm"
    boards = root / "bsp/lib/data/board"
    if not boards.is_dir() or not os.access(qemu, os.X_OK):
        raise SystemExit(f"SIEFFS_FIXED_CLOCK needs a built PMB_EMU checkout at {root}")
    print(f"Fixed EL71/S75 guest clock using {root}", flush=True)
    launcher = tools / "pmb887x-emu"
    shutil.copy2(root / "build/pmb887x-emu", launcher)
    (tools / "boards").symlink_to(boards, target_is_directory=True)
    wrapper = tools / "qemu/bin/qemu-system-arm"
    wrapper.parent.mkdir(parents=True)
    wrapper.write_text(
        '#!/bin/bash\n'
        'set -- "${@/precise-clocks=on/shift=3,sleep=off}"\n'
        f'exec {shlex.quote(str(qemu))} "$@"\n'
    )
    wrapper.chmod(0o700)
    return str(launcher)


def run(args):
    jobs = int(os.getenv("SIEFFS_STOCK_JOBS", "16"))
    if jobs < 1:
        raise SystemExit("SIEFFS_STOCK_JOBS must be positive")
    phones = PHONES if args.phone == "all" else (args.phone,)
    suites = SUITES if args.suite == "all" else (args.suite,)
    directory = args.resume or Path(tempfile.mkdtemp(prefix="stock-", dir=ROOT / "build"))
    directory = directory.resolve()
    if not directory.is_dir():
        raise SystemExit(f"Missing work directory {directory}")
    print(f"Results in {directory}", flush=True)
    harness = Path(os.getenv("NODE_SIE_FFS", ROOT.parent / "node-sie-ffs")).resolve()
    inputs = Path(os.getenv("SIEFFS_STOCK_FULLFLASHES", ROOT.parent / "fullflashes")).resolve()
    cuts = os.environ.get("SIEFFS_STOCK_CUTS")
    if cuts and (args.suite != "driver-cuts" or args.resume):
        raise SystemExit("Use SIEFFS_STOCK_CUTS with a fresh driver-cuts run")
    if (directory / "cuts.txt").exists():
        raise SystemExit("A filtered run cannot resume as a full run")
    if cuts:
        (directory / "cuts.txt").write_text(cuts + "\n")
    source = Path(os.getenv("SIEFFS_STOCK_TOOL", ROOT / "build/sieffsimg"))
    tools = Path(tempfile.mkdtemp(prefix="tools-", dir=directory))
    for suffix in (("", "-cuts") if set(phones) & {"cx70", "sl65"} else ("",)):
        shutil.copy2(str(source) + suffix, tools / ("sieffsimg" + suffix))
    fixed = None
    if os.getenv("SIEFFS_FIXED_CLOCK") == "1" and set(phones) & {"el71", "s75"}:
        fixed = fixed_clock(tools)
    workers = min(len(phones), jobs)
    tasks = [(phone, suite) for suite in suites for phone in phones]

    def mark(key, state):
        f = directory / (key + ".status")
        t = f.with_suffix(".tmp")
        t.write_text(state + "\n")
        t.replace(f)

    def test(task):
        phone, suite = task
        key = phone + "-" + suite
        status = directory / (key + ".status")
        if status.read_text().strip() == "PASS":
            return
        mark(key, "RUNNING")
        print("RUN", key, flush=True)
        env = dict(os.environ, NODE_SIE_FFS=str(harness), SIEFFS_STOCK_FULLFLASHES=str(inputs),
                   SIEFFS_STOCK_TOOL=str(tools / "sieffsimg"),
                   SIE_FFS_TEST_FULLFLASHES=str(inputs), SIEFFS_STOCK_JOBS=str(jobs // workers))
        emulator = env.get("SIEFFS_STOCK_EMU_" + phone.upper())
        if fixed and phone in ("el71", "s75"):
            emulator = fixed
        if emulator:
            env["SIE_FFS_E2E_EMU"] = emulator
        log = directory / (key + ".log")
        scratch = tempfile.mkdtemp(dir=directory, prefix=key+"-")
        with log.open("a") as out:
            env["SIEFFS_STOCK_WORK"] = scratch
            print(time.ctime(), "starting", key, tools, file=out, flush=True)
            try:
                ret = subprocess.run([harness / "node_modules/.bin/tsx", ROOT / "tests/stock/stock.mts",
                                      suite, phone], cwd=ROOT, env=env, stdout=out, stderr=subprocess.STDOUT)
                result = "PASS" if ret.returncode == 0 else f"FAIL ({ret.returncode})"
            except OSError as error:
                print(error, file=out)
                result = "FAIL (launch)"
        if result == "PASS":
            shutil.rmtree(scratch)
        else:
            print("Retained failed inputs in", scratch, flush=True)
        mark(key, result)
        print(result, key, flush=True)

    for phone, suite in tasks:
        key = phone + "-" + suite
        if not (directory / (key + ".status")).exists():
            mark(key, "PENDING")
    with ThreadPoolExecutor(max_workers=workers) as pool:
        list(pool.map(test, tasks))
    return report(directory)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phone", choices=(*PHONES, "all"), default="all")
    parser.add_argument("--suite", choices=(*SUITES, "all"), default="all")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--status", type=Path)
    mode.add_argument("--resume", type=Path)
    args = parser.parse_args()
    raise SystemExit(report(args.status) if args.status else run(args))
