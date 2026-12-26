# Matrix WebView API

Import `nilwebview`. The module uses the checked `webview.v1` framework bridge
on both interpreter and native routes. All calls belong to the creating UI
thread: the process main thread on macOS, the toolkit owner thread on Linux,
and the creating STA thread on Windows. No native callback enters Matrix;
the application polls events.

## Functions

| Function | Result | Meaning |
| --- | --- | --- |
| `configure(provider-path: text)` | `Result of Capabilities, text` | Select an explicit absolute trusted provider path. Repeating the same selection is allowed; switching an active context is rejected. |
| `create-window(title: text, width: number, height: number)` | `Result of Window, text` | Create a hidden pending window; dimensions are 1–16384. Poll for readiness. |
| `show-window(surface: Window)` | `Result of boolean, text` | Show a ready window. Success contains `yes`. |
| `navigate(surface: Window, url: text)` | `Result of Operation, text` | Start one HTTP, HTTPS or `about:blank` navigation. |
| `load-html(surface: Window, html: text)` | `Result of Operation, text` | Load inline HTML without a base URI. |
| `evaluate-function(surface: Window, body: text)` | `Result of Operation, text` | Execute a synchronous JavaScript function body; use an explicit `return` for a value. |
| `poll-event(surface: Window)` | `Result of PendingEvent, text` | Pump a bounded batch and return `Option.Some holding Event`, or `Option.None` when empty. |
| `close-window(surface: Window)` | `Result of boolean, text` | Invalidate the window and its outstanding operations/events. Closing twice is an error. |
| `select-folder(surface: Window, title: text)` | `Result of Operation, text` | Open the native modal folder chooser on a shown window. Import `nilwebview.folder`. |
| `select-file(surface: Window, title: text, filters: text)` | `Result of Operation, text` | Open a native modal file chooser on a shown window. Import `nilwebview.file`. |
| `save-file(surface: Window, title: text, suggested-name: text, filters: text)` | `Result of Operation, text` | Pick a local destination in a modal Save As dialog with a suggested filename. The matching file selection event supplies a path or cancellation. The caller controls writing and conflict handling. Import `nilwebview.file`. |
| `arm-microphone(surface: Window, document: text)` | `Result of number, text` | Arm one audio-only permission request on a visible, host-controlled recording document. Import `nilwebview.microphone`. |
| `arm-session-microphone(surface: Window, document: text)` | `Result of number, text` | Arm one audio-only permission request with a five-minute capture limit. |
| `renewable-microphone-available(surface: Window)` | `boolean` | Check whether this provider implements renewable leases. |
| `arm-renewable-session-microphone(surface: Window, document: text)` | `Result of number, text` | Arm one capture with renewal eligibility for this exact native presentation. Call from the application's explicit Start flow. |
| `renew-session-microphone(surface: Window)` | `Result of number, text` | Request an extension or collect its result. A return value of 0 means pending. A return value of 2 confirms an extension. |
| `revoke-microphone(surface: Window)`, `microphone-state(surface: Window)` | `Result of number, text` | Stop a lease or read its state (idle, armed, granted, ended as 0–3). |

Linux WebViews disable media streams until armed. Use a fresh view for each
recording and serve the trusted document with a policy that prohibits child
frames. The desktop provider sees the requested devices and the current
top-level URL. It cannot authenticate a requesting frame from the permission
callback. A lease ends on timeout, navigation, hide, minimize, close, or an
explicit revoke.

A renewable recording document must expose `window.nilwebviewMicrophoneTrackLive()`.
Return a synchronous boolean from a reference to the original audio track.
When that track ends, the function must return false for the rest of the
window's lifetime. The provider checks this function before extending because
WebKitGTK's native microphone indicator can lag a track stop. The application
must also check that its own session and selected source are still current.

Poll native events while a renewal is pending. The provider checks the original
window, every native transient owner, and the original capture again before it
extends the lease. A brief hide or minimize, navigation, closed owner, stopped
track, explicit revoke, or elapsed deadline ends the grant. Start again with a
fresh view and a new user gesture. Applications can continue to use the
five-minute session arm when the capability check returns false.

