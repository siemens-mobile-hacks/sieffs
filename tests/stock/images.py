#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise every declared stock volume without opening any input for writing."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TOOL = HERE.parents[1] / "build/sieffsimg"
PROFILES = json.loads((HERE / "profiles.json").read_text())
ENV = {k: v for k, v in os.environ.items() if not k.startswith("SIEFFSIMG_")}

# Expectations apply only to those exact reference images. Never excuse a
# failure merely because the input happens to have a particular filename.
CX75_INCOMPLETE = "6e67837b3c520ed4a31136d464ce6681d745d77b3991151c439d5a3e2324349d"
NUL_NAMES = {
    "467c166b298472b6943fef4c39a9773ea64b0f883ca263d98de80cd79d8e2c27",  # EL71 v45
    "0ccaae17b7f9a8e4d4ef659fcfe9ba460f26d68de0f60f85337b18027a5eb138",  # SL75 v52
    "ac28e7b1744c4413702f8be815f9d3fb0de51abb1ceb10b04b3f77530cd177d9",  # S75 v40
}


def require(ok, why):
    if not ok:
        raise ValueError(why)


def exercise(src, data, digest, platform, volume, tmp):
    name, block, count, chunk, runs = volume
    layout = "ELKA" if platform == "SGOLD2_ELKA" else platform
    offsets = [start + block * i for start, n in runs for i in range(n)]
    require(len(set(offsets)) == len(offsets) == count, "invalid map length or alias")
    require(all(a % block == 0 and 0 <= a <= len(data) - block for a in offsets), "invalid block")
    mapping = tmp / "map"
    mapping.write_text("".join(f"{a:x}\n" for a in offsets))
    logical = tmp / "logical.bin"
    other = tmp / "edited.bin"
    # The driver sees physical runs in the stock table's order. Reassemble
    # just this partition for mutations so no other drive is even addressable.
    with logical.open("xb") as f:
        for a in offsets:
            f.write(memoryview(data)[a:a + block])

    def run(*cmd, original=False, edit=False, refused=False, absent=False):
        require(not (original and edit), "original is read only")
        env = ENV.copy()
        if original:
            env["SIEFFSIMG_MAP"] = str(mapping)
        if not edit:
            env["SIEFFSIMG_RO"] = "1"
        elif layout == "SGOLD":
            env["SIEFFSIMG_SGOLD_OUT"] = str(other)
        r = subprocess.run([TOOL, src if original else logical, "0", str(block), str(count),
                            layout, name, str(chunk), *cmd], capture_output=True, env=env)
        if absent:
            require(cmd[0] == "file-id" and r.returncode == 1 and b"open -> -3" in r.stderr,
                    f"{cmd[1]} still present or unreadable: {r.stderr[:160]!r}")
            return
        if refused:
            require(r.returncode == 1 and b"mkdir -> -9" in r.stderr, "expected a read-only damaged volume")
            return
        require(r.returncode == 0, f"{cmd[0]} failed ({r.returncode}): {r.stderr[:160]!r}")
        if edit and layout == "SGOLD":
            other.replace(logical)
        return r.stdout

    if digest == CX75_INCOMPLETE and name == "FFS":
        # This image contains only 71 usable Data blocks. Never silently format it.
        before = sha256(logical.read_bytes()).digest()
        require(b"formatted 1 readonly 1" in run("info", original=True), "damaged volume not read only")
        run("mkdir", "/check", edit=True, refused=True)
        require(not other.exists() and sha256(logical.read_bytes()).digest() == before, "refusal wrote data")
        return "expected refusal of incomplete Data"

    info = run("info", original=True)
    require(b"formatted 1 readonly 1" in info and f"chunk {chunk} ".encode() in info, "bad format or chunk")
    require(run("info") == info, "logical geometry differs from the stock map")
    run("obex-info", original=True)
    run("ls", original=True)
    tree = sorted(run("hash", original=True).splitlines())
    errors = [line for line in tree if b"\tERROR" in line or b"\tREADERROR" in line]
    known = digest in NUL_NAMES and name == "FFS_0"
    require(errors == ([b"/System/Dex/inbox.lst\tERROR"] if known else []), "unexpected file read errors")
    require(sorted(run("hash").splitlines()) == tree, "mapped file hashes differ")

    folder = "/SieFFSTest"
    run("mkdir", folder, edit=True)
    for i, (filename, length) in enumerate([("empty", 0), ("Ärger.txt", chunk), ("файл.txt", 2*chunk+1)]):
        source = tmp / "source"
        result = tmp / "result"
        file = folder + "/" + filename
        target = folder + "/renamed"
        for n in (length, 7 + i, length):
            payload = bytes((k + n) % 251 for k in range(n))
            source.write_bytes(payload)
            run("put", file, source, edit=True)
            run("stat", file)
            run("get", file, result)
            require(result.read_bytes() == payload, "file readback mismatch")
            result.unlink()
        # Every command mounts again. A replacement copy can have the right
        # contents but lose the original header ID or leave a second entry.
        identity = run("file-id", file)
        require(identity.strip().isdigit(), "missing header id")
        for dest in (target, "/SieFFSMoved", file):
            run("mv", file, dest, edit=True)
            run("file-id", file, absent=True)
            require(run("file-id", dest) == identity, "move changed header id")
            run("get", dest, result)
            require(result.read_bytes() == payload, "move changed bytes")
            result.unlink()
            file = dest
        if i == 2:
            moved = "/SieFFSTransit"
            for parent, dest in ((folder, moved), (moved, folder)):
                run("mv", parent, dest, edit=True)
                run("file-id", file, absent=True)
                file = dest + "/" + filename
                require(run("file-id", file) == identity, "directory move changed child id")
                run("get", file, result)
                require(result.read_bytes() == payload, "directory move changed child bytes")
                result.unlink()
        run("rm", file, edit=True)
        run("file-id", file, absent=True)
    run("rm", folder, edit=True)
    require(sorted(run("hash").splitlines()) == tree, "existing files changed")
    require(run("ls") == run("ls", original=True), "root directory changed")
    return f"{len(tree)-len(errors)} files" + (", known inbox.lst lookup error" if known else "")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=os.getenv("SIEFFS_STOCK_FULLFLASHES", "../fullflashes"))
    parser.add_argument("--phone", action="append", choices=sorted({p[0].split("v")[0].lower() for p in PROFILES}))
    args = parser.parse_args()
    failures = total = 0
    for file, platform, volumes in PROFILES:
        if args.phone and file.split("v")[0].lower() not in args.phone:
            continue
        src = args.root / file
        if not src.is_file():
            src = args.root / "clean-fullflashes" / file
        if not src.is_file():
            print(f"FAIL {file} missing")
            failures += len(volumes)
            total += len(volumes)
            continue
        data = src.read_bytes()
        digest = sha256(data).hexdigest()
        for volume in volumes:
            total += 1
            try:
                with tempfile.TemporaryDirectory() as tmp:
                    detail = exercise(src, data, digest, platform, volume, Path(tmp))
                print(f"PASS {file} {volume[0]}: {detail}", flush=True)
            except (ValueError, OSError) as exc:
                failures += 1
                print(f"FAIL {file} {volume[0]}: {exc}", flush=True)
        require(sha256(src.read_bytes()).hexdigest() == digest, "original changed: " + file)
    print(f"{total} volume cases, {failures} failures")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
