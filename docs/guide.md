# skydive-niri guide

Unofficial Linux client for OpenAI Skydive. Bun handles the session, protocol
and command queue. A native helper captures a single monitor, encodes H.264,
sends desktop input and reports local activity. An independent process displays
the cursor, drawings, task, microphone, review and stop controls.

## Requirements

- Linux, Bun, a running Wayland or X11 session, and existing access to Skydive.
  The client uses the ChatGPT sign-in in `$CODEX_HOME/auth.json`
  (`~/.codex/auth.json` when `CODEX_HOME` is unset).
- For audio, install `pw-record`, `pw-play` and `ffmpeg`.
- Build tools include GNU Make, GNU gettext, a C11 compiler, pkg-config and wayland-scanner.
  Install the development files for GLib/GIO, json-c, PipeWire, libei,
  libdrm, libudev, libsystemd, Wayland, xkbcommon, X11, Xext, Xtst, XRandR,
  x264, libswscale, libavutil, Cairo and PangoCairo. The helper links all
  these backends at build time. The protocol XML files are in
  [native/desktop/protocols](../native/desktop/protocols).

## Build

```bash
bun install
bun run build
```

`bun run build:native` builds `skydive-native` in [native/desktop](../native/desktop).
`bun run build:ui` builds `skydive-ui` in [native/overlay](../native/overlay).
`bun run build:gnome` prepares the [GNOME Shell extension](#overlay-setup) with its translations.

### Overlay translations

The native overlay, optional tray and GNOME extension share the `skydive-niri` gettext domain.
[po/en.po](../po/en.po) is the first catalog. Both overlays use English source
text when a translation is unavailable. Task titles, confirmation actions and
drawing text from the session are displayed as received.

Wrap new fixed UI strings in `_()` in each implementation, then run
`bun run i18n:update` to extract `po/skydive-niri.pot` and merge it into each
`po/*.po` file. Fill in new English entries and review any fuzzy matches.
To start another language, run e.g.
`msginit --input=po/skydive-niri.pot --locale=ja --output-file=po/ja.po`.
Commit the `.po` files. Both UI builds compile them into
`locale/<language>/LC_MESSAGES/skydive-niri.mo`. Run `bun run test:ui` to check
the catalogs and English coverage.

## Usage

```bash
# Interactive REPL with live microphone and automatic backend selection
bun run start

# Or with explicit options
bun run cli --mic --repl
bun run cli --capture pipewire --input notify --repl
bun run cli --input multi-seat --overlay wayland --repl
bun run cli --activity evdev --repl
```

See [REPL commands](../README.md#repl-commands) for the interactive controls.

### Video size

The CLI defaults to a 1280 px long edge. To scale relative to the selected
logical display, set `SDN_VIDEO_SCALE` to `0.25`, `0.375`, `0.5`, `0.625`, `0.75`
or `1.0`. This takes precedence over the optional CLI long-edge limit
`SDN_VIDEO_CAP` (an integer from 1280 to 3840).

```sh
SDN_VIDEO_SCALE=0.5 bun run start
```

The helper uses one scale for both axes, rounds to even dimensions and
advertises the H.264 level selected by x264. See the
[resolution tests](resolution-tests.md) for text readability, encoded sizes
and limits observed in live trials.

### KDE voice tray

The optional tray targets Plasma Wayland with PipeWire, libei and the Wayland
overlay. In addition to the normal build and microphone requirements, install
Python 3.9+, PyGObject and the GTK 3 and Ayatana AppIndicator3 or AppIndicator3
introspection packages. No Python dependencies are needed for the CLI.

After `bun install` and `bun run build`, run `python3 tray/skydive.py` from the
checkout. Alternatively, run `python3 tray/install.py` with Bun on PATH to add
**Skydive Voice** to the application menu. For a desktop shortcut, run
`python3 tray/install.py --desktop` separately (requires `xdg-user-dir`).
Both launchers point to this checkout. KDE may ask you to trust the shortcut.
To uninstall, quit the tray and delete each file printed by the installer.
Reinstall if you move the checkout or Bun.

Low, Medium, High, Extra high and Max request 0.25×, 0.375×, 0.5×, 0.625×
and 0.75× of each logical dimension. The encoder calculates the size after
display selection. The following rules apply to the tray and CLI scale mode.

- Displays with a long edge up to 1920 px stay native. On larger displays
  the minimum target is 1280 px on the long edge and 360 px on the short edge.
- Upper limits take priority. Never upscale or exceed a 3840 px long edge
  or 4,147,200 pixels per frame. These last two limits also apply to CLI caps.
- On one known Wayland output, **Next start** previews the effective scale
  and dimensions. The tray hides duplicates and offers **Native** (1×)
  when the source fits. For multiple or unknown outputs, it shows the five
  requested fractions. The portal determines the source. The preview
  remains an estimate if the portal uses a different geometry.

Opening the tray leaves it idle. Choose a resolution and click **Start voice**
to start sharing with the usual portal permissions. Changing the selection
affects only the next session. The mic indicator tracks recent outgoing
packets. **Mute microphone** leaves screen sharing and input enabled.
**Stop session** disconnects and releases the desktop. Uncheck **Enable voice sessions**
to stop the Bun worker and block starts while keeping the icon available.
Re-enabling returns to idle. This switch resets on quit. **Quit** also removes
the tray icon. The tray controls only the worker it started.

### Reviewing previous tasks

The tray uses the client's account-scoped history sync. It stores history
separately from the CLI in `$XDG_STATE_HOME/skydive-niri/voice.sqlite3`
(default `~/.local/state/skydive-niri/voice.sqlite3`). This database may contain
private requests and attachments. Reconnecting can send saved records and
referenced attachments back to the service even when automatic review is off.

- **Review previous tasks on startup** defaults to off. Enabling it during
  a session also requests a review. The setting persists across launches
  through `$XDG_CONFIG_HOME/skydive-niri/auto-review` (default under `~/.config`).
- **Review previous tasks now** sends a one-time request while connected,
  independent of the checkbox. Turning off automatic review cancels a queued
  automatic request and leaves manual requests and history intact.

The tray waits for pending commands, inputs, safety checks, history writes
and active or queued tasks to clear. Disconnecting drops unsent requests.
With saved tasks, the tray sends an ordinary text request to consult history
for context and wait without acting on prior instructions. This can use quota
and appear in history. **Review requested** confirms submission only. The
service decides what to recall. The prompt is not an access control.

The offline control test uses
fake workers and requires a graphical session and `dbus-run-session`:

```sh
dbus-run-session -- python3 -B tray/test_controls.py
```

## Session and history behavior

The client opens a negotiated, ordered DataChannel with ID 0. It checks the answer against
`session.created` before transmitting desktop frames. The desktop helper can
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
the client exits with an error in both single-shot mode and the REPL.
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
use `seat seat0 fallback true` and `seat sdn-ai fallback false`. The helper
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

### Display and backend limits

- Select one monitor in the Portal. RemoteDesktop and ScreenCast share the
  session. The helper tries ConnectToEIS first. Automatic selection can use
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

Layer Shell v4 is detected through the Wayland registry, including on KDE.
On GNOME, install GJS and build the extension from the repository root.
Copy the extension directory, including its `locale/` subdirectory, after
each update.

```bash
bun run build:gnome
mkdir -p ~/.local/share/gnome-shell/extensions
cp -R out/sdn-controls@local ~/.local/share/gnome-shell/extensions/
```

Sign out and back in if needed and run `gnome-extensions enable sdn-controls@local`.
The extension exports a session bus service only while enabled. The local
bridge stays in this repository. If neither Layer Shell nor the extension
is available, the overlay falls back to XWayland. It needs an ARGB visual
and X Shape input regions. Stacking and scaling depend on the compositor,
and XWayland may miss a Wayland window covering the overlay. Check that
the control bar and review prompt are visible on the shared monitor.

See [protocol notes](protocol.md) for frame matching and IPC.

## Verification

```bash
bun run build
bun run typecheck
bun run test:ui
bun test
bun run test:x11
bun run test:wayland
bun run test:xwayland
bun run test:portal
```

Bun tests include mock IPC and two local WebRTC peers. They require local
sockets. The integration suites use disposable displays or generated pixels,
without a live account, microphone or interaction with the user's desktop.

- `test:x11` needs Xvfb and xdotool. It checks actual H.264 and XTEST,
  missing explicit options, overlay reviews, and the MIT-SHM-disabled path.
- `test:wayland` needs Sway, swaymsg and GTK 3 development files. Two GTK
  windows and simulated seats check pointer and keyboard isolation, Unicode,
  Layer Shell, both direct capture protocols and a second monitor at 2×.
- `test:xwayland` adds XWayland to the Sway fixture. It checks the X11
  overlay over GTK windows, including click-through and rejection of XTEST
  and X11 capture in the Wayland session.
- `test:portal` needs Python with PyGObject, dbus-daemon, PipeWire, pw-cli and
  pw-link and libeis development files. A private mock Portal, synthetic
  PipeWire source and libeis test server exercise cancellation, EIS region
  mapping, device pause and resume, Notify fallback, cursor takeover and
  revocation.

The isolated tests do not cover a production Portal or EIS server, physical evdev or uinput,
DRM hardware, KDE, GNOME Shell, stacking on other compositors or a live Skydive connection.
