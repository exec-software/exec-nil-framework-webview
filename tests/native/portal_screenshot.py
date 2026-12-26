"""Qualify window selection through a private synthetic Portal and real GTK owners."""

import argparse
import base64
import binascii
import json
from io import BytesIO
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import zlib

from gi.repository import Gio, GLib
from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
NAME = "org.freedesktop.portal.Desktop"
PATH = "/org/freedesktop/portal/desktop"
SCREENSHOT = "org.freedesktop.portal.Screenshot"
REQUEST = "org.freedesktop.portal.Request"
BUS = "org.freedesktop.DBus"
BUS_PATH = "/org/freedesktop/DBus"
PORTAL_XML = f"""<node><interface name='{SCREENSHOT}'>
  <property name='version' type='u' access='read'/>
  <property name='AvailableTargets' type='u' access='read'/>
  <method name='Screenshot'>
    <arg type='s' direction='in'/><arg type='a{{sv}}' direction='in'/><arg type='o' direction='out'/>
  </method>
</interface></node>"""
REQUEST_XML = f"""<node><interface name='{REQUEST}'>
  <method name='Close'/><signal name='Response'><arg type='u'/><arg type='a{{sv}}'/></signal>
</interface></node>"""


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", binascii.crc32(kind + data))


def fixture_png():
    width, height = 16, 8
    rows = (b"\0" + bytes([22, 107, 194]) * width) * height
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"tEXt", b"Fixture comment\0PRIVATE PORTAL METADATA")
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class Portal:
    def __init__(self, status, image, target):
        self.status = status
        self.image = image
        self.windows = []
        self.closed = []
        self.target = target
        self.queries = 0
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        result = self.bus.call_sync(BUS, BUS_PATH, BUS, "RequestName", GLib.Variant("(su)", (NAME, 4)),
                                    GLib.VariantType.new("(u)"), Gio.DBusCallFlags.NONE, 2000, None)
        assert result.unpack() == (1,), result
        interface = Gio.DBusNodeInfo.new_for_xml(PORTAL_XML).interfaces[0]
        self.request = Gio.DBusNodeInfo.new_for_xml(REQUEST_XML).interfaces[0]
        self.bus.register_object(PATH, interface, self.capture, self.get, None)

    def get(self, _bus, _sender, _path, _interface, field):
        self.queries += 1
        value = self.status if field == "version" else self.target
        return GLib.Variant("u", value)

    def capture(self, _bus, sender, _path, _interface, _method, args, answer):
        window, options = args.unpack()
        self.windows.append((window, options))
        token = options["handle_token"]
        path = f"{PATH}/request/{sender[1:].replace('.', '_')}/{token}"
        self.bus.register_object(path, self.request, self.close, None, None)
        answer.return_value(GLib.Variant("(o)", (path,)))
        if len(self.windows) == 1:
            fields = {"uri": GLib.Variant("s", self.image.as_uri())}
            self.bus.emit_signal(sender, path, REQUEST, "Response", GLib.Variant("(ua{sv})", (0, fields)))

    def close(self, _bus, _sender, path, _interface, _method, _args, answer):
        self.closed.append(path)
        answer.return_value(GLib.Variant("()", ()))


