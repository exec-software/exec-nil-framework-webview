#!/usr/bin/env python3
"""Check renewable microphone deadlines and revocation in a private mock WebKit session."""

import argparse
import os
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread
from time import monotonic, sleep
from http.server import ThreadingHTTPServer
import subprocess

from modal_owner_capture import MockAudioPage, native, until


class RenewablePage(MockAudioPage):
    def do_GET(self):
        if self.path != "/":
            self.send_error(404)
            return
        payload = b"""<!doctype html><button>Capture</button><script>
        let capture;
        window.nilwebviewMicrophoneTrackLive = () => capture?.stream.getAudioTracks()[0]?.readyState === 'live';
        const signal = name => fetch('/' + name, {method: 'POST'}).catch(() => {});
        window.stopFixture = () => {
          if (!capture) return false;
          const {audio, stream, source, processor} = capture;
          capture = null;
          stream.getTracks().forEach(track => track.stop());
          processor.onaudioprocess = null;
          source.disconnect();
          processor.disconnect();
          void audio.close();
          return true;
        };
        document.querySelector('button').onclick = async () => {
          try {
            const audio = new AudioContext();
            await audio.resume();
            const stream = await navigator.mediaDevices.getUserMedia({audio: true, video: false});
            const source = audio.createMediaStreamSource(stream);
            const processor = audio.createScriptProcessor(2048, 1, 1);
            processor.onaudioprocess = event => {
              if (event.inputBuffer.getChannelData(0).some(sample => Math.abs(sample) > .001)) void signal('pcm');
              event.outputBuffer.getChannelData(0).fill(0);
            };
            source.connect(processor);
            processor.connect(audio.destination);
            capture = {audio, stream, source, processor};
            void signal('granted');
          } catch { void signal('denied'); }
        };
        </script>"""
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)


def verify(args, root, scenario):
    RenewablePage.calls.clear()
    RenewablePage.last_pcm = 0
    command = root / "command"
    log = root / "log"
    command.write_text("")
    with ThreadingHTTPServer(("127.0.0.1", 0), RenewablePage) as server, log.open("w") as output:
        worker = Thread(target=server.serve_forever, daemon=True)
        worker.start()
        env = os.environ | {"GDK_BACKEND": "x11", "PULSE_SERVER": f"unix:{root}/unused-pulse"}
        program = [args.interpreter, "--no-ai", args.program, "--", args.provider,
                   f"http://127.0.0.1:{server.server_port}/", scenario, command]
        try:
            with subprocess.Popen(program, env=env, stdout=output, stderr=output) as process:
                def active_log():
                    trace = log.read_text()
                    assert process.poll() is None, trace
                    return trace

                try:
                    until(lambda: "fixture armed" in active_log(), "native renewable session armed")
                    child = until(lambda: native("xdotool", "search", "--onlyvisible", "--name", "^NIL Renewable Recorder$"),
                                  "private recorder window").splitlines()[-1]
                    assert not RenewablePage.calls
                    subprocess.run(["xdotool", "windowactivate", "--sync", child, "mousemove", "--window",
                                    child, "35", "17", "click", "1"], check=True, timeout=4)
                    until(lambda: RenewablePage.calls.count("/pcm") >= 2, "the physical gesture started mock audio")
                    first = monotonic()
                    assert RenewablePage.calls.count("/granted") == 1
                    if scenario == "extend":
                        sleep(1.8)
                    command.write_text("first")
                    if scenario == "extend":
                        until(lambda: "fixture renewed" in active_log(), "capture renewed before initial deadline")
                        sleep(max(0, first + 4.05 - monotonic()))
                        before = RenewablePage.calls.count("/pcm")
                        until(lambda: RenewablePage.calls.count("/pcm") > before,
                              "original capture still produces PCM after first lease elapsed", timeout=.6)
                        command.write_text("past-original")
                        until(lambda: "fixture past original deadline" in active_log(), "original capture stays granted")
                        sleep(max(0, first + 5.9 - monotonic()))
                        command.write_text("past-renewal")
                    elif scenario == "legacy":
                        sleep(max(0, first + 4.0 - monotonic()))
                        command.write_text("past-renewal")
                    else:
                        until(lambda: "fixture interrupted" in active_log(), "original capture interrupted")
                        until(lambda: monotonic() - RenewablePage.last_pcm > .25, "native PCM stopped after revocation")
                        command.write_text("check")
                    until(lambda: "fixture ended and could not rearm" in active_log(), "renewal never resurrects a capture")
                    until(lambda: monotonic() - RenewablePage.last_pcm > .25, "audio is inactive after lease end")
                    assert RenewablePage.calls.count("/granted") == 1 and "/denied" not in RenewablePage.calls
                    if scenario == "stop-capture":
                        subprocess.run(["xdotool", "mousemove", "--window", child, "35", "17", "click", "1"],
                                       check=True, timeout=4)
                        until(lambda: "/denied" in RenewablePage.calls, "the original view cannot recapture")
                        assert RenewablePage.calls.count("/granted") == 1
                    command.write_text("done")
                    assert process.wait(timeout=5) == 0, log.read_text()
                finally:
                    if process.poll() is None:
                        process.terminate()
        finally:
            server.shutdown()
            worker.join(timeout=5)
    print(f"{scenario}: renewable microphone lease verified")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("interpreter", "program", "provider", "window-manager"):
        parser.add_argument("--" + name, required=True, type=lambda value: Path(value).resolve(strict=True))
    args = parser.parse_args()
    if not os.environ.get("DISPLAY") or not os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
        parser.error("Use a private X11 display and D-Bus session.")
    symbols = subprocess.check_output(["readelf", "--dyn-syms", "-W", args.provider], text=True)
    assert "nilwebview_fixture_uses_mock_capture" in symbols
    with subprocess.Popen([args.window_manager], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as manager:
        try:
            until(lambda: "window id" in native("xprop", "-root", "_NET_SUPPORTING_WM_CHECK"), "private window manager")
            for action in ("extend", "legacy", "owner-hide", "pending-hide", "child-hide", "navigate", "stop-capture", "revoke"):
                with TemporaryDirectory(prefix="nil-renewable-microphone-") as directory:
                    verify(args, Path(directory), action)
        finally:
            manager.terminate()
            manager.wait(timeout=5)


if __name__ == "__main__":
    main()
