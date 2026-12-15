"""Check whole-line splitting against a byte-exact reference, including oversize lines."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def exercise(binary, root):
    app = root / "program"
    app.mkdir()
    exe = Path(shutil.copy2(binary, app))
    source = root / "报告 数据.v2.txt"
    log = app / "rgs-summary.log"
    runs = 0

    def run(args, success=True, answers=None):
        nonlocal runs
        result = subprocess.run([exe, *args], cwd=root, input=answers, capture_output=True, timeout=30)
        assert (result.returncode == 0) == success, (args, result.stderr)
        if success and "--quiet" in args:
            assert not result.stdout and not result.stderr, result
        runs += 1
        history = log.read_text(encoding="utf-8").splitlines()
        assert len(history) == runs, history
        assert ("COMPLETED" if success else "FAILED") + " task=split" in history[-1], history[-1]
        assert len(list(app.glob("split-*.log"))) == runs
        return result

    def check(name, lines, limit, size_arg=None):
        data = b"".join(lines)
        source.write_bytes(data)
        directory = root / name
        summary = root / "reports" / (name + ".json")
        run(["split", "-p", source, "--output-dir", directory, "--size", size_arg or str(limit),
             "--prefix", "记录", "--summary", summary, "--quiet"])
        expected = []
        for line in lines:
            if expected and len(expected[-1]) + len(line) <= limit:
                expected[-1] += line
            else:
                expected.append(line)
        parts = sorted(directory.iterdir())
        assert [p.name for p in parts] == [f"记录.part{i+1:06}.txt" for i in range(len(expected))], parts
        assert [p.read_bytes() for p in parts] == expected, name
        assert source.read_bytes() == data
        report = json.loads(summary.read_bytes())
        assert report["part_size_bytes"] == limit and report["parts"] == len(expected)
        assert report["oversized_lines"] == sum(len(line) > limit for line in lines)
        assert report["bytes_written"] == len(data)

    check("empty", [], 1)
    check("mixed", [b"\xef\xbb\xbfone\r\n", b"\r\n", b"two\n", b"\n", "汉字\r".encode(), b"end"], 10)
    check("exact", [b"abc\n", b"xyz\n", b"01234567"], 8, "8B")
    check("crlf", [b"\r\n", b"A\r\n", b"B\r", b"C\n", b"\x00"], 1)
    check("window", [b"x" * 65535 + b"\r\n", b"\r\n", b"z" * 65536], 65536, "64KiB")
    check("long", [b"a\n", b"y" * (4 * 1024 * 1024 + 7) + b"\n", b"z"], 524288, "0.5MB")
    check("huge", [b"a\n", b"b\n", b"tail"], 3 * 1024**3 // 2, "1.5G")
    for encoding, bom in [("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff"),
                          ("utf-32-le", b"\xff\xfe\0\0"), ("utf-32-be", b"\0\0\xfe\xff")]:
        lines = [line.encode(encoding) for line in ["上\n", "下\r\n", "\n", "尾"]]
        lines[0] = bom + lines[0]
        check(encoding, lines, 9)

    source.write_bytes(b"A\nB\nC\n")
    run(["--menu"], answers=f'4\n"{source}"\n4\n\n\n'.encode())
    default = root / "报告 数据.v2_split"
    parts = sorted(default.glob("*.txt"))
    assert [p.read_bytes() for p in parts] == [b"A\nB\n", b"C\n"]
    assert parts[0].name == "报告 数据.v2.part000001.txt"
    run(["split", source, "-s", "1", "-o", default], success=False)
    assert [p.read_bytes() for p in parts] == [b"A\nB\n", b"C\n"]
    for invalid in ["0", "-1", "2XB", "1.5.2G", "nan", "999999999999999999T"]:
        run(["split", "-p", source, "--size", invalid, "-o", "invalid"], success=False)
    run(["split", source, "--prefix", "../oops", "-o", "invalid"], success=False)
    run(["split", source, "-o", "invalid", "--summary", source], success=False)
    assert not (root / "invalid").exists()
    assert source.read_bytes() == b"A\nB\nC\n"

    # A directory is one task. Parts restart at one for each file, including
    # same-named files in different folders. No trailing newline is synthesized.
    tree = root / "按月 数据.v2"
    (tree / "下级").mkdir(parents=True)
    first, second = tree / "读数.txt", tree / "下级" / "读数.TXT"
    first.write_bytes(b"A:1:a\r\nB:2:b")
    second.write_bytes(b"C:3:c\nD:4:d\nlong:line:value\n")
    (tree / "空文件.txt").touch()
    (tree / "忽略.csv").write_bytes(b"not an input\n")
    # A link to another folder must not pull unrelated TXT files into this job.
    external = root / "external"
    external.mkdir()
    (external / "outside.txt").write_bytes(b"unrelated\n")
    if sys.platform != "win32":
        (tree / "link").symlink_to(external, target_is_directory=True)
    staging = tree / ".rgs-split.tmp.123.456"
    staging.mkdir()
    (staging / "partial.txt").write_bytes(b"partial")
    nested = tree / "分片"
    nested.mkdir()
    existing = nested / "旧文件.txt"
    existing.write_bytes(b"preserve this\n")
    report = root / "directory.json"
    run(["split", "-p", tree, "--size", "7B", "--output-dir", nested,
         "--summary", report, "--quiet"])
    assert existing.read_bytes() == b"preserve this\n"
    assert sorted(p.relative_to(nested).as_posix() for p in nested.rglob("*.txt")) == sorted([
        "读数.part000001.txt", "读数.part000002.txt", "旧文件.txt",
        "下级/读数.part000001.txt", "下级/读数.part000002.txt", "下级/读数.part000003.txt"])
    for path in [first, second]:
        files = sorted((nested / path.parent.relative_to(tree)).glob("读数.part*.txt"))
        assert [p.read_bytes() for p in files] == path.read_bytes().splitlines(keepends=True)
    stats = json.loads(report.read_bytes())
    total = first.stat().st_size + second.stat().st_size
    assert stats["files_scanned"] == 3 and stats["bytes_written"] == total
    assert stats["parts"] == 5 and stats["oversized_lines"] == 1
    assert sorted(item["parts"] for item in stats["files"]) == [0, 2, 3]
    assert "files=3" in log.read_text(encoding="utf-8").splitlines()[-1]
    assert not list(nested.rglob(".rgs-split.tmp.*"))

    run(["--menu"], answers=f'4\n"{tree}/"\n1M\n\n月报\nn\n'.encode())
    default_tree = root / "按月 数据.v2_split"
    assert [p.name for p in default_tree.iterdir()] == ["月报_读数.part000001.txt"]
    assert (default_tree / "月报_读数.part000001.txt").read_bytes() == first.read_bytes()
    top = root / "top"
    run(["split", tree, "--no-recursive", "-o", top])
    assert [p.name for p in top.iterdir()] == ["读数.part000001.txt"]

    # A collision in a later subdirectory must leave the entire set untouched.
    other = root / "other"
    (other / "下级").mkdir(parents=True)
    kept = other / "下级" / "读数.part000099.txt"
    kept.write_bytes(b"old")
    run(["split", tree, "-o", other], success=False)
    assert kept.read_bytes() == b"old" and list(other.rglob("*.txt")) == [kept]
    run(["split", tree, "-o", tree], success=False)
    run(["split", tree, "-o", "invalid", "--summary", second], success=False)
    assert second.read_bytes() == b"C:3:c\nD:4:d\nlong:line:value\n"
    no_txt = root / "none"
    no_txt.mkdir()
    (no_txt / "other.log").write_text("ignore", encoding="utf-8")
    run(["split", no_txt, "-o", "invalid"], success=False)
    assert not (root / "invalid").exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(Path(sys.argv[1]).resolve(), Path(temp))
    print("split test ok")
