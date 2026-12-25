# skydive-linux guide

The C++23 client runs in one process. GTK handles drawing and user input on
the main thread. A worker manages the Skydive session, single-monitor capture,
H.264 encoding and desktop control. The overlay stays responsive while the
worker waits for a reply. GNOME Shell can also host the controls.

## Requirements

- Linux, a running Wayland or X11 session, Skydive access and the ChatGPT
  sign-in in `$CODEX_HOME/auth.json` (defaults to `~/.codex/auth.json` when
  `CODEX_HOME` is unset or empty).
- CMake 3.25+, Ninja, a C++23 compiler and standard library with
  `std::generator` and `std::format`, a C compiler for generated Wayland bindings,
  pkg-config, wayland-scanner and GNU gettext.
- Development packages for libdatachannel 0.24+ with media support, libportal
  0.11+, libsoup 3, GStreamer 1.20+ with gst-app, Boost.JSON, double-conversion,
  SQLite, zlib, readline, GLib/GIO, PipeWire, libei, libdrm, libudev,
  libsystemd, Wayland, xkbcommon, X11, Xext, X11-XCB, XCB, xcb-xtest,
  XRandR, x264, libswscale and libavutil.
- For live audio, install the GStreamer PipeWire, Opus, level, RTP and
  rtpmanager plugins.
- Tests require GoogleTest, Fontconfig and libeis development files. Pass
  `-DBUILD_TESTING=OFF` to CMake for an application-only build.
- The native overlay also needs GTK 3.24 with the Wayland and X11 backends
  and gtk-layer-shell 0.6 or newer (`gtk+-3.0` and `gtk-layer-shell-0` in
  pkg-config). The Wayland protocol XML files are in
  [src/desktop/protocols](../src/desktop/protocols) and
  [src/overlay/protocols](../src/overlay/protocols).

## Build

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

