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


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(Path(sys.argv[1]).resolve(), Path(temp))
    print("split test ok")
