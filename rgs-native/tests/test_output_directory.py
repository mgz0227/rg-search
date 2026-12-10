"""Exercise output directories and existing filename inputs in the dedupe wizard."""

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
        previous = set(app.glob("*.log"))
        result = subprocess.run([binary, "dedupe"], cwd=root, env=env, input=answers, capture_output=True, timeout=30)
        assert (result.returncode == 0) == success, result.stderr
        new_log, = set(app.glob("*.log")) - previous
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


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        exercise(Path(sys.argv[1]).resolve(), Path(temp))
    print("output directory test ok")
