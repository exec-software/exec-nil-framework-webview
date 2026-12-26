#!/usr/bin/env python3
"""Verify pixels and stale tickets in real GTK/WebKit on a disposable display."""

from argparse import ArgumentParser
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread
import os
import sys

from PIL import Image

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))
from process_support import run

RGB = {"a": ((213, 42, 68), (28, 219, 120)), "b": ((47, 67, 218), (214, 167, 36))}


def fixture_html(name, preview):
    if not preview:
        return b"<!doctype html><title>Synthetic owner document</title><body style='background:#0feaee'>Owner only"
    if name not in RGB:
        return None
    background, marker = RGB[name]
    return f"""<!doctype html><meta charset=utf-8><title>Snapshot Preview {name}</title>
<style>
body {{ margin:0; background:rgb{background}; }}
canvas {{ position:absolute; left:12px; top:14px; }}
#marker {{ position:absolute; left:400px; top:30px; width:110px; height:70px; background:rgb{marker}; }}
#below {{ position:absolute; top:2500px; height:10px; width:10px; background:orange; }}
</style>
<canvas width="352" height="256"></canvas><div id="marker"></div><div id="below"></div>
<script>
const canvas = document.querySelector('canvas');
const ctx = canvas.getContext('2d');
const image = ctx.createImageData(canvas.width, canvas.height);
let state = {93247813 if name == 'a' else 87134117};
for (let i=0; i<image.data.length; i++) {{
  state ^= state << 13; state ^= state >>> 17; state ^= state << 5;
  image.data[i] = (i % 4 === 3) ? 255 : state & 255;
}}
ctx.putImageData(image, 0, 0);
</script>""".encode()


@contextmanager
def serve(preview):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            body = fixture_html(self.path.removeprefix("/"), preview)
            if not body:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        worker = Thread(target=server.serve_forever)
        worker.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}"
        finally:
            server.shutdown()
            worker.join()


def private_env(root):
    env = {key: os.environ[key] for key in (
        "PATH", "LD_LIBRARY_PATH", "DISPLAY", "XAUTHORITY", "XDG_RUNTIME_DIR",
        "WAYLAND_DISPLAY", "GDK_BACKEND", "WEBKIT_DISABLE_SANDBOX_THIS_IS_DANGEROUS",
    ) if key in os.environ}
    for key in ("HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"):
        path = root / key
        path.mkdir(mode=0o700)
        env[key] = str(path)
    if "XDG_RUNTIME_DIR" not in env:
        path = root / "runtime"
        path.mkdir(mode=0o700)
        env["XDG_RUNTIME_DIR"] = str(path)
    return env | {"GTK_A11Y": "none", "GSETTINGS_BACKEND": "memory", "GIO_USE_VFS": "local",
                  "GSK_RENDERER": "cairo", "NO_AT_BRIDGE": "1"}


def verify_image(root, label, width, height, size):
    chunks = sorted(root.glob(f"{label}.*"), key=lambda path: int(path.suffix[1:]))
    assert len(chunks) >= 2 and chunks[0].suffix == ".0", chunks
    parts = []
    byte_offset = 0
    for chunk in chunks:
        assert byte_offset == int(chunk.suffix[1:])
        data = chunk.read_bytes()
        assert 0 < len(data) <= 196608
        parts.append(data)
        byte_offset += len(data)
    assert size == byte_offset
    with Image.open(BytesIO(b"".join(parts))) as image:
        assert image.format == "PNG" and image.size == (width, height) == (560, 395)
        pixels = image.convert("RGB")
        background, marker = RGB[label]
        assert pixels.getpixel((2, 2)) == background, pixels.getpixel((2, 2))
        assert pixels.getpixel((425, 45)) == marker, pixels.getpixel((425, 45))
        assert pixels.getpixel((450, 180)) == background
        assert pixels.getpixel((350, 220)) != background
        assert pixels.getpixel((548, 370)) == background


def main():
    parser = ArgumentParser(description=__doc__)
    for name in ("compiler", "interpreter", "stdlib", "provider"):
        parser.add_argument(f"--{name}", type=lambda path: Path(path).resolve(strict=True), required=True)
    parser.add_argument("--older-provider", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("--verify-expiry", action="store_true")
    args = parser.parse_args()
    if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        parser.error("start a disposable test X server or Wayland compositor first")
    with ExitStack() as resources:
        scratch = Path(resources.enter_context(TemporaryDirectory(prefix="nil-preview-snapshot-")))
        owner = resources.enter_context(serve(False))
        preview = resources.enter_context(serve(True))
        env = private_env(scratch)
        for kind in ("text", "binary"):
            page = scratch / f"preview-{kind}.nil"
            flags = ["--emit-binary-nil"] if kind == "binary" else []
            run([str(args.compiler), "--quiet", "--no-bundle", *flags, "-I", str(args.stdlib),
                 "-I", str(ROOT / "src"), "-o", str(page), str(ROOT / "tests/matrix/preview_snapshot.matrix")],
                cwd=scratch, env=env, evidence=scratch, label=f"compile-{kind}", timeout=60)
            providers = [("current", args.provider)]
            if args.older_provider:
                providers.append(("older", args.older_provider))
            if args.verify_expiry and kind == "text":
                providers.append(("expiry", args.provider))
            for label, provider in providers:
                capture = scratch / f"{kind}-{label}"
                capture.mkdir(mode=0o700)
                try:
                    run(["dbus-run-session", "--", str(args.interpreter), "--no-ai", "--memory-mode=safe", str(page),
                         str(provider), owner, preview, str(capture), label], cwd=scratch, env=env,
                        evidence=capture, label="native", timeout=38)
                except AssertionError as error:
                    logs = [(capture / f"native.{stream}").read_text() for stream in ("stdout", "stderr")]
                    raise AssertionError((kind, label, *logs)) from error
                stdout = (capture / "native.stdout").read_text()
                lines = [line for line in stdout.strip().splitlines() if not line.startswith("SpiRegistry daemon ")]
                assert lines.pop() == "Owned Preview snapshot contract passed.", lines
                if label == "current":
                    assert len(lines) == 2
                    for line, name in zip(lines, "ab", strict=True):
                        printed, *numbers = line.split()
                        assert printed == name
                        verify_image(capture, name, *map(int, numbers))
                else:
                    assert lines == [] and not list(capture.glob("a.*"))
                print(f"{kind} NIL, {label} provider: owned Preview snapshot verified.", flush=True)


if __name__ == "__main__":
    main()
