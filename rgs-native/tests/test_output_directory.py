"""Exercise output resolution, publication and task logs across the CLI and wizards."""

import csv
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def exercise(binary, root):
    app = root / "program"
    app.mkdir()
    binary = Path(shutil.copy2(binary, app))
    env = dict(os.environ, LOCALAPPDATA=str(root / "local"), XDG_STATE_HOME=str(root / "local"))
    source = root / "输入 数据.txt"
    source.write_bytes(b"b:station:2\na:station:1\nb:station:2\n")
    expected = b"a:station:1\nb:station:2\n"

    def run(destination, fmt="txt", success=True, more=()):
        answers = ("\n".join([f'"{source.name}"', destination, fmt, *more]) + "\n").encode("utf-8")
        previous = set(app.glob("dedupe-*.log"))
        result = subprocess.run([binary, "dedupe"], cwd=root, env=env, input=answers, capture_output=True, timeout=30)
        assert (result.returncode == 0) == success, result.stderr
        new_log, = set(app.glob("dedupe-*.log")) - previous
        last = (app / "rgs-summary.log").read_text(encoding="utf-8").splitlines()[-1]
        assert new_log.name in last and ("COMPLETED" if success else "FAILED") in last
        if success:
            result.stdout.decode("utf-8")
        else:
            assert "FAILED" in new_log.read_text(encoding="utf-8")

    folder = root / "中文 结果"
    folder.mkdir()
    scratch = root / "临时 分块"
    summary = root / "结果 摘要.json"
    run(f'"{folder}"', "csv", more=[""] * 7 + [f'"{scratch}"', "", "", "", "y", f'"{summary}"'])
    assert (folder / "rg_abc_deduped.csv").read_bytes() == b"\xef\xbb\xbfA,B,C\na,station,1\nb,station,2\n"
    assert scratch.is_dir()
    assert Path(json.loads(summary.read_bytes())["output"]) == folder / "rg_abc_deduped.csv"

    nested = root / "new folder" / "nested"
    run(f'"{nested}{os.sep}"')
    assert (nested / "rg_abc_deduped.txt").read_bytes() == expected

    custom = root / "custom result"
    custom.write_bytes(b"previous output")
    run(f'"{custom}"')
    assert custom.read_bytes() == expected
    run("")
    assert (root / "rg_abc_deduped.txt").read_bytes() == expected

    run(str(custom) + os.sep, success=False)
    assert custom.read_bytes() == expected
    (folder / "rg_abc_deduped.txt").mkdir()
    run(str(folder), success=False)
    assert (folder / "rg_abc_deduped.txt").is_dir()

    run("新建目录", "自定义.jsonl")
    custom_json = root / "新建目录" / "自定义.jsonl"
    assert [json.loads(line)["A"] for line in custom_json.read_bytes().splitlines()] == ["a", "b"]

    history = app / "rgs-summary.log"

    def task(mode, *args, success=True, answers=None):
        previous = history.read_bytes()
        result = subprocess.run([binary, mode, *args], cwd=root, env=env, input=answers,
                                capture_output=True, timeout=30)
        assert (result.returncode == 0) == success, result.stderr
        if "--quiet" in args and success:
            assert not result.stdout and not result.stderr
        current = history.read_bytes()
        assert current.startswith(previous)
        record, = current[len(previous):].decode("utf-8").splitlines()
        status = "COMPLETED" if success else "FAILED"
        assert f"{status} task={'scan' if mode == '--cli' else mode} " in record, record
        detail = Path(record.rsplit(" log=", 1)[1])
        assert detail.parent.samefile(app) and status in detail.read_text(encoding="utf-8")
        assert "elapsed=" in record and "output_bytes=" in record
        return record

    # The wizard accepts a new directory without a trailing slash, separately from the file name.
    task("--cli", answers=f'"{source}"\n\nstation\n\n新建目录\n检索结果.txt\n'.encode())
    assert (custom_json.parent / "检索结果.txt").read_bytes() == b"b:station:2\na:station:1\n"

    scan = ["-p", source, "-k", "station", "--output-dir", folder, "--quiet"]
    task("scan", *scan, "--format", "jsonl", "--columns", "full", "--no-summary")
    rows = [json.loads(row) for row in (folder / "rg_abc_results.jsonl").read_bytes().splitlines()]
    assert [row["A"] for row in rows] == ["b", "a"]
    assert rows[0]["file"] == source.as_posix()
    task("scan", *scan, "-o", "name.txt", "--format", "CSV")
    assert (folder / "name.csv").read_bytes() == b"\xef\xbb\xbfA,B,C\nb,station,2\na,station,1\n"
    assert not (folder / "name.txt").exists()
    task("scan", *scan, "-o", "name.txt", "--format", "csv", success=False)

    # Search and duplicate detection use the original fields. Formatting only
    # selects columns after matching, even if two output lines look the same.
    readings = root / "readings.txt"
    readings.write_bytes(b'zone,1:site"one:12\r\nzone,1:site"one:12\nzone,1:site"one:13\r'
                         b'zone,2:site-two:14\nbroken:12\nother:site:0')
    stats = root / "search.json"
    query = ["-p", readings, "-k", "1", "--field", "C", "--output-dir", folder,
             "--summary", stats, "--quiet"]
    values = [{"A": "zone,1", "B": 'site"one'}, {"A": "zone,1", "B": 'site"one'},
              {"A": "zone,2", "B": "site-two"}]
    for name, option in (("A", "A"), ("B", "b"), ("AB", "A、B")):
        expected_rows = [{k: v for k, v in row.items() if k in name} for row in values]
        for fmt in ("txt", "csv", "jsonl"):
            record = task("scan", *query, "--columns", option, "--format", fmt)
            path = folder / f"rg_{name.lower()}_results.{fmt}"
            if fmt == "txt":
                assert path.read_bytes() == b"".join((":".join(r.values()) + "\n").encode() for r in expected_rows)
            elif fmt == "csv":
                assert path.read_bytes().startswith(b"\xef\xbb\xbf")
                with path.open(encoding="utf-8-sig", newline="") as f:
                    assert list(csv.DictReader(f)) == expected_rows
            else:
                assert [json.loads(line) for line in path.read_bytes().splitlines()] == expected_rows
            info = json.loads(stats.read_bytes())
            assert info["columns"] == name.lower() and info["lines_read"] == 6
            assert info["candidate_lines"] == 5 and info["skipped_candidates"] == 1
            assert info["written_results"] == 3 and info["duplicates_removed"] == 1
            assert f"columns={name.lower()}" in record and "skipped_candidates=1" in record
    task("scan", *query, "--columns", "A, B", "--format", "txt", "-o", "all", "--no-dedupe")
    assert len((folder / "all.txt").read_bytes().splitlines()) == 4
    task("--cli", answers=f'"{source}"\n\nstation\n\n新建目录\ntxt\nab\n'.encode())
    assert (custom_json.parent / "rg_ab_results.txt").read_bytes() == b"b:station\na:station\n"
    for invalid in ("aa", "A,,B", ",A", "ab,", "extra"):
        task("scan", *query, "--columns", invalid, "-o", "invalid.csv", success=False)
    assert not (folder / "invalid.csv").exists()
    task("dedupe", "-p", readings, "--columns", "ab", "-o", "invalid.txt", success=False)

    # A multibyte character crosses a JSON escape buffer boundary. Check both
    # normalized fields and the original control characters in the metadata.
    long_note = "x" * 65535 + '雪"\\' + "z" * 65534 + '\tline\x01'
    original = "zone:station:" + long_note
    readings.write_bytes(original.encode())
    task("scan", "-p", readings, "-k", "station", "--columns", "full", "--keep-matches",
         "--output-dir", folder, "-o", "notes.jsonl", "--quiet")
    row = json.loads((folder / "notes.jsonl").read_bytes())
    assert row["C"] == long_note.replace("\t", " ").replace("\x01", "")
    assert row["matches"] == "station" and row["line"] == 1 and row["source_line"] == original
    task("dedupe", "-p", source, "--output-dir", folder, "-o", "按站点", "--resume", "--quiet")
    assert (folder / "按站点.txt").read_bytes() == expected
    assert not list(folder.glob("*.rgs-resume"))
    task("scan", *scan, "-o", "nested/result.txt", success=False)
    task("scan", "-p", source, "-k", "station", "-o", source, success=False)
    task("dedupe", "-p", source, "--summary", source, success=False)
    task("scan", *scan, "-o", "name.csv", "--summary", folder / "name.csv", success=False)
    task("scan", *scan, "-o", "name.csv", "--summary", history, success=False)
    task("scan", *scan, "-p", "missing.txt", "-o", "name.csv", success=False)
    assert (folder / "name.csv").read_bytes().startswith(b"\xef\xbb\xbfA,B,C\nb,station,2")
    record = task("scan", *scan, "-o", "committed.txt", "--summary", folder, success=False)
    assert "published=yes" in record and "error=" in record
    assert (folder / "committed.txt").is_file()
    assert not list(folder.glob("*.tmp.*"))
    assert source.read_bytes() == b"b:station:2\na:station:1\nb:station:2\n"
    assert not list(root.glob("*.log"))
    for mode, args in [("scan", [*scan, "--threads", "-1"]),
                       ("dedupe", ["-p", source, "--memory", "5oops"]),
                       ("scan", [*scan, "--keyword-file", "does-not-exist.txt"])]:
        record = task(mode, *args, success=False)
        assert "phase=检查参数" in record and "published=no" in record
    records = history.read_bytes()
    for option in ("--help", "--version", "--self-test"):
        subprocess.run([binary, option], cwd=root, check=True, capture_output=True, timeout=30)
    assert history.read_bytes() == records


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(Path(sys.argv[1]).resolve(), Path(temp))
    print("output directory test ok")