File chooser filters are a JSON array of objects with `name` and `extensions`
fields. Use `[]` for an unfiltered chooser, suffixes such as `"json"` or
`"tar.gz"`, or `"*"` for an all-files filter. The matching
`FileSelectionCompleted` event carries one absolute local path as a JSON
string or JSON null for dismissal. `FileSelectionFailed` carries native error
details. File and folder selection use the same pending-operation slot.

## Window state and controls

Import `nilwebview.window_control` for these optional provider operations.
They use the same opaque window handle and UI thread as the base API.

| Function | Result | Meaning |
| --- | --- | --- |
| `window-state(surface: Window)` | `Result of WindowStatus, text` | Read the native window manager's observed state. |
| `minimize-window(surface: Window)` | `Result of boolean, text` | Request minimization. `show-window` presents the window again. |
| `set-window-maximized(surface: Window, enabled: boolean)` | `Result of boolean, text` | Request maximization or restoration. |
| `set-window-fullscreen(surface: Window, enabled: boolean)` | `Result of boolean, text` | Request entry to or exit from fullscreen. |
| `set-window-always-on-top(surface: Window, enabled: boolean)` | `Result of boolean, text` | Request keep-above on a shown window with a compatible window manager. |
| `set-window-decorated(surface: Window, enabled: boolean)` | `Result of boolean, text` | Set the native decoration preference. Apply before showing the window for custom browser chrome. |
| `configure-modal-window(child: Window, parent: Window)` | `Result of boolean, text` | Set a fixed-size modal child with a native transient parent. Wait for both windows to become ready and configure the child before showing it. On Linux, modality applies to the native owner tree, including nested modals. |
| `client-chrome-supported(surface: Window)` | `Result of boolean, text` | Query display support without changing the window. Older providers may reject the query. |
| `configure-client-chrome(surface: Window, address: text)` | `Result of boolean, text` | Use document regions for the native frame on a supported window manager. Call after `Ready` and before navigating to the specified trusted document or showing the window. |
| `set-minimum-window-size(surface: Window, width: number, height: number)` | `Result of boolean, text` | Request minimum logical client dimensions. Zero clears that axis. Older providers may reject the request. |
| `window-bounds(surface: Window)` | `Result of text, text` | Read a shown window's logical screen position and client dimensions as JSON fields `x`, `y`, `width`, and `height`. |
| `position-window(surface: Window, x: number, y: number, width: number, height: number)` | `Result of boolean, text` | Request an updated rectangle for a shown native window. Poll and query the observed bounds afterward. |

`WindowStatus` has boolean fields `minimized`, `maximized`, `fullscreen`,
`always-on-top`, `always-on-top-supported`, and `decorated`. The decoration
field reports GTK's configured preference. A successful request
means the provider accepted it. Continue polling events and query state again
to see the compositor's decision. The GTK provider reports always-on-top
support on X11 when the window manager advertises the EWMH above hint. An
unsupported provider or desktop reports an error for the unavailable request.
The parent and child must belong to the same execution context and use distinct
handles. The application owns both windows and should close the child when it
closes the parent.

For client chrome, the exact document may mark its title bar with
`data-nil-webview-region="drag"` and mark nested controls with
`data-nil-webview-region="no-drag"`. Only the top document at the configured
URI participates. WebKitGTK publishes the regions from an isolated script
world and GDK requires a real mouse gesture to move, resize, or maximize.
Resizable normal windows gain resize edges and corners, and double-clicking a
draggable region toggles maximization. The GTK provider supports the feature
on Wayland and on X11 with EWMH move/resize support. Native decorations are kept
until the trusted document lays out a drag region, and on desktops where the
request fails.
The GTK provider can read screen coordinates on X11. Restoring a rectangle also
requires the window manager's EWMH placement support. Requests are clamped to
the selected monitor's work area so saved windows remain reachable.

`Window.handle` and `Operation.id` are opaque numbers, checked against the
execution context and lifetime. Do not fabricate them or persist them across
executions. `Operation.window` identifies its associated window. `PendingEvent`
is an alias for `Option of Event`.

## Local Web Inspector

Import `nilwebview.inspector` and call
`configure-inspector-shortcuts(surface: Window, address: text, dock-keys: boolean)`
after `Ready` and before showing the window. It returns
`Result of boolean, text`. The Linux provider handles F12 and Ctrl+Shift+I
while the exact trusted document has keyboard focus. When `dock-keys` is true,
Ctrl+Shift+J and Alt+Shift+D open the inspector and request attachment when
the view has room. WebKit manages the inspector and chooses its layout.
The controls are local native input. Developer extras are enabled while the
inspector is open, and it closes on navigation, hiding, or window teardown.

