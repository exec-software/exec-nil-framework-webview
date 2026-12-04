#!/usr/bin/env python3
"""Use physical X11 clicks to distinguish owner-group modality from app-wide modality."""

import argparse
import ctypes as c
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
from threading import Thread
from time import monotonic, sleep

from clipboard_contract import Context, Out, Provider, Text, out, text, until


class ClickPage(BaseHTTPRequestHandler):
    clicks = []

    def log_message(self, *_):
        pass

    def do_GET(self):
        page = b"""<!doctype html><button style="width:90%;height:90vh">Record click</button>
        <script>document.querySelector('button').onclick = event => {
          if (event.isTrusted) void fetch(location.pathname, {method:'POST'});
        };</script>"""
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.end_headers()
        self.wfile.write(page)

    def do_POST(self):
        self.clicks.append(self.path)
        self.send_response(204)
        self.end_headers()


def native(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True, timeout=5).stdout.strip()


def verify(path, address):
    library = c.CDLL(str(path))
    get_api = library.nilwebview_provider_v1_get_api
    get_api.argtypes = [c.c_uint32, c.c_uint32]
    get_api.restype = c.POINTER(Provider)
    api = get_api(1, c.sizeof(Provider)).contents
    navigate = c.CFUNCTYPE(None, Context, c.c_int64, Text, Out)(api.navigate)
    configure_modal = library.nilwebview_provider_v1_configure_modal
    configure_modal.argtypes = [Context, c.c_int64, c.c_int64, Out]
    configure_modal.restype = None

    context = Context()

    def invoke(operation, *args):
        result = out()
        operation(context, *args, c.byref(result))
        assert result.code == 0, (operation, result.code, result.text.data)
        return result.number

    def poll(window):
        while event := invoke(api.poll, window):
            kind = invoke(api.event_number, event, text(b"kind"))
            invoke(api.release_event, event)
            yield kind

    def wait_event(window, expected):
        until(lambda: expected in list(poll(window)), f"NIL WebView event {expected}")

    windows = {}

    def pump():
        for window in windows.values():
            list(poll(window))

    def make(role):
        window = invoke(api.window, text(f"NIL Modal Scope {role}".encode()), 280, 150)
        windows[role] = window
        wait_event(window, 1)
        invoke(navigate, window, text((address + "/" + role).encode()))
        wait_event(window, 3)
        return window

    def show(role, x, y):
        invoke(api.show, windows[role])
        def visible():
            pump()
            matches = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", f"^NIL Modal Scope {role}$"],
                                     capture_output=True, check=False, text=True, timeout=4).stdout
            return int(matches.strip()) if matches.strip() else None
        xid = until(visible, f"{role} shown")
        native("wmctrl", "-ir", hex(xid), "-e", f"0,{x},{y},-1,-1")

        def positioned():
            pump()
            lines = native("wmctrl", "-lG").splitlines()
            return any(int(parts[0], 16) == xid and abs(int(parts[2]) - x) < 40 and abs(int(parts[3]) - y) < 70
                       for parts in (line.split() for line in lines))
        until(positioned, f"{role} positioned")
        return str(xid)

    def click(role, xid, *, blocked=False):
        native("xdotool", "mousemove", "--window", xid, "90", "63", "click", "1")
        if blocked:
            deadline = monotonic() + .45
            while monotonic() < deadline:
                pump()
                sleep(.015)
            assert "/" + role not in ClickPage.clicks, f"{role} received input through its modal"
        else:
            def received():
                pump()
                return "/" + role in ClickPage.clicks
            until(received, f"{role} received physical input")
        ClickPage.clicks.clear()

    result = out()
    api.create(c.byref(context), c.byref(result))
    assert result.code == 0, result.text.data
    try:
        owner, secondary, outer, inner = (make(role) for role in ("owner", "secondary", "outer", "inner"))
        # The inner child is linked first, so attaching the outer child must carry its existing subtree.
        invoke(configure_modal, inner, outer)
        invoke(configure_modal, outer, owner)
        owner_xid = show("owner", 50, 90)
        secondary_xid = show("secondary", 700, 90)
        outer_xid = show("outer", 350, 370)
        inner_xid = show("inner", 700, 370)
        click("owner", owner_xid, blocked=True)
        click("outer", outer_xid, blocked=True)
        click("secondary", secondary_xid)
        click("inner", inner_xid)
        invoke(api.close, windows.pop("inner"))
        click("outer", outer_xid)
        click("owner", owner_xid, blocked=True)
        invoke(api.close, windows.pop("outer"))
        click("owner", owner_xid)
        click("secondary", secondary_xid)
    finally:
        for window in reversed(list(windows.values())):
            invoke(api.close, window)
        api.destroy(context)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--provider", required=True, type=Path)
    parser.add_argument("--window-manager", required=True, type=Path)
    args = parser.parse_args()
    if not os.environ.get("DISPLAY") or not os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
        parser.error("Run in a private X11 display and D-Bus session.")
    with (subprocess.Popen([args.window_manager], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as manager,
          ThreadingHTTPServer(("127.0.0.1", 0), ClickPage) as server):
        listener = Thread(target=server.serve_forever, daemon=True)
        listener.start()
        try:
            until(lambda: "window id" in native("xprop", "-root", "_NET_SUPPORTING_WM_CHECK"), "private window manager")
            verify(args.provider.resolve(strict=True), f"http://127.0.0.1:{server.server_port}")
        finally:
            manager.terminate()
            manager.wait(timeout=5)
            server.shutdown()
            listener.join(timeout=5)
    print("Nested modal input stayed within its native owner tree and the unrelated window remained interactive.")
