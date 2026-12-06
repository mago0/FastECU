#!/usr/bin/env python3
"""Compile/link the Linux or macOS Qt application. Never run or install it."""
from pathlib import Path
import subprocess
import os
import sys

component = Path(__file__).resolve().parents[1]
root = component.parents[1]
build = component / "build/application"
build.mkdir(parents=True, exist_ok=True)
macos = sys.platform == "darwin"
if macos:
    prefix = Path(os.environ["DEVBOX_PACKAGES_DIR"])
else:
    prefix = Path(subprocess.check_output(["pkg-config", "--variable=prefix", "Qt6RemoteObjects"], text=True).strip())
command = ["qmake", str(root / "FastECU.pro")]
repc = prefix / "libexec/repc"
if repc.is_file():
    # Split nix Qt packages keep this generator outside qtbase's libexec directory.
    command.append("QT_TOOL.repc.binary=" + str(repc))
subprocess.run(command, cwd=build, check=True)
subprocess.run(["make", "-j2"], cwd=build, check=True)
executable = build / ("FastECU.app/Contents/MacOS/FastECU" if macos else "FastECU")
if not executable.is_file():
    raise SystemExit("Application executable was not produced")
print(f"{'macOS' if macos else 'Linux'} Qt application built. It was NOT run or installed.")
