"""Qualify screenshot parenting on disposable Weston and private D-Bus sessions."""

import argparse
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import monotonic, sleep

HERE = Path(__file__).resolve().parent


def compile_exporter(arguments, root):
    protocol = arguments.protocol
    header = root / "xdg-foreign-server.h"
    source = root / "xdg-foreign-protocol.c"
    module = root / "portal-wayland-exporter.so"
    subprocess.run(["wayland-scanner", "server-header", protocol, header], check=True, timeout=10)
    subprocess.run(["wayland-scanner", "private-code", protocol, source], check=True, timeout=10)
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "wayland-server", "pixman-1", "xkbcommon"],
                                    text=True, timeout=10)
    subprocess.run(["cc", "-shared", "-fPIC", "-Wall", "-Wextra", "-Werror", "-I", arguments.weston_headers,
                    "-I", root, "-o", module, HERE / "portal_wayland_exporter.c", source, *shlex.split(flags)],
                   check=True, timeout=15)
    return module


def run_weston(arguments, root, module=None):
    root.mkdir(mode=0o700)
    runtime = root / "runtime"
    runtime.mkdir(mode=0o700)
    home = root / "home"
    home.mkdir(mode=0o700)
    gtk = arguments.gtk_libraries
    sysroot = arguments.weston_root
    libraries = sysroot / "usr/lib/x86_64-linux-gnu"
    env = os.environ.copy()
    for name in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS",
                 "XDG_CURRENT_DESKTOP", "DESKTOP_SESSION"):
        env.pop(name, None)
    modules = [entry for folder in (libraries / "libweston-13", libraries / "weston") for entry in folder.glob("*.so")]
    if module:
        modules.append(module)
    env.update(HOME=str(home), XDG_RUNTIME_DIR=str(runtime), WAYLAND_DISPLAY="portal-fixture",
               XDG_CACHE_HOME=str(home), XDG_CONFIG_HOME=str(home), XDG_DATA_HOME=str(home), XDG_STATE_HOME=str(home),
               DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={runtime / 'no-system-bus'}",
               LD_LIBRARY_PATH=f"{gtk}:{libraries / 'weston'}:{libraries}",
               WESTON_DATA_DIR=str(sysroot / "usr/share/weston"),
               XDG_DATA_DIRS=f"{sysroot / 'usr/share'}:/usr/share",
               WESTON_MODULE_MAP=";".join(f"{entry.name}={entry}" for entry in modules))
    config = root / "weston.ini"
    config.write_text(f"""[core]
shell={libraries / 'weston/desktop-shell.so'}
idle-time=0
[shell]
client={sysroot / 'usr/libexec/weston-desktop-shell'}
panel-position=none
locking=false
[input-method]
path={sysroot / 'usr/libexec/weston-keyboard'}
""")
    args = [sysroot / "usr/bin/weston", "--backend=headless", "--renderer=pixman", "--width=1200", "--height=800",
            "--socket=portal-fixture", f"--config={config}"]
    if module:
        args.append(f"--modules={module.name}")
    log = root / "weston.log"
    with log.open("w+") as output, subprocess.Popen(args, env=env, stdout=output, stderr=output) as compositor:
        try:
            limit = monotonic() + 8
            while not (runtime / "portal-fixture").is_socket() and monotonic() < limit and compositor.poll() is None:
                sleep(.03)
            assert (runtime / "portal-fixture").is_socket() and compositor.poll() is None, log.read_text()
            command = [sys.executable, HERE / "portal_screenshot.py", "--backend", "wayland"]
            for name in ("compiler", "interpreter", "stdlib", "provider"):
                command.extend((f"--{name}", getattr(arguments, name)))
            cases = (["--target", "window"], ["--target", "screen"], ["--early-cancel"]) if module else (["--no-exporter"],)
            for options in cases:
                subprocess.run([*command, *options], env=env, check=True, timeout=75)
        except BaseException:
            print(log.read_text(), file=sys.stderr)
            raise
        finally:
            if compositor.poll() is None:
                compositor.terminate()
                compositor.wait(timeout=6)
    if module:
        output = log.read_text()
        exported = re.findall(r"foreign-fixture sent (nilwv-portal-fixture-\d+)", output)
        retired = re.findall(r"foreign-fixture retired (nilwv-portal-fixture-\d+)", output)
        assert exported and set(exported) <= set(retired), output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    required = ("compiler", "interpreter", "stdlib", "provider", "weston-root", "weston-headers", "gtk-libraries")
    for name in required:
        parser.add_argument(f"--{name}", required=True, type=lambda value: Path(value).resolve(strict=True))
    parser.add_argument("--protocol", type=Path, default=Path("/usr/share/wayland-protocols/unstable/xdg-foreign/xdg-foreign-unstable-v2.xml"))
    args = parser.parse_args()
    with TemporaryDirectory(prefix="nil-wayland-portal-") as scratch:
        root = Path(scratch)
        exporter = compile_exporter(args, root)
        run_weston(args, root / "no-exporter")
        run_weston(args, root / "foreign-v2", exporter)
    print("Private Weston verified unavailable exports, asynchronous parenting, and retirement of exported handles.")


if __name__ == "__main__":
    main()
