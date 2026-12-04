"""Exercise named capture against synthetic windows on a fresh private Xvfb."""

import argparse
import base64
import ctypes as c
from io import BytesIO
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import time

from PIL import Image


ROOT = Path(__file__).resolve().parents[2]
TITLE = 'Editör "fixture" \\ page'
PRIVATE = "Unrelated Private App"
BLUE = 0x2456AB
GREEN = 0x3CA85F
RED = 0xE70020
TARGET = (870, 570, 220, 140)


def bind(module, name, result, *args):
    function = getattr(module, name)
    function.restype = result
    function.argtypes = args
    return function


class Windows:
    def __init__(self, env):
        # Pass the isolated display explicitly. Never open Xlib's default display.
        lib = c.CDLL("libX11.so.6")
        self.lib = lib
        pointer, xid, integer, unsigned, label = c.c_void_p, c.c_ulong, c.c_int, c.c_uint, c.c_char_p
        self.open = bind(lib, "XOpenDisplay", pointer, label)
        self.connection = self.open(env["DISPLAY"].encode())
        assert self.connection
        self.root = bind(lib, "XDefaultRootWindow", xid, pointer)(self.connection)
        self.close_display = bind(lib, "XCloseDisplay", integer, pointer)
        self.atom = bind(lib, "XInternAtom", xid, pointer, label, integer)
        self.simple = bind(lib, "XCreateSimpleWindow", xid, pointer, xid, integer, integer, unsigned, unsigned,
                           unsigned, xid, xid)
        self.map = bind(lib, "XMapRaised", integer, pointer, xid)
        self.unmap = bind(lib, "XUnmapWindow", integer, pointer, xid)
        self.destroy = bind(lib, "XDestroyWindow", integer, pointer, xid)
        self.move = bind(lib, "XMoveWindow", integer, pointer, xid, integer, integer)
        self.sync = bind(lib, "XSync", integer, pointer, integer)
        self.prop = bind(lib, "XChangeProperty", integer, pointer, xid, xid, xid, integer, integer, pointer, integer)
        self.selection = bind(lib, "XSetSelectionOwner", integer, pointer, xid, xid, xid)
        self.wm = self.window(1, 1, 1, 1, RED, mapped=False)
        self.words(self.root, "_NET_SUPPORTING_WM_CHECK", "WINDOW", self.wm)
        self.words(self.wm, "_NET_SUPPORTING_WM_CHECK", "WINDOW", self.wm)
        self.words(self.root, "_NET_CURRENT_DESKTOP", "CARDINAL", 0)

    def __enter__(self):
        return self

    def __exit__(self, _kind, _value, _traceback):
        self.close_display(self.connection)

    def flush(self):
        self.sync(self.connection, 0)

    def words(self, window, name, kind, *values):
        payload = (c.c_ulong * len(values))(*values)
        self.set_property(window, name, kind, 32, payload, len(values))

    def set_property(self, window, name, kind, format, payload, length):
        field = self.atom(self.connection, name.encode(), 0)
        datatype = self.atom(self.connection, kind.encode(), 0)
        self.prop(self.connection, window, field, datatype, format, 0, payload, length)

    def title(self, window, title):
        payload = title.encode()
        self.set_property(window, "_NET_WM_NAME", "UTF8_STRING", 8, payload, len(payload))

    def window(self, x, y, width, height, color, *, title=None, parent=None, mapped=True):
        window = self.simple(self.connection, self.root if parent is None else parent,
                             x, y, width, height, 0, 0, color)
        if title:
            self.title(window, title)
            self.words(window, "_NET_WM_DESKTOP", "CARDINAL", 0)
        if mapped:
            self.map(self.connection, window)
        return window

    def list(self, *windows):
        self.words(self.root, "_NET_CLIENT_LIST", "WINDOW", *windows)

    def cover(self):
        self.window(878, 575, 22, 15, RED)

    def shape(self, window):
        lib = c.CDLL("libXext.so.6")

        class Rectangle(c.Structure):
            _fields_ = [("x", c.c_short), ("y", c.c_short), ("width", c.c_ushort), ("height", c.c_ushort)]

        change = bind(lib, "XShapeCombineRectangles", None, c.c_void_p, c.c_ulong, c.c_int, c.c_int,
                      c.c_int, c.POINTER(Rectangle), c.c_int, c.c_int, c.c_int)
        rectangle = Rectangle(0, 0, 100, 100)
        change(self.connection, window, 0, 0, 0, c.byref(rectangle), 1, 0, 0)

    def redirect(self, target):
        lib = c.CDLL("libXcomposite.so.1")
        redirect = bind(lib, "XCompositeRedirectWindow", None, c.c_void_p, c.c_ulong, c.c_int)
        redirect(self.connection, target, 1)

    def reuse_id(self, target):
        # The original creating client reuses the same resource ID.
        self.destroy(self.connection, target)
        self.flush()
        xlib = c.CDLL("libX11-xcb.so.1")
        xcb = c.CDLL("libxcb.so.1")

        class Cookie(c.Structure):
            _fields_ = [("sequence", c.c_uint)]

        get_connection = bind(xlib, "XGetXCBConnection", c.c_void_p, c.c_void_p)
        create = bind(xcb, "xcb_create_window_checked", Cookie, c.c_void_p, c.c_uint8, c.c_uint32,
                      c.c_uint32, c.c_int16, c.c_int16, c.c_uint16, c.c_uint16, c.c_uint16, c.c_uint16,
                      c.c_uint32, c.c_uint32, c.POINTER(c.c_uint32))
        check = bind(xcb, "xcb_request_check", c.c_void_p, c.c_void_p, Cookie)
        connection = get_connection(self.connection)
        cookie = create(connection, 0, target, self.root, *TARGET, 0, 1, 0, 2, c.byref(c.c_uint32(RED)))
        assert not check(connection, cookie), "Xvfb did not reuse the fixture's XID"
        self.title(target, TITLE)
        self.words(target, "_NET_WM_DESKTOP", "CARDINAL", 0)
        self.map(self.connection, target)

    def compositor(self):
        atom = self.atom(self.connection, b"_NET_WM_CM_S0", 0)
        self.selection(self.connection, atom, self.wm, 0)


