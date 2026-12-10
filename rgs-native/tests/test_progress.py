"""Check dedupe progress on a narrow POSIX terminal and in redirected logs."""

import fcntl
import os
from pathlib import Path
import pty
import re
import select
import struct
import subprocess
import sys
import tempfile
import termios
import unicodedata


def in_terminal(cmd, columns):
    master, slave = pty.openpty()
    try:
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 24, columns, 0, 0))
        result = subprocess.run(cmd, stdin=subprocess.DEVNULL, stdout=slave, stderr=slave, timeout=15)
        output = bytearray()
        while select.select([master], [], [], 0)[0]:
            output.extend(os.read(master, 8192))
        return result.returncode, output.decode("utf-8").replace("\r\n", "\n")
    finally:
        os.close(master)
        os.close(slave)


def exercise_progress(binary, root):
    source = root / "input.txt"
    source.write_bytes(b"a:sample:1\nb:sample:2\na:sample:1\n")
    cmd = [binary, "dedupe", "-p", source, "-o", root / "out.txt", "--parse", "simple"]
    columns = 45
    code, output = in_terminal(cmd, columns)
    assert code == 0, output
    status, summary, _ = output.partition("独立去重完成")
    log_path, _, status = status.partition("\n")
    assert log_path.startswith("去重日志: ") and Path(log_path.removeprefix("去重日志: ")).is_file(), output
    assert summary and status.endswith("\n") and status.count("\n") == 1, output
    assert status.count("\r") >= 2 and "扫描" in status and "最终回写" in status, output
    for frame in status.rstrip("\n").split("\r"):
        visible = re.sub(r"\x1b\[[0-?]*[ -/]*[@-~]", "", frame)
        width = sum(2 if unicodedata.east_asian_width(ch) in "WF" else 1 for ch in visible)
        assert width <= columns, frame

    logged = subprocess.run(cmd, capture_output=True, check=True, timeout=15)
    log = logged.stderr.decode("utf-8")
    assert "\r" not in log and "\x1b" not in log and log.endswith("\n"), log
    assert any("扫描" in line for line in log.splitlines()), log
    assert any("最终回写" in line for line in log.splitlines()), log

    code, output = in_terminal(cmd + ["--quiet"], columns)
    assert code == 0 and not output, output
    source.unlink()
    code, output = in_terminal(cmd, columns)
    progress, error, _ = output.partition("错误 / Error:")
    assert code != 0 and error and progress.endswith("\n"), output


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temp:
        os.environ["XDG_STATE_HOME"] = temp
        exercise_progress(Path(sys.argv[1]).resolve(), Path(temp))
    print("progress test ok")
