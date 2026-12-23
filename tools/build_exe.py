#!/usr/bin/env python3
"""Build tools/dist/vcom.exe: vcom.py together with Python and pyserial.

usage: python tools/build_exe.py       Needs PyInstaller and pyserial (pip install pyinstaller pyserial).
The result runs on 64 bit Windows (the bitness and OS of the Python that builds it).

On 2026-12-05 Trend Micro Apex One quarantined the result at once on the development PC, so it has
never been run. tools/build_portable.py is the way in use.
"""
import os
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))


def main():
    with tempfile.TemporaryDirectory() as work:
        return subprocess.call([
            sys.executable, "-m", "PyInstaller", "--onefile", "--console", "--name", "vcom",
            "--python-option", "X utf8",  # redirected output is UTF-8, whatever the PC's code page
            "--distpath", os.path.join(TOOLS, "dist"), "--workpath", work, "--specpath", work,
            "--noconfirm", "--clean", "--log-level", "WARN", os.path.join(TOOLS, "vcom.py"),
        ])


if __name__ == "__main__":
    sys.exit(main())