### Native spelling suggestions

Import `nilwebview.spelling` and call `configure-spelling(surface, address)`
before navigating to the trusted document. Mark each participating `<textarea>`
with `spellcheck="true"` and `data-nil-webview-spelling`. The GTK provider uses
the session locale’s installed UTF-8 Hunspell dictionary and offers corrections
in the native right-click menu. It accepts a physical secondary-button event on
the exact top-level document and applies a suggestion through the WebView’s
editor so the application receives its usual input event.
The native menu offers **Undo** and **Redo** with enabled states from
WebKit’s edit history. Ctrl+Z, Ctrl+Shift+Z, and Ctrl+Y use the same history.

Calling `replace-spelling-words` with the window’s private wordlist enables
**Add to dictionary**. Pass an empty string for a new list. The UTF-8 list
holds up to 1,024 words or 64 KiB, with one word per line. Each learned entry
is at most 128 bytes. Words are matched with case folding and Unicode
normalization. The host polls `take-spelling-word` for native selections,
saves the updated list, and then installs it with `replace-spelling-words`.

Spelling suggestions are optional. Linux distributions need the Hunspell 1.7
runtime and an installed dictionary for the session locale. The provider looks in
`/usr/share/hunspell` by default. Builders can set
`NILWEBVIEW_SPELL_DICTIONARY_DIR` to the distribution’s installed dictionary
directory when configuring CMake.
Other providers can report that this optional capability is unavailable.

## Isolated loopback preview

Import `nilwebview.preview` for an isolated browser within an owned WebView
window. `open-preview` accepts an HTTP `127.0.0.1` address with an explicit
port. The port must differ from the owner's address. A fresh browser context,
ephemeral network session, and empty user-content manager keep the isolated
page's resources apart from the owner. Its proxy permits direct connections
only to the selected loopback endpoint. Popups, downloads, authentication
prompts, and permission requests are denied.

`layout-preview` takes JSON `[x,y,width,height]` in logical coordinates and
clips the visible child to its owner. Empty text hides the child. Use
`preview-back`, `preview-forward`, `reload-preview`, and `close-preview`
for its lifecycle. `preview-state` reports URL, title, loading, history
availability, and any load error as JSON. Opening a different local port starts
a fresh isolated session.

The Linux provider can capture the visible pixels of the mapped Preview.
`begin-preview-snapshot(owner)` returns an opaque ticket for that window.
Pump `poll-event` and call `poll-preview-snapshot(owner, ticket)` until the
JSON status is `ready`. The ready response includes the pixel `width`,
`height`, and exact PNG `bytes`. Read the PNG in independently Base64-encoded
slices of up to 196,608 bytes using `read-preview-snapshot-chunk(owner, ticket,
offset)`. The offset counts unencoded PNG bytes. Release the ticket with
`cancel-preview-snapshot` when finished, or use it to cancel a pending capture.

Capture allows at most 4,194,304 pixels, 4,096 pixels per axis, and 20 MiB of
PNG. A ticket expires after ten seconds or when its page, layout, mapped
visibility, or owner changes. Capture may be unavailable on other or older
providers. Captures contain only the isolated Preview WebView surface.

## Optional Linux child view

Read `nilwebview.mount` alongside `nilwebview` and `nil.std.ui` to use
`mount-view(parent: nil.std.ui.Widget)`. It returns the same
`Result of nilwebview.Window, text` as `create-window`. The companion book
requires the framework's `webview.v1.mount` intrinsic and a GTK4 provider
with the [child extension](platform-support.md). Ordinary clients can
continue to import only the base book.

Use an empty row or column as the slot. The UI owns its allocation and
visibility. Give it expansion in both directions to fill the host. Mount
reserves the slot, so a second browser or ordinary child is rejected.
After `Ready`, show the WebView and the enclosing UI window. Poll both
queues on their UI thread. Closing the WebView releases the slot for reuse.
Destroying an ancestor also invalidates the view, including pending work.
Unsupported providers return an error without opening a fallback window.