The `skydive-linux` target includes the GTK overlay and builds the translations.
Keep the generated `build/locale/` beside `build/skydive-linux` when copying
the executable. The `gnome` target
prepares the optional [GNOME Shell extension](#overlay-setup).

### Overlay translations

The native overlay and GNOME extension share the `skydive-linux` gettext domain.
[po/en.po](../po/en.po) is the first catalog. Both overlays use English source
text when a translation is unavailable. Task titles, confirmation actions and
drawing text from the session are displayed as received.

Wrap new fixed UI strings in `_()` in either implementation, then run
`cmake --build build --target i18n-update` to extract `build/skydive-linux.pot` and merge it into each
`po/*.po` file. Fill in new English entries and review any fuzzy matches.
To start another language, run e.g.
`msginit --input=build/skydive-linux.pot --locale=ja --output-file=po/ja.po`.
Commit the `.po` files. Both UI builds compile them into
`build/locale/<language>/LC_MESSAGES/skydive-linux.mo`. Run `ctest --test-dir build -R "gettext|catalog"` to check
the catalogs and English coverage.

## Usage

```bash
# Open the overlay and connect
./build/skydive-linux
./build/skydive-linux --mic
./build/skydive-linux --mic-target NAME

# Use the terminal REPL
./build/skydive-linux --repl
./build/skydive-linux --repl --mic --effort medium

# Or with explicit options
./build/skydive-linux --timeout 25 "Describe the active window"
./build/skydive-linux --capture pipewire --input notify --repl
./build/skydive-linux --input multi-seat --overlay wayland --repl
./build/skydive-linux --activity evdev --repl
```

With no prompt or `--repl`, the client opens the overlay immediately and
starts sharing the selected screen once connected. Type in the overlay and
press Enter to send. It stays open across turns until you close it, press
Ctrl+C or the session ends. The microphone starts off. Use `--mic` for the
default microphone or `--mic-target NAME` for a specific PipeWire source.

`--repl` enables [terminal commands](../README.md#repl-commands). The first
prompt or `/mic` opens the overlay and connects. Either microphone flag starts
the connection immediately. After `/disconnect` or `/new`, the REPL waits for
another prompt or `/mic`. `/disconnect`, `/new` and `exit` interrupt a running command,
including a sleep, a review or a long sequence of keystrokes.

`--effort LEVEL` and `/effort LEVEL` accept `xlow`, `low`, `medium`, `high`,
`xhigh` and `default`. The client starts with `xlow`. Use `default` to let
the server choose. REPL changes take effect on the next connection.

Text prompts must contain 1–8,192 UTF-8 bytes. The overlay and REPL report
invalid input and keep the session open. Passing an explicit empty prompt such
as `skydive-linux ""` fails validation before connecting.

Passing a prompt without `--repl` runs a single turn. The client exits after
the reply or after `--timeout` seconds (default 25). This timeout only applies
to single turns. Both the deadline and turn completion cancel unfinished
commands and stop frame transmission. Shutdown can still take time while
the client releases resources and waits for the peer to acknowledge closure.

`--check-session` contacts the service with the current sign-in to verify
session creation and close it without opening the desktop or microphone.

## Session and history behavior

The client opens a negotiated, ordered DataChannel with ID 0. It checks the answer against
`session.created` before transmitting desktop frames. The desktop backend can
open a local stream earlier to verify access and dimensions. Disconnecting cancels queued work,
stops media and gives the peer up to one second to acknowledge `session.close`.

The client resumes the last confirmed history for the current account ID. After
eight idle hours it starts a new session ID and retains synchronized data. The
first connection after upgrading a database without an activity timestamp resumes
the saved session. Without an account ID each connection has a separate history.
Use `/new` or `--new` to recover if the server no longer recognizes a history.
A new history replaces the previous synchronized snapshot and attachments for that
account only after the server confirms the offered revision and history.
If two clients open the same account's history, the latest confirmed connection
owns the SQLite writer. A superseded client cannot commit further changes or
request more archive data. Reconnect it to use the latest state.

The local SQLite file (`~/.skydive-niri.sqlite3`) also stores the synchronized task, file and item records,
and any attachment bytes the server supplies. Treat it as private data. During
restore the client can send these records and attachments back to the service.
Only attachments cited by files in the restore snapshot are available for retrieval.
The client checks each attachment's byte count and SHA-256 ID before saving or returning it.
On successful startup, the client prunes unreferenced expired items, including
conversation text at least 30 days old. The legacy REPL logs stay local.

A `memory.updated` success requires a committed SQLite transaction. Missing attachment
chunks block the update until received, rejected, or inactive for 30 seconds.
The client rejects conflicting revisions and keeps a frozen restore view while new
updates commit. Live updates must fit the tasks, files and snapshot metadata in
7 MiB. The client pages any excess history items and can also defer task rows
and file folders from older, larger databases. History pages normally fit in
256 KiB. An indivisible record or folder may occupy a larger page. A request for
page zero with `gzip-binary-v1` streams the deferred pages. Fully inline restores
have no page zero. The client can retry recognized unsupported-field errors with
a reduced offer and use a checkpoint when task metadata exceeds the budget.

## Desktop control

The client automatically selects a backend for each role, including on
reconnect. If you specify a backend and it is unavailable or incompatible,
the client exits with an error in all session modes.
The log lines beginning with `[desktop]` show the selection, display and
control level. A Portal refusal or revocation ends the attempt.

| Flag | Choices in preference order |
| --- | --- |
| `--capture` | `pipewire`, `ext-image-copy`, `wlr-screencopy`, `x11`, `drm` |
| `--input` | `multi-seat`, `libei`, `notify`, `xtest`, `uinput` |
| `--activity` | `evdev`, `cursor`, `none` |
| `--overlay` | `wayland`, `gnome`, `x11` |

The selector chooses the highest compatible level before using the table
order to break ties. DRM is reserved for the last resort or explicit selection.
Already authorized device access can be selected automatically. Run as the
desktop user. The program never grants itself device permissions. Stop with
the bar's close button, Ctrl+C, or `/disconnect` from the REPL.

| Level | Behavior |
| --- | --- |
| 3 | A separate Wayland seat has its own pointer and keyboard focus. |
| 2 | Shared input yields to physical devices on the active logind seat. |
| 1 | Unexpected movement in PipeWire cursor metadata interrupts input. This cannot detect typing or stationary clicks. |
| 0 | The pointer and keyboard are shared with no automatic activity detection. Keep the stop control accessible. |

For Level 3 provision a separate **empty** seat first. For example, Sway can
use `seat seat0 fallback true` and `seat sdn-ai fallback false`. The client
checks that the human seat retains both capabilities and that attaching its
two virtual devices gives the empty seat both capabilities. Set
`SDN_AI_SEAT` to select another reserved seat name. Verify independent
focus on your compositor before relying on it. Applications may share
state even when their input seats are separate.

Level 2 keeps only the event category, monotonic time and held state for
activity reporting. It excludes virtual input nodes. Movement blocks clicks
and drags, typing also blocks keyboard actions, and physical clicks, drags
and scrolling block all input. There is no extra delay. Each affected action
needs a frame captured strictly after the latest relevant event, with the
relevant buttons and keys released. Monitoring loss pauses control and
discards outstanding work. Resuming requires the same level and a new frame.
Disconnect, permission loss and an ambiguous output change end the session.
On cancellation, Ctrl+C or a normal disconnect the client releases its held
inputs. A fatal GTK error also terminates the session. An abrupt process
crash or SIGKILL can leave XTEST buttons or keys pressed.

### Display and backend limits

- Select one monitor in the Portal. RemoteDesktop and ScreenCast share the
  session. The client tries ConnectToEIS first. Automatic selection can use
  Notify when the method is unsupported. An explicit `--input libei` requires
  EIS. PipeWire currently needs mappable, packed 32-bit RGB/BGR buffers
  with a recent monotonic presentation timestamp. DMA-BUF-only streams and
  relative timestamps are unsupported.
- Set `SDN_OUTPUT` to an output name for direct Wayland or native X11 capture.
  It also checks the monitor selected in the Portal when set. Direct Wayland
  copy uses shared memory and requires a normal output transform. X11 uses
  XShm with an XGetImage fallback. XWayland is eligible for overlay only.
- Direct evdev, uinput and DRM access require an active unlocked local session.
  uinput needs a single mapped screen on seat0. DRM requires one active CRTC
  and a readable linear XRGB/ARGB primary plane with no other content planes.
  Hardware cursors are omitted. Do not elevate the client to enable these paths.
- The dedicated keyboard supports Unicode. libei can send UTF-8 when built
  with libei 1.6+ and the peer offers a text device. Other native paths map
  printable US keyboard characters, tab and newline. Unrepresentable text
  fails before sending a partial string.

### Overlay setup

The Wayland and X11 overlays use a GTK text entry. Click the input field
and use the same input method and keyboard layout as in other GTK 3 apps.
While composing, Enter can commit a conversion. Press Enter again to send.
The entry supports selection, clipboard shortcuts and Unicode editing.

Run `./build/skydive-linux --overlay-demo` to preview GTK without signing in
or sharing the desktop. Add `--overlay x11` to preview the X11 overlay on a
Wayland desktop with XWayland. Press Ctrl+C to exit.

Layer Shell v4 is detected through the Wayland registry, including on KDE.
On GNOME, install GJS and build the extension from the repository root.
Copy the extension directory, including its `locale/` subdirectory, after
each update.

```bash
cmake --build build --target gnome
mkdir -p ~/.local/share/gnome-shell/extensions
cp -R build/sdn-controls@local ~/.local/share/gnome-shell/extensions/
```

Sign out and back in if needed and run `gnome-extensions enable sdn-controls@local`.
The extension exports a session bus service only while enabled. The client
uses GDBus to connect directly to that service. If neither Layer Shell nor the extension
is available, the overlay falls back to XWayland. It needs an ARGB visual
and X Shape input regions. Stacking and scaling depend on the compositor,
and XWayland may miss a Wayland window covering the overlay. Check that
the control bar and review prompt are visible on the shared monitor.

See [protocol notes](protocol.md) for frame matching and threading.

## Verification

```bash
cmake --build build
ctest --test-dir build -LE integration --output-on-failure
ctest --test-dir build -L integration --output-on-failure
```

The first group covers CLI startup, protocol state, task selection, history, desktop
commands, drawing and translations. Integration tests require local sockets
and use disposable displays or generated media. They run without a live
account, microphone or interaction with the user's desktop.

- `loopback` connects two local libdatachannel peers and checks H.264, Opus,
  text and binary messages, and shutdown.
- `gnome-scene` uses GJS to test scene parsing against C++ drawing output.
- `x11` and `x11-no-shm` need Xvfb and xdotool. They check actual H.264 and XTEST,
  missing explicit options, GTK Unicode composition, clipboard editing,
  the window's process ID, review countdowns while the worker waits,
  cancellation across reconnects and the MIT-SHM-disabled path.
- `wayland` and `scaled` need Sway, swaymsg and GTK 3 development files. Two GTK
  windows and simulated seats check pointer and keyboard isolation, Unicode,
  human-only overlay controls, Layer Shell, both direct capture protocols
  and a second monitor at 2×.
- `xwayland` adds XWayland to the Sway fixture. It checks fallback from a
  rejected Layer Shell geometry to the X11
  overlay over GTK windows, including click-through and rejection of XTEST
  and X11 capture in the Wayland session.
- `portal` needs Python with PyGObject, dbus-daemon, PipeWire, pw-cli and
  pw-link and libeis development files. A private mock Portal, synthetic
  PipeWire source and libeis test server exercise cancellation, EIS region
  mapping, device pause and resume, Notify fallback, cursor takeover and
  revocation.

The isolated tests do not cover a production Portal or EIS server, physical evdev or uinput,
DRM hardware, KDE, GNOME Shell, stacking on other compositors or a live Skydive connection.
