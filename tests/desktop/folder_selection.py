#!/usr/bin/env python3
"""Exercise the real GTK4 folder chooser inside an isolated X11 display."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
TITLE = "^NIL folder selection fixture$"


def dialog_window(process):
    deadline = time.monotonic() + 20
    while process.poll() is None and time.monotonic() < deadline:
        found = subprocess.run(
            ["xdotool", "search", "--onlyvisible", "--name", TITLE],
            capture_output=True, text=True, timeout=3,
        ).stdout.splitlines()
        if found:
            return found[-1]
        time.sleep(0.05)
    raise RuntimeError("Native GTK folder dialog did not become visible")


def exercise(command, environment, action, folder):
    with subprocess.Popen(
        [*command, action], env=environment, stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd=folder.parent,
    ) as process:
        try:
            if action != "close":
                window = dialog_window(process)
                subprocess.run(["xdotool", "windowfocus", window], check=True, timeout=3)
                if action == "select":
                    subprocess.run(["xdotool", "key", "ctrl+l"], check=True, timeout=3)
                    subprocess.run(
                        ["xdotool", "type", "--clearmodifiers", str(folder)],
                        check=True, timeout=5,
                    )
                    subprocess.run(["xdotool", "key", "Return"], check=True, timeout=3)
                else:
                    subprocess.run(["xdotool", "key", "Escape"], check=True, timeout=3)
            output, errors = process.communicate(timeout=15)
        except Exception as error:
            if process.poll() is None:
                process.kill()
            output, errors = process.communicate(timeout=5)
            raise RuntimeError(f"{action} failed:\n{output}{errors}") from error
        if process.returncode:
            raise RuntimeError(f"{action} exited {process.returncode}:\n{output}{errors}")

    lines = output.splitlines()
    assert lines and lines[0] == "Hidden parent rejected", (action, output)
    if action == "close":
        assert len(lines) == 1, output
        return
    assert len(lines) == 2 and lines[1].startswith("PICKED "), output
    assert json.loads(lines[1][len("PICKED "):]) == (str(folder) if action == "select" else None), output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--interpreter", type=Path, required=True)
    parser.add_argument("--nilstd", type=Path, required=True)
    parser.add_argument("--provider", type=Path, required=True)
    args = parser.parse_args()

    required = ["DISPLAY", "DBUS_SESSION_BUS_ADDRESS"]
    if any(not os.environ.get(name) for name in required):
        parser.error("run this test under Xvfb and a private D-Bus session")
    fixture = ROOT / "tests/matrix/folder_selection.matrix"
    with tempfile.TemporaryDirectory(prefix="nilwebview-folder-") as directory:
        work = Path(directory).resolve()
        environment = os.environ | {
            "GDK_BACKEND": "x11",
            "GTK_USE_PORTAL": "0",
            "GIO_USE_VFS": "local",
            "GSETTINGS_BACKEND": "memory",
            "XDG_CACHE_HOME": str(work / "cache"),
            "XDG_CONFIG_HOME": str(work / "config"),
            "XDG_DATA_HOME": str(work / "data"),
        }
        folder = work / "chosen folder"
        folder.mkdir()
        for name, flags in (("text", []), ("binary", ["--emit-binary-nil"])):
            edition = work / f"{name}.nil"
            subprocess.run([
                str(args.compiler.resolve()), "--quiet", "--no-bundle", *flags,
                "--sdk-path", str(args.nilstd.resolve()), "-I", str(ROOT / "src"),
                "-o", str(edition), str(fixture),
            ], cwd=work, env=environment, check=True, timeout=60)
            command = [str(args.interpreter.resolve()), "--no-ai", str(edition),
                       "--", str(args.provider.resolve())]
            for action in ("select", "cancel", "close"):
                exercise(command, environment, action, folder)
            print(f"GTK folder selection, dismissal and parent close passed for {name} NIL.")


if __name__ == "__main__":
    main()
