"""Exercise process termination and checkpoint recovery using a built rgs binary."""

import csv
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time


def exercise_line_boundaries(binary, root):
    """Fields, source text and line number must come from one physical line."""
    app = root / "app"
    app.mkdir()
    exe = Path(shutil.copy2(binary, app))
    source = root / "stations.txt"
    other = root / "other.txt"
    empty = root / "empty.txt"
    empty.touch()
    first = b"alpha:site:" + b"1" * (256 * 1024 - 1 - len(b"alpha:site:"))
    huge = b"beta:site:" + b"2" * (512 * 1024 + 7)
    # CR at the end of the 256 KiB read, LF at the start of the next.
    source.write_bytes(first + b"\r\nbroken:only\rgamma:site:3\r\r\n" + huge +
                       b"\nalpha:site:4:tail\rgamma:site:3\r\nlast:site:5")
    other.write_bytes(b"6\nzeta:site:7\r\nnot-a-record\r")
    expected = {
        first: (source, 1), b"gamma:site:3": (source, 3), huge: (source, 5),
        b"alpha:site:4:tail": (source, 6), b"last:site:5": (source, 8), b"zeta:site:7": (other, 2),
    }
    for mode, options in [("dedupe", ["--resume", "--memory", "16M"]), ("scan", ["-k", "site"])]:
        for fmt in ("txt", "jsonl"):
            output = root / f"{mode}.{fmt}"
            report = root / f"{mode}.json"
            cmd = [exe, mode, "-p", source, "-p", other, "-p", empty, "--threads", "2",
                   "--output-dir", root, "-o", output.name, "--summary", report, "--quiet", *options]
            if fmt == "jsonl":
                cmd.extend(["--columns", "full"])
            subprocess.run(cmd, cwd=root, check=True, timeout=30)
            rows = output.read_bytes().splitlines()
            if fmt == "txt":
                assert len(rows) == len(expected) and set(rows) == expected.keys(), (mode, len(rows))
            else:
                assert len(rows) == len(expected), (mode, len(rows))
                for line in rows:
                    row = json.loads(line)
                    original = ":".join(row[key] for key in ("A", "B", "C"))
                    assert original == row["source_line"]
                    path, number = expected[original.encode()]
                    assert row["file"] == path.as_posix() and row["line"] == number
            stats = json.loads(report.read_bytes())
            assert stats["files_scanned"] == 3 and stats["bytes_scanned"] == source.stat().st_size + other.stat().st_size
            if mode == "dedupe":
                assert stats["lines_read"] == 11 and stats["skipped_lines"] == 4
                assert stats["duplicates_removed"] == 1


