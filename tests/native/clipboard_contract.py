#!/usr/bin/env python3
"""Verify clipboard ownership and synthetic clipboard contents on private X11."""

import argparse
import ctypes as c
import os
from pathlib import Path
import subprocess
import tempfile
import time


class Text(c.Structure):
    _fields_ = [("data", c.c_char_p), ("size", c.c_uint64)]


class Result(c.Structure):
    _fields_ = [("size", c.c_uint32), ("code", c.c_int32), ("number", c.c_int64), ("text", Text)]


Context = c.c_void_p
Out = c.POINTER(Result)


class Provider(c.Structure):
    _fields_ = [
        ("abi_version", c.c_uint32), ("size", c.c_uint32), ("capabilities", c.c_uint64),
        ("name", c.c_char_p), ("build", c.c_char_p), ("probe", c.c_void_p),
        ("create", c.CFUNCTYPE(None, c.POINTER(Context), Out)),
        ("destroy", c.CFUNCTYPE(None, Context)),
        ("window", c.CFUNCTYPE(None, Context, Text, c.c_int64, c.c_int64, Out)),
        ("show", c.CFUNCTYPE(None, Context, c.c_int64, Out)),
        ("navigate", c.c_void_p), ("load_html", c.c_void_p), ("evaluate", c.c_void_p),
        ("poll", c.CFUNCTYPE(None, Context, c.c_int64, Out)),
        ("event_number", c.CFUNCTYPE(None, Context, c.c_int64, Text, Out)),
        ("event_text", c.c_void_p),
        ("release_event", c.CFUNCTYPE(None, Context, c.c_int64, Out)),
        ("close", c.CFUNCTYPE(None, Context, c.c_int64, Out)),
    ]


def out():
    result = Result()
    result.size = c.sizeof(Result)
    return result


def text(data=b""):
    return Text(data, len(data))


def until(probe, label, seconds=9):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        found = probe()
        if found:
            return found
        time.sleep(.035)
    raise AssertionError(label)


def abi_checks(filename):
    library = c.CDLL(str(filename))
    get_provider = library.nilwebview_provider_v1_get_api
    get_provider.argtypes = [c.c_uint32, c.c_uint32]
    get_provider.restype = c.POINTER(Provider)
    api = get_provider(1, c.sizeof(Provider)).contents
    clipboard = library.nilwebview_provider_v1_clipboard
    clipboard.argtypes = [Context, c.c_int64, c.c_int64, Text, Out]
    clipboard.restype = None

    def copy(context, window, command, argument=text()):
        result = out()
        clipboard(context, window, command, argument, c.byref(result))
        return result

    contexts = []
    try:
        assert copy(None, 1, 2, text(b"synthetic null context")).code == -3
        windows = []
        for name in (b"NIL clipboard owner A", b"NIL clipboard owner B"):
            context = Context()
            result = out()
            api.create(c.byref(context), c.byref(result))
            assert context and result.code == 0
            contexts.append(context)
            api.window(context, text(name), 480, 300, c.byref(result))
            assert result.code == 0 and result.number > 0
            window = result.number
            windows.append(window)

            def ready():
                api.poll(context, window, c.byref(result))
                assert result.code == 0
                snapshot = result.number
                if snapshot == 0:
                    return False
                api.event_number(context, snapshot, text(b"kind"), c.byref(result))
                assert result.code == 0
                kind = result.number
                api.release_event(context, snapshot, c.byref(result))
                assert result.code == 0
                return kind == 1

            until(ready, "native provider window ready")
            assert copy(context, window, 1).number == 0
            assert copy(context, window, 2, text(b"synthetic hidden window")).code == -5
            api.show(context, window, c.byref(result))
            assert result.code == 0
            until(lambda: copy(context, window, 1).number == 1, "mapped clipboard capability")

        a, b = contexts
        wa, wb = windows
        assert wa != wb and copy(a, wb, 2, text(b"synthetic foreign mapped window")).code == -3
        assert copy(b, wa, 1).code == -3
        assert copy(a, wa, 2, Text(None, 1)).code == -2
        assert copy(a, wa, 2, text(b"before\0after")).code == -2
        assert copy(a, wa, 2, text(b"\xc0\xaf")).code == -2
        assert copy(a, wa, 2, text(b"x" * 65537)).code == -2
        assert copy(a, wa, 1, text(b"unexpected")).code == -2
        assert copy(a, wa, 3).code == -2
        result = out()
        api.close(a, wa, c.byref(result))
        assert result.code == 0
        assert copy(a, wa, 2, text(b"synthetic closed window")).code == -3
    finally:
        for context in reversed(contexts):
            api.destroy(context)