The host owns the top-level window. The Linux provider returns
`NILWV_E_UNAVAILABLE` if a mounted view is passed to a desktop extension
that requires a standalone window, including window controls, modal
configuration, file dialogs, screenshots and isolated previews.

## Window and operation lifecycle

Creation success means that a pending handle exists. It is followed by exactly
one `Ready` or `InitializationFailed`, unless the application closes it first.
Wait for `Ready` before showing or starting an operation.

Only one navigation or script operation may be active per window. An overlapping
request fails immediately. An accepted operation returns its identity and later
produces one matching completion/failure while the window remains open. Compare
both the window and operation identity; do not assume the next event is its
completion. Page messages can arrive before or after a script completion.

`CloseRequested` asks the application to close; it does not silently destroy the
window. `close-window` cancels its pending work and invalidates retained runtime
snapshots. Already copied Matrix `Event` values remain ordinary values. A late
native callback cannot publish into a closed window.

Initialization and operations have 30-second deadlines, checked during polling.
A timeout produces the corresponding failure with `FailureKind.Timeout` and
makes the window terminal: it must be closed and recreated. Queue overflow is
an explicit context failure; execution-context teardown releases its resources.
Do not assume that cancelling an evaluation stops JavaScript execution.

## Events

An `Event` contains these fields:

| Field | Meaning |
| --- | --- |
| `window` | The owning `Window`. |
| `kind` | One of the event kinds below. |
| `sequence` | Positive provider sequence identity; gaps are allowed. |
| `operation` | `Option of Operation`; `None` means no initiating host operation. |
| `value-kind` | `None`, `Json` or `Undefined`. |
| `payload-json` | Serialized JSON text for `Json`; otherwise empty. |
| `source-kind` | `Unknown`, `NativeURL` or `NativeOrigin`. |
| `source-url`, `source-origin` | Native sender metadata, empty when unavailable. |
| `frame-kind` | `Unknown`, `Main` or `Child`. |
| `failure-kind` | Failure classification, or `None`. |
| `detail` | Diagnostic text, not a stable machine-readable error code. |

| Event kind | Payload or purpose |
| --- | --- |
| `Ready` / `InitializationFailed` | Result of creating the pending window. |
| `NavigationCompleted` / `NavigationFailed` | Completion of a host navigation; URI payloads are JSON strings, not sender provenance. |
| `ScriptCompleted` / `ScriptFailed` | Evaluation result or failure for the matching operation. |
| `PageMessage` | Serialized page JSON plus available native sender metadata. |
| `NavigationRequested` | Cancelled document-navigation destination as a JSON string; the application decides whether to follow. |
| `CloseRequested` | Native/page close request; application calls `close-window`. |
| `ProviderFailed` | Browser failure; close the affected window. |
| `FolderSelectionCompleted` | The chosen absolute local UTF-8 path as a JSON string, or JSON null if the user dismissed the dialog. |
| `FolderSelectionFailed` | A native chooser failure or timeout with its diagnostic and operation identity. |

Failure kinds are `None`, `Native`, `ScriptException`, `Serialization`,
`AsyncResult`, `PayloadLimit`, `Timeout` and `Cancelled`. Native diagnostic
wording may differ by platform.

On Windows, `Ready.detail` includes `WebView2 ` followed by the browser version
reported by that window's actual environment. It identifies the runtime used
by the window, independently of the SDK/loader version used at build time.
Treat it as a diagnostic; it does not replace capability checks.

`poll-event` copies every event field and releases the runtime snapshot on both
success and error paths. Applications do not call native snapshot-release APIs.
The pump processes at most 64 native dispatch iterations with a 2 ms soft
budget. One native dispatch may deliver multiple callbacks and take longer;
this is not a hard execution-time guarantee.

## JavaScript and JSON

```javascript
// Page to Matrix:
window.nilwebview.post({ kind: "message", value: 42 });

// Body supplied by Matrix to evaluate-function:
return { title: document.title, value: 42 };
```

The page shim is installed in the main frame. Its existence is not sender
authentication: platform transports can have different frame exposure, and the
event's native provenance fields determine what is known.

Evaluation uses `JSON.stringify` semantics. `null` is JSON text `null`;
`undefined` is the distinct `ValueKind.Undefined`. Nonfinite numbers serialize
as JSON null. Promises and thenables are rejected with `AsyncResult`; v1 does not
await them. Cycles, BigInt values and other unsuccessful serialization produce
`Serialization`; an exception from the function body produces `ScriptException`.

