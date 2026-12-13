# SPDX-License-Identifier: MIT
"""Round-trip a new SGOLD volume, without any external image or hardware."""
from pathlib import Path
import subprocess
import tempfile


def check(*args, success=True):
    result = subprocess.run(args, capture_output=True)
    assert (result.returncode == 0) == success, (args, result.stderr)
    return result.stdout


with tempfile.TemporaryDirectory(dir="build") as temp:
    base = Path(temp)
    tree = base / "src"
    tree.mkdir()
    (tree / "empty").touch()
    (tree / "folder").mkdir()
    (tree / "folder" / "Файл").write_bytes(bytes(range(256)) * 523 + b"abc")
    for i in range(36):
        (tree / f"item{i:02}").write_bytes(bytes([i]) * (i + 1))
    pack = "build/sgold-pack"
    image = base / "new.bin"
    check(pack, tree, image, "FFS", "2", success=False)
    assert not image.exists()
    check(pack, tree, image, "FFS", "4")
    original = image.read_bytes()
    check(pack, tree, image, "FFS", "4", success=False)
    get = ["build/sieffsimg", image, "0", "131072", "4", "SGOLD", "FFS", "1024"]
    assert b"formatted 1 readonly 1" in check(*get, "info")
    listing = check(*get, "ls").splitlines()
    assert len(listing) == 39
    for f in tree.rglob("*"):
        if f.is_file():
            name = "/" + f.relative_to(tree).as_posix()
            out = base / "extracted"
            check(*get, "get", name, out)
            assert out.read_bytes() == f.read_bytes()
            check(*get, "get", name, out, success=False)
            out.unlink()
    assert b"size 36 " in check(*get, "stat", "/ITEM35")
    check(*get, "format", success=False)
    check(*get, "put", "/new", tree / "empty", success=False)
    check(*get, "rm", "/empty", success=False)
    for command in ("ls", "hash"):
        check(*get, command, "/" + "z" * 257, success=False)
    assert image.read_bytes() == original
    alias = tree / "EMPTY"
    alias.touch()
    check(pack, tree, base / "duplicate", "FFS_B", "4", success=False)
    alias.unlink()
    alias.symlink_to(image)
    check(pack, tree, base / "symlink", "FFS_B", "4", success=False)
    alias.unlink()
    overlong = tree / ("x" * 129)
    overlong.touch()
    check(pack, tree, base / "overlong", "FFS_B", "4", success=False)
    blank = base / "blank"
    blank.mkdir()
    check(pack, blank, base / "formatted", "FFS_C", "4")
    assert not check(get[0], base / "formatted", "0", "131072", "4", "SGOLD", "FFS_C", "1024", "ls")
    print("SGOLD host image build, extraction, empty format and refusal tests passed")
