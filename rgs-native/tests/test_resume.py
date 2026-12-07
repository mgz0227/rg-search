"""Exercise process termination and checkpoint recovery using a built rgs binary."""

import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time


def exercise_resume(binary, root):
    data = root / "data"
    data.mkdir()
    expected = {}
    blocks, repeats = 32, 8000
    for name in ("a", "z"):
        path = data / (name + ".txt")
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

    output = root / "out.csv"
    checkpoint = root / "out.csv.rgs-resume"
    summary = root / "summary.json"
    cmd = [binary, "dedupe", "--resume", "-p", data, "-o", output, "--summary", summary,
           "--threads", "2", "--memory", "16M", "--merge-fan-in", "2",
           "--parse", "simple", "--columns", "full", "--format", "csv"]

    # An existing directory forces final publication to fail on POSIX and Windows.
    output.mkdir()
    sentinel = output / "keep"
    sentinel.touch()
    with subprocess.Popen(cmd, stderr=subprocess.PIPE, stdout=subprocess.DEVNULL) as proc:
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

    def run(success, message=b""):
        result = subprocess.run(cmd, capture_output=True, timeout=120)
        assert (result.returncode == 0) == success, result.stderr
        assert message in result.stderr.lower(), result.stderr

    run(False, b"resuming")
    assert sentinel.is_file()
    sentinel.unlink()
    output.rmdir()
    output.write_bytes(b"previous output")

    added = data / "added.txt"
    added.touch()
    run(False, b"changed")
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

    run(True, b"resuming")
    assert not checkpoint.exists()
    with output.open(encoding="utf-8-sig", newline="") as f:
        rows = list(csv.DictReader(f))
    assert [(r["A"], r["B"], r["C"]) for r in rows] == sorted(expected)
    for r in rows:
        assert (r["file"], int(r["line"]), r["source_line"]) == expected[r["A"], r["B"], r["C"]]
    stats = json.loads(summary.read_bytes())
    parsed = 2 * (blocks * repeats + 1)
    assert stats["lines_read"] == parsed + 2
    assert stats["files_scanned"] == 2
    assert stats["parsed_triples_before_dedupe"] == parsed
    assert stats["written_results"] == len(expected)
    assert stats["duplicates_removed"] == parsed - len(expected)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise_resume(Path(sys.argv[1]).resolve(), Path(temp))
    print("resume test ok")