JSON is validated as text without numeric conversion or Unicode normalization.
Escaped lone UTF-16 surrogates produced by `JSON.stringify` remain escaped text.
Nested JSON is bounded at depth 64. Raw transport text must be valid UTF-8
without NUL; JSON escapes such as `\u0000` can represent those values. Consumers
must choose an appropriate JSON parser before treating payloads as structured
data. Never concatenate untrusted messages into evaluated JavaScript.

## Navigation policy

Only an explicit `navigate` authorizes an initial URL request. Redirects,
page-initiated document loads and new-window requests are cancelled and reported
as `NavigationRequested`. If an active navigation was cancelled, it completes
with `NavigationFailed` and `FailureKind.Cancelled`. Wait for that completion,
decode the requested JSON string, apply the application's destination policy,
then start a new `navigate` if approved. Do not automatically follow every
request. This policy is common to all initial providers.

Host fragment navigation within the current document still has an operation
identity and completion, and preserves that document. Requesting the exact
current URL including its fragment is idempotent: it completes without
reloading or dispatching another native navigation. A same-URL request without
a fragment continues to use ordinary native navigation/reload behavior.
A page may also change its same-document fragment or
history URL state without loading a new document. Such URL changes are not a
cancellable document-load request and do not authorize a later document load.
The navigation policy is not a lock on the page's exact current URL.

## Folder selection

The GTK4 provider has an optional asynchronous folder chooser. Import both
`nilwebview` and `nilwebview.folder` to use it. A provider with no chooser
reports an unsupported operation without changing the window. A chooser owns
the current operation slot until it completes. Continue polling the UI thread
while the modal is open. Polling checks a five-minute deadline. When it expires,
the provider dismisses the picker and reports a timeout. The window can open
another picker. Closing the parent discards the pending result.

The user confirms the folder in the native dialog. No page code can call this
API, provide the result pathname or receive the selected path directly.
Applications that request a chooser from web content decide which surfaces
may request it and verify the operation identity before handling the result.
Reopen and validate the selected path to obtain filesystem access.

With Xvfb, xdotool and a compatible NIL source build, exercise actual GTK
selection, dismiss and parent closure in an isolated display:

```sh
dbus-run-session -- xvfb-run -a python3 tests/desktop/folder_selection.py \
  --compiler "$NIL_COMPILER" --interpreter "$NIL_INTERPRETER" \
  --nilstd "$NIL_STD" --provider "$NILWEBVIEW_PROVIDER"
```

`load-html` supplies no base URI. Relative assets, filesystem navigation,
downloads and browser-managed popups are outside the initial profile. JavaScript
alert/confirm/prompt dialogs are suppressed with immediate default responses;
they do not open modal native dialogs or block the host loop.

## Provenance and limits

`Capabilities.sender-url`, `sender-origin` and `sender-frame` describe the
provider's native metadata support. All three may be `no`; this is a valid
configuration. They do not grant page permissions or guarantee metadata for
every URL scheme.

`Unknown` has empty sender fields. `NativeURL` provides a native sender URL but
no authenticated origin. `NativeOrigin` provides an engine-reported origin;
opaque origins remain unavailable. Current-document URLs and page-supplied
claims are never substituted for native sender metadata. If an operation needs
origin or main-frame proof, require that proof on the individual event.

Per-field text is limited to 1 MiB. There are at most 16 windows per context.
Provider queues allow 256 events and 8 MiB including retained snapshots and
metadata; framework snapshot copies have their own bounded storage. Retaining
arbitrary copied Matrix events is application memory, outside the provider queue.
Browser subprocess memory and page execution are not bounded by these limits.

The native library remains loaded for the process lifetime, including after
context destruction. Context/profile resources are isolated from personal
browser profiles; browser subprocesses can finish asynchronously after window
closure. On Windows, active and retiring profiles together are limited to 16.
`poll` and window creation reclaim completed profiles; context destruction
performs a bounded STA drain of pending completions and browser-resource release
before deleting private profile directories. The deadline is 35 seconds for the
whole context. If cleanup cannot complete, a diagnostic is written and residual
directories remain as failure evidence. Qualification checks those directories
after the consumer exits. The explicit provider path selects trusted native
code, not sandboxed plugin code.