def visible_window():
    search = subprocess.run(["xdotool", "search", "--onlyvisible", "--name", "^NIL Clipboard fixture$"],
                            capture_output=True, text=True, timeout=2)
    return next(iter(search.stdout.splitlines()), None)


def check_clipboard(interpreter, program, provider):
    expected = "Private native clipboard fixture.\nUnicode validation: λ ☀".encode()
    with tempfile.TemporaryFile() as output:
        with subprocess.Popen([interpreter, "--no-ai", program, "--", provider], stdout=output, stderr=output) as app:
            try:
                window = until(visible_window, "native clipboard fixture became visible")
                time.sleep(.3)
                subprocess.run(["xdotool", "windowfocus", "--sync", window, "mousemove", "--window", window, "240", "149", "click", "1"],
                               check=True, timeout=4)

                def clipboard_matches():
                    assert app.poll() is None, f"clipboard fixture exited before observation: {app.returncode}"
                    result = subprocess.run(["xsel", "--clipboard", "--output"],
                                            capture_output=True, timeout=2)
                    return result.returncode == 0 and result.stdout == expected

                until(clipboard_matches, "synthetic text did not reach the X11 clipboard")
                assert app.wait(timeout=14) == 0
            except Exception:
                output.seek(0)
                print(output.read().decode(errors="replace"))
                raise
            finally:
                if app.poll() is None:
                    app.terminate()
    until(lambda: not visible_window(), "native clipboard fixture closed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", type=Path, required=True)
    parser.add_argument("--interpreter", type=Path, required=True)
    parser.add_argument("--stdlib", type=Path, required=True)
    parser.add_argument("--provider", type=Path, required=True)
    parser.add_argument("--older-provider", type=Path, required=True)
    args = parser.parse_args()
    if not os.environ.get("DISPLAY") or not os.environ.get("DBUS_SESSION_BUS_ADDRESS") or os.environ.get("GDK_BACKEND") != "x11":
        parser.error("Use a private X11 display and D-Bus session with GDK_BACKEND=x11.")
    framework = Path(__file__).resolve().parents[2]
    fixture = framework / "tests/matrix/clipboard.matrix"
    abi_checks(args.provider.resolve())
    with tempfile.TemporaryDirectory(prefix="nil-clipboard-test-") as temporary:
        for binary in (False, True):
            program = Path(temporary) / ("clipboard-binary.nil" if binary else "clipboard-text.nil")
            flags = ["--emit-binary-nil"] if binary else []
            subprocess.run([args.compiler, "--quiet", "--no-bundle", *flags,
                            "--sdk-path", args.stdlib, "-I", framework / "src", "-o", program, fixture],
                           check=True, timeout=25)
            check_clipboard(args.interpreter.resolve(), program, args.provider.resolve())
            older = subprocess.run([args.interpreter, "--no-ai", program, "--", args.older_provider.resolve(), "older"],
                                   check=True, capture_output=True, text=True, timeout=18)
            assert "Provider without optional clipboard support remained usable." in older.stdout
    print("Native clipboard accepted synthetic text in textual and binary NIL, with scope, UTF-8 and older-provider checks.")


if __name__ == "__main__":
    main()