def status_and_pixels(lines, own_child):
    status = json.loads(lines[-2])
    png = base64.b64decode(lines[-1], validate=True)
    assert status == {"status": "ready", "width": TARGET[2], "height": TARGET[3], "bytes": len(png)}, status
    with Image.open(BytesIO(png)) as image:
        assert image.format == "PNG" and image.size == TARGET[2:]
        rgb = image.convert("RGB")
        colors = dict((color, count) for count, color in rgb.getcolors(3))
        own_pixel_count = 17 * 14 if own_child else 0
        expected = {BLUE.to_bytes(3).hex(): TARGET[2] * TARGET[3] - own_pixel_count}
        if own_child:
            expected[GREEN.to_bytes(3).hex()] = own_pixel_count
        assert {bytes(color).hex(): count for color, count in colors.items()} == expected, colors


def scenario(args, compiled, name, provider=None):
    with TemporaryDirectory(prefix="named-x11-owner-") as path:
        scratch = Path(path)
        checkpoint, control = scratch / "prepared.json", scratch / "approved.txt"
        environment = os.environ | {
            "HOME": path, "XDG_RUNTIME_DIR": path, "XDG_DATA_HOME": path, "XDG_CONFIG_HOME": path,
            "XDG_CACHE_HOME": path, "GSETTINGS_BACKEND": "memory", "GTK_A11Y": "none", "NO_AT_BRIDGE": "1",
            "GSK_RENDERER": "cairo", "GDK_BACKEND": "x11", "GIO_USE_VFS": "local",
        }
        with Windows(environment) as display:
            private = display.window(790, 520, 330, 250, RED, title=PRIVATE)
            target = display.window(*TARGET, BLUE, title=TITLE)
            display.list(private, target)
            extra = lambda **kw: display.window(1010, 120, 140, 160, RED, title="Editör alternate private", **kw)
            expected_name = "No visible window matches."
            query = "  EDITÖR  "
            guest = None
            mode = "refuse"
            own_child = name == "owned-child"
            if own_child:
                display.window(12, 12, 17, 14, GREEN, parent=target)
            if name in ("success", "owned-child", "hidden-duplicate", "wrong-owner"):
                mode = "wrong-owner" if name == "wrong-owner" else "success"
                if name == "hidden-duplicate":
                    display.list(private, target, extra(mapped=False))
            if name == "no-match":
                query = "missing synthetic window"
            if name == "initial-ambiguity":
                display.list(private, target, extra())
                expected_name = "More than one visible window matches."
            if name == "other-workspace":
                display.words(target, "_NET_WM_DESKTOP", "CARDINAL", 1)
            unavailable = ("initial-occlusion", "clipped", "shaped", "foreign-child", "compositor", "redirected")
            if name in unavailable:
                expected_name = "A visible and unobscured named window could not be verified"
            if name == "initial-occlusion":
                display.cover()
            if name == "clipped":
                display.move(display.connection, target, 1170, TARGET[1])
            if name == "shaped":
                display.shape(target)
            if name == "foreign-child":
                guest = Windows(environment)
                guest.window(12, 12, 17, 14, GREEN, parent=target)
                guest.flush()
                # The second creating client should have no role as a window manager.
                display.words(display.root, "_NET_SUPPORTING_WM_CHECK", "WINDOW", display.wm)
            if name == "compositor":
                display.compositor()
            if name == "redirected":
                display.redirect(target)
            if name.startswith("late-") or name in ("cancel", "hide-owner", "deny-external-owned"):
                mode = name
            if name == "unsupported-provider":
                expected_name = "provider does not support named window screenshots"
            display.flush()
            command = [args.interpreter, compiled, provider or args.provider, mode, query, checkpoint, control]
            with subprocess.Popen(command, cwd=scratch, env=environment, text=True, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE) as process:
                try:
                    if mode != "refuse":
                        deadline = time.monotonic() + 10
                        while not checkpoint.exists() and process.poll() is None and time.monotonic() < deadline:
                            time.sleep(0.015)
                        assert checkpoint.exists(), process.communicate(timeout=8)
                        approved = json.loads(checkpoint.read_text())
                        assert set(approved) == {"ticket", "title"} and approved["title"] == TITLE, approved
                        assert re.fullmatch(r"x11-[a-f0-9-]{36}", approved["ticket"]), approved
                        if name == "late-occlusion":
                            display.cover()
                        elif name == "late-ambiguity":
                            display.list(private, target, extra())
                        elif name == "late-hidden":
                            display.unmap(display.connection, target)
                            display.map(display.connection, target)
                        elif name == "late-renamed":
                            display.title(target, "Temporary fixture name")
                            display.title(target, TITLE)
                        elif name == "late-reused-id":
                            display.reuse_id(target)
                        elif name == "late-replaced":
                            display.destroy(display.connection, target)
                            display.list(private, display.window(*TARGET, BLUE, title=TITLE))
                        display.flush()
                        command_file = scratch / "pending.txt"
                        command_file.write_text("approve")
                        command_file.replace(control)
                    output, errors = process.communicate(timeout=12)
                finally:
                    if process.poll() is None:
                        process.kill()
                    if guest:
                        guest.close_display(guest.connection)
            lines = output.splitlines()
            assert process.returncode == 0, (name, output, errors)
            if name in ("compositor", "unsupported-provider"):
                assert lines[0] == "unavailable", (name, output)
            assert PRIVATE not in output and "alternate private" not in output, (name, output)
            if mode == "refuse":
                assert expected_name in output, (name, output, errors)
            elif mode in ("success", "wrong-owner"):
                status_and_pixels(lines, own_child)
            else:
                assert "named window changed" in output or "unobscured named window" in output or (
                    name == "late-ambiguity" and "More than one visible window matches." in output
                ) or (name == "deny-external-owned" and "not owned by this application context" in output), (name, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for value in ("compiler", "interpreter", "stdlib", "provider", "xvfb-run"):
        parser.add_argument("--" + value, required=True, type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--old-provider", type=lambda p: Path(p).resolve(strict=True))
    parser.add_argument("--case", action="append", default=[])
    parser.add_argument("--inside-fixture", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not args.inside_fixture:
        with TemporaryDirectory(prefix="nil-private-x11-") as scratch:
            environment = os.environ.copy()
            for name in ("DISPLAY", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS"):
                environment.pop(name, None)
            authority = Path(scratch) / "Xauthority"
            environment.update({"HOME": scratch, "XDG_RUNTIME_DIR": scratch,
                                "NILWEBVIEW_NAMED_FIXTURE_AUTHORITY": str(authority),
                                "PATH": f"{args.xvfb_run.parent}:/usr/bin:/bin"})
            subprocess.run([args.xvfb_run, "-a", "-f", authority, "-s", "-screen 0 1280x900x24 -nolisten tcp", "dbus-run-session", "--",
                            sys.executable, __file__, *sys.argv[1:], "--inside-fixture"],
                           check=True, env=environment, timeout=125)
        return
    authority = os.environ.get("NILWEBVIEW_NAMED_FIXTURE_AUTHORITY")
    if not authority or authority != os.environ.get("XAUTHORITY") or not Path(authority).is_file() or (
        not os.environ.get("DISPLAY", "").startswith(":") or "WAYLAND_DISPLAY" in os.environ
    ):
        parser.error("The private fixture display was not initialized by this runner.")
    names = args.case or ("success", "owned-child", "hidden-duplicate", "no-match", "initial-ambiguity",
                          "other-workspace", "initial-occlusion", "clipped", "shaped", "foreign-child", "compositor",
                          "redirected", "late-occlusion", "late-ambiguity", "late-hidden", "late-renamed",
                          "late-replaced", "late-reused-id", "wrong-owner", "hide-owner", "cancel", "deny-external-owned")
    with TemporaryDirectory(prefix="nil-named-screenshot-program-") as scratch:
        for kind, flags in (("text", []), ("binary", ["--emit-binary-nil"])):
            compiled = Path(scratch) / f"{kind}.nil"
            subprocess.run([args.compiler, "--quiet", "--no-bundle", *flags, "-I", args.stdlib, "-I", ROOT / "src",
                            "-o", compiled, ROOT / "tests/matrix/named_screenshot.matrix"], check=True, timeout=30)
            for name in names:
                scenario(args, compiled, name)
            if args.old_provider:
                scenario(args, compiled, "unsupported-provider", args.old_provider)
            print(f"Named X11 screenshot passed in {kind} NIL ({len(names)} private cases).", flush=True)


if __name__ == "__main__":
    main()
