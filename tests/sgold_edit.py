# SPDX-License-Identifier: MIT
"""Exercise SGOLD edits through the public image tool on a split volume."""
import os
from pathlib import Path
import subprocess
import tempfile


with tempfile.TemporaryDirectory() as d:
    base = Path(d)
    source = base / "input"
    source.mkdir()
    sentinel = b"keep me"
    (source / "keep").write_bytes(sentinel)
    packed = base / "packed"
    subprocess.run(["build/sgold-pack", source, packed, "FFS", "4"], check=True)
    block = 131072
    gap = b"G" * block
    raw = packed.read_bytes()
    image = base / "original"
    image.write_bytes(gap + raw[:block] + gap + raw[block:] + gap)
    mapping = base / "blocks"
    mapping.write_text("20000\n60000\n80000\na0000\n")
    payload = base / "payload"
    payload.write_bytes(bytes(range(256)) * 13)
    out = base / "readback"
    env = {k: v for k, v in os.environ.items() if not k.startswith("SIEFFSIMG_")}
    env["SIEFFSIMG_MAP"] = str(mapping)

    def run(*args, output=None, ok=True, **settings):
        opts = env | settings
        if output is not None:
            opts["SIEFFSIMG_SGOLD_OUT"] = str(output)
        cmd = ["build/sieffsimg", image, "0", str(block), "4", "SGOLD", "FFS", "1024", *args]
        before = image.read_bytes()
        result = subprocess.run(cmd, env=opts, capture_output=True)
        assert (result.returncode == 0) == ok, (args, result.stderr)
        assert before == image.read_bytes()
        return result.stdout

    def edit(name, *args):
        global image
        target = base / name
        run(*args, output=target)
        image = target
        data = image.read_bytes()
        assert len(data) == block * 7
        assert data[:block] == data[block*2:block*3] == data[-block:] == gap
        assert b"formatted 1 readonly 1" in run("info")
        run("get", "/keep", out)
        assert out.read_bytes() == sentinel
        out.unlink()

    refused = base / "refused"
    run("mkdir", "/x", ok=False)
    run("mkdir", "/x", output=image, ok=False)
    run("mkdir", "/x", output=refused, ok=False, SIEFFSIMG_RO="1")
    run("mkdir", "/x", output=refused, ok=False, SIEFFSIMG_CUT="1")
    run("get", "/keep", image, output=refused, ok=False)
    bad = base / "bad"
    for contents in ["20000", "20000 60000 60000 a0000", "20000 60000 80000 f0000"]:
        bad.write_text(contents)
        run("mkdir", "/x", output=refused, ok=False, SIEFFSIMG_MAP=str(bad))
    large = base / "too-large"
    large.write_bytes(b"X" * (block * 5))
    run("put", "/full", large, output=refused, ok=False)
    run("put", "/saved", payload, output=source / "keep", ok=False)
    assert (source / "keep").read_bytes() == sentinel
    assert not refused.exists()
    edit("dir", "mkdir", "/x")
    edit("added", "put", "/x/demo", payload)
    run("get", "/x/demo", out)
    assert out.read_bytes() == payload.read_bytes()
    out.unlink()
    edit("renamed", "mv", "/x/demo", "/x/new")
    run("stat", "/x/demo", ok=False)
    run("get", "/x/new", out)
    assert out.read_bytes() == payload.read_bytes()
    out.unlink()
    payload.write_bytes(b"short")
    edit("shorter", "put", "/x/new", payload)
    run("get", "/x/new", out)
    assert out.read_bytes() == b"short"
    out.unlink()
    edit("deleted", "rm", "/x/new")
    edit("clean", "rm", "/x")
    assert run("ls").splitlines() == [b"/keep\t7\tf"]
    print("SGOLD edits preserved source, other files and unmapped blocks")
