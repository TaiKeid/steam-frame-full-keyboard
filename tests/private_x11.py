"""Run the clipboard fixture only against disposable X servers it owns."""

import contextlib
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile


@contextlib.contextmanager
def display(executable, directory):
    server = subprocess.Popen(
        [executable, "-displayfd", "1", "-nolisten", "tcp", "-noreset",
         "-screen", "0", "320x240x24"],
        stdout=subprocess.PIPE,
    )
    try:
        if not select.select([server.stdout], [], [], 5)[0]:
            raise RuntimeError("Xvfb did not announce its display")
        number = server.stdout.readline().strip().decode("ascii")
        if not number.isdecimal() or server.poll() is not None:
            raise RuntimeError("Xvfb did not start")
        (directory / ("X" + number)).touch()
        yield ":" + number
    finally:
        server.terminate()
        server.wait(timeout=5)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        sockets = root / "x11"
        sockets.mkdir()
        env = {**os.environ, "XDG_RUNTIME_DIR": tmp}
        for name in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"):
            env.pop(name, None)
        with display(sys.argv[1], sockets) as first:
            subprocess.run([sys.argv[2], "--private-x11", tmp, first], env=env,
                           check=True, timeout=10)
            with display(sys.argv[1], sockets) as second:
                subprocess.run([sys.argv[2], "--private-x11", tmp, first, second], env=env,
                               check=True, timeout=10)