def exercise_resume(binary, root):
    data = root / "data"
    data.mkdir()
    app = data / "program"
    app.mkdir()
    binary = Path(shutil.copy2(binary, app))
    expected = {}
    blocks, repeats = 32, 8000
    for name, suffix in (("a", ".txt"), ("z", ".log")):
        path = data / (name + suffix)
        with path.open("wb") as f:
            f.write(b"malformed\r\n")
            for i in range(blocks):
                key = ("sensor", f"zone-{i:02}", "reading")
                source = ":".join(key)
                f.write((source.encode() + b"\r\n") * repeats)
                expected.setdefault(key, (path.as_posix(), 2 + i * repeats, source))
            key = ("tail", name, "last")
            source = ":".join(key)
            f.write(source.encode())  # Last line has no newline.
            expected[key] = (path.as_posix(), 2 + blocks * repeats, source)

    notes = app / "dedupe-notes.log"
    notes.write_bytes(b"notes:station:ok\n")
    expected["notes", "station", "ok"] = (notes.as_posix(), 1, "notes:station:ok")
    archive = data / "archived"
    archive.mkdir()
    old_log = archive / "dedupe-2026-01-01T12-34-56-41-12345.log"
    old_log.write_text("2026-01-01T12:34:56 START 开始 pid=41 output=/tmp/out.txt resume=yes\n"
                       "tool:must:skip\n", encoding="utf-8")
    ordinary = archive / "dedupe-2026-01-01T12-34-56-42-12346.log"
    ordinary.write_bytes(b"ordinary:must:stay\n")
    expected["ordinary", "must", "stay"] = (ordinary.as_posix(), 1, "ordinary:must:stay")
    output = root / "out.csv"
    checkpoint = root / "out.csv.rgs-resume"
    summary = root / "summary.json"
    cmd = [binary, "dedupe", "--resume", "-p", data, "-o", output.name, "--summary", summary, "--temp-dir", root,
           "--threads", "2", "--memory", "16M", "--merge-fan-in", "2",
           "--parse", "simple", "--columns", "full", "--format", "csv", "--exclude", binary.as_posix()]
    state = root / "state"
    env = dict(os.environ, LOCALAPPDATA=str(state), XDG_STATE_HOME=str(state))
    logs = {}

    def new_log():
        added = set(app.glob("dedupe-*.log")) - {notes} - logs.keys()
        assert len(added) == 1, added
        path = added.pop()
        logs[path] = raw = path.read_bytes()
        text = raw.decode("utf-8")
        assert "zone-00" not in text and "tail:a:last" not in text, path
        events = {}
        for line in text.splitlines():
            match = re.match(r"\d{4}-\d\d-\d\d[T ]\d\d:\d\d:\d\d(?:\.\d+)? (\w+)\b", line)
            assert match, line
            events[match[1]] = line
        assert "START" in events, text
        return events

    # An existing directory forces final publication to fail on POSIX and Windows.
    output.mkdir()
    sentinel = output / "keep"
    sentinel.touch()
    with subprocess.Popen(cmd, cwd=root, env=env, stderr=subprocess.PIPE, stdout=subprocess.DEVNULL) as proc:
        try:
            deadline = time.monotonic() + 60
            while not all((checkpoint / name).is_file() for name in ("commit_0", "commit_1")):
                if proc.poll() is not None:
                    raise AssertionError(proc.stderr.read())
                if time.monotonic() > deadline:
                    raise AssertionError("Timed out waiting for committed chunks")
                time.sleep(0.002)
        finally:
            proc.kill()
            proc.wait()
    interrupted = new_log()
    assert str(proc.pid) in interrupted["START"]
    assert output.as_posix().lower() in interrupted["START"].replace("\\", "/").lower()
    assert "PROGRESS" in interrupted
    assert not {"PUBLISHED", "COMPLETED", "FAILED"}.intersection(interrupted)

    def run(success, message=b"", cwd=root, options=None, published=False):
        argv = cmd.copy()
        for option, value in (options or {}).items():
            argv[argv.index(option) + 1] = value
        result = subprocess.run(argv, cwd=cwd, env=env, capture_output=True, timeout=120)
        assert (result.returncode == 0) == success, result.stderr
        assert message in result.stderr.lower(), result.stderr
        events = new_log()
        assert ("PUBLISHED" in events) == (success or published), events
        assert ("COMPLETED" in events) == success and ("FAILED" in events) != success, events
        if success:
            assert f"written={len(expected)}" in events["COMPLETED"], events
        else:
            error = result.stderr.decode("utf-8").partition("错误 / Error: ")[2].splitlines()[0]
            assert error and error in events["FAILED"], events
        return result.stderr

    run(False, b"resuming")
    assert sentinel.is_file()
    sentinel.unlink()
    output.rmdir()
    output.write_bytes(b"previous output")

    other = root / "other"
    other.mkdir()
    message = run(False, b"checkpoint output path changed", cwd=other)
    for path in (output, other / output.name):
        assert path.as_posix().lower().encode() in message.replace(b"\\", b"/").lower(), message
    assert not (other / output.name).exists()
    assert output.read_bytes() == b"previous output"

    message = run(False, b"checkpoint options changed", options={"--threads": "1"})
    assert b"full simple csv 0 2 2 " in message and b"full simple csv 0 1 2 " in message
    assert output.read_bytes() == b"previous output"

    added = data / "added.txt"
    added.touch()
    run(False, b"checkpoint input files changed")
    assert output.read_bytes() == b"previous output"
    added.unlink()

    chunk = next(checkpoint.glob("chunk_*.bin"))
    with chunk.open("r+b") as f:
        length = f.read(8)
        f.seek(0)
        f.write(b"\xff" * 8)
    run(False, b"chunk")
    assert output.read_bytes() == b"previous output"
    with chunk.open("r+b") as f:
        f.write(length)

    run(True, b"resuming", cwd=other, options={"-o": output})
    assert not checkpoint.exists()
    with output.open(encoding="utf-8-sig", newline="") as f:
        rows = list(csv.DictReader(f))
    assert [(r["A"], r["B"], r["C"]) for r in rows] == sorted(expected)
    for r in rows:
        assert (r["file"], int(r["line"]), r["source_line"]) == expected[r["A"], r["B"], r["C"]]
    stats = json.loads(summary.read_bytes())
    parsed = 2 * (blocks * repeats + 1) + 2
    assert stats["lines_read"] == parsed + 2
    assert stats["files_scanned"] == 4
    assert stats["parsed_triples_before_dedupe"] == parsed
    assert stats["written_results"] == len(expected)
    assert stats["duplicates_removed"] == parsed - len(expected)

    # A summary error occurs after the result is committed. Quiet mode still records both events.
    summary_dir = root / "summary-dir"
    summary_dir.mkdir()
    committed = output.read_bytes()
    output.write_bytes(b"previous output")
    cmd.append("--quiet")
    message = run(False, b"summary", options={"--summary": summary_dir}, published=True)
    assert "[去重]".encode() not in message
    assert output.read_bytes() == committed
    assert all(path.read_bytes() == raw for path, raw in logs.items())


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise_line_boundaries(Path(sys.argv[1]).resolve(), Path(temp))
    with tempfile.TemporaryDirectory() as temp:
        exercise_resume(Path(sys.argv[1]).resolve(), Path(temp))
    print("resume test ok")
