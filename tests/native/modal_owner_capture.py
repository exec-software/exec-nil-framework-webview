#!/usr/bin/env python3
"""Compare provider and window-manager visibility changes with WebKit mock capture on X11."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from threading import Thread
from time import monotonic, sleep


def until(probe, label, timeout=10):
    deadline = monotonic() + timeout
    while monotonic() < deadline:
        if result := probe():
            return result
        sleep(.025)
    raise AssertionError(label)


def native(*command):
    return subprocess.run(command, capture_output=True, text=True, timeout=4).stdout.strip()


class MockAudioPage(BaseHTTPRequestHandler):
    calls = []
    last_pcm = 0.0

    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path != "/":
            self.send_error(404)
            return
        payload = b"""<!doctype html><button>Capture</button><script>
        const post = name => fetch('/' + name, {method:'POST'}).catch(() => {});
        let capture;
        document.querySelector('button').onclick = async () => {
          try {
            const context = new AudioContext();
            await context.resume();
            const track = await navigator.mediaDevices.getUserMedia({audio: true, video: false});
            const source = context.createMediaStreamSource(track);
            const processor = context.createScriptProcessor(2048, 1, 1);
            processor.onaudioprocess = event => {
              if (event.inputBuffer.getChannelData(0).some(sample => Math.abs(sample) > .001)) void post('pcm');
              event.outputBuffer.getChannelData(0).fill(0);
            };
            source.connect(processor);
            processor.connect(context.destination);
            capture = {context, track, source, processor};
            void post('granted');
          } catch { void post('denied'); }
        };
        </script>"""
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def do_POST(self):
        if self.path not in ("/pcm", "/granted", "/denied"):
            self.send_error(404)
            return
        self.calls.append(self.path)
        if self.path == "/pcm":
            type(self).last_pcm = monotonic()
        self.send_response(204)
        self.end_headers()


def verify(args, root, action, marked):
    MockAudioPage.calls.clear()
    MockAudioPage.last_pcm = 0.0
    prefix = "NIL Owner Fixture "
    command = root / "command"
    command.write_text("")
    log = root / "capture.log"
    env = os.environ | {"LD_PRELOAD": str(args.trace), "GDK_BACKEND": "x11", "PULSE_SERVER": f"unix:{root}/no-pulse"}
    with ThreadingHTTPServer(("127.0.0.1", 0), MockAudioPage) as server, log.open("w") as output:
        listener = Thread(target=server.serve_forever, daemon=True)
        listener.start()
        url = f"http://127.0.0.1:{server.server_port}/"
        process = subprocess.Popen([args.interpreter, "--no-ai", args.program, "--", args.provider, url,
                                    action, command, "marked" if marked else "default"],
                                   env=env, stdout=output, stderr=output)
        try:
            def state():
                result = log.read_text(errors="replace")
                assert process.poll() is None, result
                return result

            until(lambda: "fixture armed" in state(), "native microphone permission armed")
            def window(role):
                return until(lambda: native("xdotool", "search", "--onlyvisible", "--name", f"^{prefix}{role}$"),
                             f"visible fixture {role}").splitlines()[-1]
            recorder, owner = window("Recorder"), window("Parent")
            subprocess.run(["xdotool", "windowactivate", "--sync", recorder, "mousemove", "--window", recorder, "35", "17", "click", "1"],
                           timeout=4, check=True)
            until(lambda: MockAudioPage.calls.count("/pcm") >= 4, "explicit click started native mock PCM")
            assert MockAudioPage.calls.count("/granted") == 1 and "/denied" not in MockAudioPage.calls

            if action == "wm-revoked":
                command.write_text("revoke")
                until(lambda: "fixture child revoked first" in state(), "the retained child revoked before the owner state")
            command.write_text("change")
            if action.startswith("wm-"):
                subprocess.run(["xdotool", "windowminimize", owner], timeout=4, check=True)
            until(lambda: "fixture unrelated and default modals retained" in state(), "checked retained sibling and witness")
            ending = marked and action != "wm-revoked"
            destroy = f"fixture destroy {prefix}Recorder"
            setter = f"fixture setter {prefix}Recorder"
            finalize = f"fixture finalize {prefix}Recorder"
            if ending:
                assert "fixture close event delivered" in state()
                trace = state()
                owner_action = f"fixture {action} {prefix}Parent"
                if action == "wm-minimize":
                    owner_action = f"fixture state minimized {prefix}Parent"
                assert finalize in trace and destroy in trace and owner_action in trace, trace
                if action == "wm-minimize":
                    assert trace.index(owner_action) < trace.index(destroy), trace
                else:
                    assert trace.index(destroy) < trace.index(owner_action), trace
                    assert trace.index(finalize) < trace.index(owner_action), trace
                assert setter not in trace, trace
            else:
                if action != "hide":
                    until(lambda: setter in state(), "existing immediate GTK/WM capture revoke")
                trace = state()
                assert destroy not in trace and finalize not in trace, trace
                assert "fixture close event delivered" not in trace
            if ending or action != "hide":
                until(lambda: monotonic() - MockAudioPage.last_pcm > .35, "capture stopped after the visibility action", timeout=3)
            if action.startswith("wm-"):
                trace = state()
                assert f"fixture state minimized {prefix}Parent" in trace
                assert f"fixture minimize {prefix}Parent" not in trace
                if action == "wm-revoked":
                    assert trace.count(setter) == 1 and trace.index(setter) < trace.index(f"fixture state minimized {prefix}Parent")
            command.write_text("finish")
            assert process.wait(timeout=8) == 0, log.read_text()
            trace = log.read_text()
            if ending:
                assert "GObject-CRITICAL" not in trace
            print(f"{action}, {'marked' if marked else 'default'}")
            print("\n".join(line for line in trace.splitlines() if line.startswith("fixture ")))
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)
            server.shutdown()
            listener.join(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("interpreter", "program", "provider", "trace", "window-manager"):
        parser.add_argument("--" + name, required=True, type=lambda value: Path(value).resolve(strict=True))
    parser.add_argument("--baseline", action="store_true")
    args = parser.parse_args()
    if not os.environ.get("DISPLAY") or not os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
        parser.error("Use a private X11 display and D-Bus session.")
    symbols = subprocess.check_output(["readelf", "--dyn-syms", "-W", args.provider], text=True)
    assert "nilwebview_fixture_uses_mock_capture" in symbols
    with subprocess.Popen([args.window_manager], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as manager:
        try:
            until(lambda: "window id" in native("xprop", "-root", "_NET_SUPPORTING_WM_CHECK"), "private window manager")
            for marked in ((False,) if args.baseline else (False, True)):
                actions = ("hide", "minimize", "wm-minimize", "wm-revoked") if marked else ("hide", "minimize", "wm-minimize")
                for action in actions:
                    with TemporaryDirectory(prefix="nil-modal-owner-") as directory:
                        verify(args, Path(directory), action, marked)
        finally:
            manager.terminate()
            manager.wait(timeout=5)


if __name__ == "__main__":
    main()
