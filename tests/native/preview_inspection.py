#!/usr/bin/env python3
"""Prove that bounded rendered text and console observation stay on the owned Preview."""

from argparse import ArgumentParser
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory
from threading import Thread

from preview_snapshot import ROOT, private_env, run


@contextmanager
def fixture(preview):
    class Page(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_GET(self):
            name = self.path.removeprefix("/")
            if not preview:
                body = b"<title>Private owner</title>PRIVATE-OWNER-TEXT<script>console.error('PRIVATE-OWNER-LOG')</script>"
            elif name in ("a", "b"):
                extra = "z" * 12400 if name == "b" else ""
                body = f"""<!doctype html><html><head><meta charset="utf-8"><title>Inspection {name}</title></head>
<body><p>Visible Preview {name} λ</p><p hidden>HIDDEN-FIXTURE-{name}</p>
<script>
document.body.append(' SCRIPT-RAN-{name}');
console.log('fixture-log-{name}');
console.warn('fixture-warning-{name}');
console.error('fixture-error-{name}');
</script>
<p>{extra}</p></body></html>""".encode()
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    with ThreadingHTTPServer(("127.0.0.1", 0), Page) as server:
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{server.server_port}"
        finally:
            server.shutdown()
            thread.join(timeout=4)


def verify(inspection, origin, name):
    assert inspection["status"] == "ready" and inspection["url"] == f"{origin}/{name}", inspection
    assert inspection["title"] == f"Inspection {name}"
    assert inspection["text"].startswith(f"Visible Preview {name} λ") and len(inspection["text"].encode()) <= 12000
    assert inspection["truncated"] == (name == "b")
    assert f"SCRIPT-RAN-{name}" in inspection["text"], inspection["text"][:90]
    assert inspection["messages"] >= 3, inspection["messages"]
    problems = {(row["level"], row["text"]) for row in inspection["problems"]}
    assert {("warning", f"fixture-warning-{name}"), ("error", f"fixture-error-{name}")} <= problems, problems
    other = "b" if name == "a" else "a"
    assert not any(f"fixture-{level}-{other}" in text for _, text in problems for level in ("warning", "error")), problems
    serialized = json.dumps(inspection)
    assert "PRIVATE-OWNER-TEXT" not in serialized and "PRIVATE-OWNER-LOG" not in serialized and "HIDDEN-FIXTURE" not in serialized


def main():
    parser = ArgumentParser(description=__doc__)
    for name in ("compiler", "interpreter", "stdlib", "provider"):
        parser.add_argument(f"--{name}", required=True, type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("--older-provider", type=lambda path: Path(path).resolve(strict=True))
    args = parser.parse_args()
    if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
        parser.error("Start an isolated Xvfb or Weston display first.")
    with TemporaryDirectory(prefix="nil-preview-inspect-") as folder, fixture(False) as owner, fixture(True) as preview:
        scratch = Path(folder)
        env = private_env(scratch)
        for flavor, flags in (("text", []), ("binary", ["--emit-binary-nil"])):
            program = scratch / f"inspection-{flavor}.nil"
            run([str(args.compiler), "--quiet", "--no-bundle", *flags, "-I", str(args.stdlib),
                 "-I", str(ROOT / "src"), "-o", str(program), str(ROOT / "tests/matrix/preview_inspection.matrix")],
                cwd=scratch, env=env, evidence=scratch, label=f"compile-{flavor}", timeout=60)
            providers = {"current": args.provider}
            if args.older_provider:
                providers["older"] = args.older_provider
            for mode, provider in providers.items():
                log = f"{flavor}-{mode}"
                try:
                    run(["dbus-run-session", "--", str(args.interpreter), "--no-ai", "--memory-mode=safe",
                         str(program), str(provider), owner, preview, mode], cwd=scratch, env=env, evidence=scratch, label=log, timeout=42)
                except AssertionError:
                    print(*( (scratch / f"{log}.{pipe}").read_text() for pipe in ("stdout", "stderr") ))
                    raise
                lines = [line for line in (scratch / f"{log}.stdout").read_text().strip().splitlines()
                         if not line.startswith("SpiRegistry daemon ")]
                assert lines.pop() == "Owned Preview inspection passed.", len(lines)
                assert len(lines) == (3 if mode == "current" else 0), len(lines)
                for line, label in zip(lines, "abb"):
                    verify(json.loads(line), preview, label)
    print("Owned Preview text, bounded console diagnostics, cancellation, and independent owner documents passed.")


if __name__ == "__main__":
    main()