def run_behavior(arguments):
    with TemporaryDirectory(prefix="nil-window-portal-") as folder:
        scratch = Path(folder)
        image = scratch / "selected.png"
        image.write_bytes(fixture_png())
        image.chmod(0o600)
        target = 1 if arguments.target == "screen" else 2
        portal = Portal(arguments.version, image, target)
        loop = GLib.MainLoop()
        environment = os.environ | {
            "HOME": str(scratch), "XDG_DATA_HOME": str(scratch), "XDG_CONFIG_HOME": str(scratch),
            "XDG_CACHE_HOME": str(scratch), "GSETTINGS_BACKEND": "memory", "GTK_A11Y": "none",
            "NO_AT_BRIDGE": "1", "GSK_RENDERER": "cairo", "GDK_BACKEND": arguments.backend, "GIO_USE_VFS": "local",
        }
        if arguments.no_exporter:
            mode = "no-exporter"
        elif arguments.early_cancel:
            mode = "early-cancel"
        else:
            mode = "supported" if arguments.version == 3 else "unsupported"
        with subprocess.Popen([arguments.interpreter, "--no-ai", "--memory-mode=safe", arguments.program,
                               arguments.provider, mode, arguments.target], cwd=scratch, env=environment,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
            def check_exit():
                if process.poll() is None:
                    return GLib.SOURCE_CONTINUE
                loop.quit()
                return GLib.SOURCE_REMOVE

            def deadline():
                process.kill()
                loop.quit()
                return GLib.SOURCE_REMOVE

            GLib.timeout_add(40, check_exit)
            GLib.timeout_add_seconds(20, deadline)
            loop.run()
            stdout, stderr = process.communicate(timeout=3)
        assert process.returncode == 0, (stdout.decode(), stderr.decode())
        lines = stdout.decode().splitlines()
        if mode in ("unsupported", "no-exporter"):
            assert not portal.windows and not portal.closed, (portal.windows, portal.closed)
            if mode == "no-exporter":
                assert lines[-1] == "Unexportable parent was unavailable." and portal.queries == 0, lines
            else:
                assert lines[-1] == "Older portal was unavailable.", lines
            return
        early = mode == "early-cancel"
        assert lines[-1] == ("Cancelled export produced no request." if early else "Owned window portal passed."), lines
        assert (len(portal.windows), len(portal.closed)) == ((1, 0) if early else (2, 1)), (portal.windows, portal.closed)
        pattern = r"x11:[0-9a-f]+" if arguments.backend == "x11" else r"wayland:nilwv-portal-fixture-[0-9]+"
        assert all(re.fullmatch(pattern, parent) for parent, _ in portal.windows), portal.windows
        if not early:
            assert (portal.windows[0][0] == portal.windows[1][0]) == (arguments.backend == "x11"), portal.windows
        tokens = []
        for _, options in portal.windows:
            assert options["target"] == target and options["interactive"] is True and options["modal"] is True, options
            tokens.append(options["handle_token"])
        if not early:
            assert tokens[0] != tokens[1] and portal.closed[0].endswith(f"/{tokens[1]}"), (tokens, portal.closed)
        output = base64.b64decode(lines[-2], validate=True)
        assert output.startswith(b"\x89PNG\r\n\x1a\n") and b"PRIVATE PORTAL" not in output
        assert json.loads(lines[-3]) == {"status": "ready", "width": 16, "height": 8, "bytes": len(output)}
        with Image.open(BytesIO(output)) as received:
            assert received.format == "PNG" and received.size == (16, 8)
            assert received.convert("RGB").tobytes() == bytes([22, 107, 194]) * 16 * 8


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for argument in ("compiler", "interpreter", "stdlib", "provider"):
        parser.add_argument(f"--{argument}", type=lambda value: Path(value).resolve(strict=True), required=True)
    parser.add_argument("--program", type=Path)
    parser.add_argument("--version", type=int)
    parser.add_argument("--backend", choices=("x11", "wayland"), default="x11")
    parser.add_argument("--target", choices=("window", "screen"), default="window")
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--no-exporter", action="store_true")
    modes.add_argument("--early-cancel", action="store_true")
    arguments = parser.parse_args()
    if arguments.backend == "wayland":
        if not os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY"):
            parser.error("Use an isolated Wayland socket with DISPLAY unset.")
    elif not os.environ.get("DISPLAY"):
        parser.error("Use an isolated X11 display.")
    if arguments.program:
        run_behavior(arguments)
        return
    with TemporaryDirectory(prefix="nil-window-portal-code-") as folder:
        for kind, flags in (("text", []), ("binary", ["--emit-binary-nil"])):
            program = Path(folder) / f"{kind}.nil"
            subprocess.run([arguments.compiler, "--quiet", "--no-bundle", *flags, "-I", arguments.stdlib,
                            "-I", ROOT / "src", "-o", program, ROOT / "tests/matrix/portal_screenshot.matrix"],
                           check=True, timeout=35)
            for version in ((3,) if arguments.no_exporter or arguments.early_cancel else (2, 3)):
                subprocess.run(["dbus-run-session", "--", sys.executable, __file__, *sys.argv[1:],
                                "--version", str(version), "--program", program], check=True, timeout=30)
    print(f"Synthetic {arguments.target} portal qualification passed on {arguments.backend} in both NIL encodings.")


if __name__ == "__main__":
    main()
