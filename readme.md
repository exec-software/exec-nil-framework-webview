# nil-webview

Open a desktop browser window from [Matrix](https://github.com/exec-software/exec-nil-framework),
load a page or inline HTML, and exchange JSON messages with JavaScript.
The Matrix application controls navigation and window lifetime. A native
provider connects it to the browser engine on each operating system.

[Support Execute Software on Ko-fi](https://ko-fi.com/execsoftware)

| Desktop | Browser provider | Build requirements |
| --- | --- | --- |
| Linux x86-64 | WebKitGTK | GTK 4, WebKitGTK 6.0 version 2.44 or newer, and pkg-config |
| Windows x86-64 | WebView2 | 64-bit MSVC, the pinned WebView2 SDK, and an installed WebView2 Runtime |
| macOS Intel and Apple Silicon | WKWebView | Xcode Command Line Tools with AppKit and WebKit |

See [platform support](docs/platform-support.md) for package names,
threading requirements, and the scope of the browser tests. There is no
Android provider.

## Build and try the example

The [message console](examples/message-console/src/main.matrix) opens a
[local HTML page](examples/message-console/assets/index.html). Type a
message and choose **Send to Matrix** to see its JSON and any available
sender information in the terminal. The example requires no HTTP server.

Use CMake 3.20 or later, a C++17 compiler, Node.js for tests, and the
platform dependencies above. The example runner uses Python 3 and a
NIL compiler, interpreter, and standard library with the `webview.v1`
bridge. [framework-revision.txt](framework-revision.txt) pins the framework
source used for provider checks.

On Linux or macOS, build the provider and run the shared tests from the
repository root.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel 2
ctest --test-dir build -C Release --output-on-failure
```

On Windows, fetch the verified SDK into a new directory first. In PowerShell
with a Visual Studio generator, use the following commands.

```powershell
New-Item -ItemType Directory -Force .deps | Out-Null
python scripts/fetch-webview2.py --output .deps/webview2-sdk
cmake -S . -B build -A x64 "-DNILWEBVIEW_WEBVIEW2_SDK=$PWD/.deps/webview2-sdk"
cmake --build build --config Release --parallel 2
ctest --test-dir build -C Release --output-on-failure
```

Set `NIL_SDK` to the directory containing the NIL tools and `nilstd/`.
Pass the **absolute path to a trusted library**. The provider runs as native
code inside the application process.

```sh
# Linux
python3 scripts/run-example.py --provider "$PWD/build/native/libnilwebview.so"

# macOS with a single-configuration generator
python3 scripts/run-example.py --provider "$PWD/build/native/libnilwebview.dylib"
```

```powershell
# Windows with a Visual Studio generator
python scripts/run-example.py --provider "$PWD/build/native/Release/nilwebview.dll"
```

The runner compiles the example and supplies the HTML path. For a source
build, use `--compiler`, `--interpreter`, and `--nilstd` to specify the
tools and standard library separately. Close the native window to exit.

## Use the Matrix source package

For an application that uses Git dependencies, choose a NIL SDK with both
[source package support](https://github.com/exec-software/exec-nil-framework/blob/874621388dc3ea280c11245ae317490b0163c202/docs/tools/packages.md)
and the `webview.v1` bridge. The provider test pin predates source packages.

Add the following dependency to the project object in `nil.project.nildata`.
If the array already exists, add just the item.

```text
  dependencies is an array
    item is an object
      name is "nilwebview"
      git is "https://github.com/exec-software/exec-nil-framework-webview.git"
      commit is "5d2c8d32c11f615da50cf52437e09d7ea35f9089"
    end object
  end array
```

Import `nilwebview` with `read nilwebview` and remove any direct include path
to this checkout's `src/`. From the application directory, run
`nilbuild fetch`, commit `nil.lock.nildata`, and run `nilbuild build --locked`.

The [package](nil.package.nildata) supplies the Matrix API. Build and deploy
the native provider from the matching revision and ensure the browser runtime
is installed on the target machine.

## Handle messages and navigation

1. Call `configure` with the provider path, then `create-window`. Poll with
   `poll-event` on the creating UI thread until the window is `Ready`.
2. Call `show-window`, then `navigate` or `load-html`. Only one navigation or
   script operation can be active per window. Match completions by window
   and operation ID.
3. Send JSON-serializable data from the page with the bridge below. Matrix
   receives a `PageMessage` event containing JSON text.
4. On `CloseRequested`, call `close-window` to release the window. A timeout
   also requires closing the window before creating a replacement.

```javascript
window.nilwebview.post({ kind: "message", text: "Hello from the page" });
```

Treat messages as untrusted input. Require native proof of origin or frame
identity when an action depends on it. A sender URL alone cannot establish
origin. GTK supplies no authenticated sender metadata.

Each `navigate` authorizes one initial HTTP, HTTPS, or `about:blank` request.
The provider cancels redirects and page-initiated document loads and reports
`NavigationRequested`. Validate the destination and wait for the previous
operation to finish before explicitly navigating again. Same-document URL
changes and ordinary subresource loads follow browser behavior.

See the [API contract](docs/api.md) for synchronous JavaScript evaluation,
event ownership, deadlines, payload limits, and queue capacity. The
[migration guide](docs/migration.md) maps the older Ny API to this interface.

## Optional Linux desktop features

The Linux provider adds [window controls](docs/api.md#window-state-and-controls),
[file and folder dialogs](docs/api.md#folder-selection), clipboard operations,
a desktop tray, [spelling suggestions](docs/api.md#native-spelling-suggestions),
and [isolated previews](docs/api.md#isolated-loopback-preview). Import the
companion modules you need. These modules require matching runtime intrinsics
in your NIL SDK as well as the provider. The portable CI pin covers the base
API. The package example above pins an earlier revision, so select a commit
containing the extensions before using them.

A Linux launcher can set `NILWEBVIEW_APP_ID` to a valid reverse-DNS application
ID before GTK initializes. GTK uses the ID for native window association on X11
and Wayland. Set it to the basename of the installed `.desktop` file, without
its extension. Unset and invalid values leave GTK's existing identity intact.

The Linux provider supports an optional software graphics policy. Call
`nilwebview.graphics::disable-graphics-acceleration` after configuring the
provider and before creating the first window to disable WebKit hardware
acceleration and WebGL for all views in that context, including isolated
previews. Providers without this optional extension return an error.

### Inspect an isolated preview

With the WebKitGTK web-process extension development files installed, the Linux
build can inspect the rendered text and console diagnostics of its currently
visible isolated Preview. Install `preview-inspection/libnilwebview-preview-inspection.so`
beside the provider. Only the Preview's isolated WebKit context loads it. The
Matrix Preview API returns a bounded observation through a window-owned ticket.

### Capture an approved window

The optional Matrix `nilwebview.screenshot` API can request one window from an
X11 desktop through the system chooser. It requires a mapped native parent
and a Screenshot v3 portal advertising the Window target. The caller asks
for explicit per-call approval before beginning. The desktop chooses the
window. The provider transfers a metadata-free PNG in bounded Base64 chunks
and releases the request when its native parent is hidden or closed.
[Screenshot portal reference](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Screenshot.html)

The optional Matrix `nilwebview.named_screenshot` API prepares one visible,
case-insensitive title match on a local X11 desktop. Keep its title and
one-use ticket in the trusted native approval flow. Prepare reads no pixels.
After the user approves that exact ticket, the provider rechecks window
identity, stacking, and ownership before returning a metadata-free PNG. It
requires an EWMH window manager and refuses composited, obscured, clipped,
or unsupported-visual windows. Native X11 clients share trust in
the server and window manager. Window titles do not authenticate a process.

Native hosts can also verify whether the prepared target is one of the
context’s live X11 surfaces. The owned-only begin operation verifies that
identity again before capture. For an owned 32-bit GTK window, the provider
requires an appropriate Render visual and opaque pixels. It reads the exact
client drawable even when the window manager’s immediate frame is redirected.

### Open a local text file

The Linux build also produces `build/native/nilwebview-open-text`. An application
can run it from a verified working directory with that directory’s absolute
path, a single local filename, `text/plain` or `text/markdown`, and the
SHA-256 digest of the approved bytes. It checks the file and passes the original
path to the installed handler for the requested text type. Applications should
authorize the file before launching the helper.

## Embed a browser in a Linux window

The optional [child view](docs/api.md#optional-linux-child-view) mounts
WebKit in an empty GTK4 row or column owned by `nil.std.ui`. Import
`nilwebview.mount` and call `mount-view` with that slot. Poll both event
queues on the same UI thread. Closing the view releases the slot.

Use a source revision containing the mount module, a framework with the
`webview.v1.mount` intrinsic, and the [GTK4 provider extension](docs/platform-support.md#dependencies-and-builds).
The package example above and the portable CI pin predate child views.
The standard window API remains available on all supported desktops.

## Test coverage and license

CTest checks shared provider logic and the JavaScript transport. The
[platform workflow](.github/workflows/test.yml) additionally runs real
browser consumers through textual NIL, binary NIL, native compilation, and
JIT on each desktop. These checks apply to the source revisions under test.

Original project materials use the [MIT license](LICENSE). Browser engines,
loaders, and SDKs retain their own licenses and distribution terms.

[Contributing](CONTRIBUTING.md) · [Contributors](contributors.md) · [Security](SECURITY.md)
