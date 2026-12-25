# Floating toolbar for Plasma Wayland

Use **Ask…** to send a typed request with the microphone off, or start a voice session with the right microphone. The toolbar stays available after you disconnect. It uses the usual [client history and sign-in](guide.md#session-and-history-behavior). Avoid running another client on the same history at the same time.

## Controls

<img src="images/toolbar-idle.png" width="329" alt="Compact toolbar with a muted mic and one allowance ring">

| From left to right | Click or drag | Right-click or hover |
| --- | --- | --- |
| Dotted grip | Drag the bar | Toggle 50% opacity |
| Blue microphone | Dictate a local draft or finish recording | Choose draft or send after 2 or 5 seconds of silence |
| Ask… | Expand and type | Unsent text keeps the field open |
| Chevron | Send, just like Enter | Hover for session state and warnings |
| Clock | Cycle the idle timers | Configure text and voice independently |
| Right microphone | Start voice or toggle the live mic | Toggle mute during a session |
| Stop square | Disconnect, or refresh allowance while offline | Hover for recurring limits and renewal times |

<img src="images/toolbar-draft.png" width="539" alt="Expanded editable draft before sending">

**Before sending** A typed request can start desktop sharing and remote control. Muting live voice leaves sharing active. Use **Stop** to disconnect. Hiding the bar leaves the session running. The tray menu can show it again.

## Install and remove

The optional tray targets Plasma Wayland with PipeWire, libei and the Wayland
overlay. In addition to the normal build and microphone requirements, install
Python 3.10+, PyGObject and the GTK 3 and Ayatana AppIndicator3 or AppIndicator3
introspection packages. No Python dependencies are needed for the CLI.

Also install GTK Layer Shell 0.1 introspection and Pycairo. For live speech detection, install `libwebrtc-audio-processing-2.so.1`. Without it, speech alone cannot hold the voice timer open. Turn that timer off for long conversations.

After `bun install` and `bun run build`, run `python3 toolbar/skydive.py` from the
checkout. Alternatively, run `python3 toolbar/install.py` with Bun on PATH to add
**Skydive Toolbar** to the application menu. For a desktop shortcut, run
`python3 toolbar/install.py --desktop` separately (requires `xdg-user-dir`).
Both launchers point to this checkout. KDE may ask you to trust the shortcut.
To uninstall, quit the tray and delete each file printed by the installer.
Reinstall if you move the checkout or Bun.

## Access and session lifecycle

On desktops supporting temporary remote desktop approval, opening the tray
requests keyboard, pointer and one display. The tray releases the desktop
immediately after approval. It keeps a single-use restore token in memory,
renews it on each connection and forgets it on quit, disable or revocation.
The desktop can prompt again if restoration is unavailable or denied.
Startup does not connect to Skydive or start the mic.

Choose **Connect to Skydive · text** for a muted connection or **Start voice** to start listening. The mic indicator tracks recent outgoing
packets. **Mute microphone** leaves screen sharing and input enabled.
**Stop session** disconnects and releases the desktop. Uncheck **Enable sessions**
to stop the Bun worker and block starts while keeping the icon available.
Re-enabling returns to idle. This switch resets on quit. **Quit** also removes
the tray icon. The tray controls only the worker it started.

<img src="images/toolbar-sharing.png" width="329" alt="Blue Send ring while sharing with the mic muted">

### Send and connection status

Drag the dotted handle to move the bar. Right-click it to toggle **50% opacity**.
The bar starts fully opaque and remembers your choice across restarts.

Click **Ask…** or start local dictation to expand the prompt. The empty
field folds back when it loses focus. Unsent drafts stay expanded.
The right-hand controls stay anchored unless the bar needs room at the
left edge of the display.

Click the circular chevron or press Enter to send. Hover over Send for details.
Muted steel blue means offline or finishing a disconnect. Amber indicates a pending
connection, permission request or another session. Blue means connected.
During the last 15 seconds of an idle timer (or the entire timer if shorter),
the bright blue edge fades to muted steel blue. Activity restores blue. The separate Stop
button still controls disconnection.

Red warns about a failure, lost microphone signal, stalled disconnect or
an exhausted recurring Codex window. An unavailable balance alone does
not trigger red. The arrow stays usable for retries. During local dictation
a numbered badge shows the auto-send countdown. Escape cancels auto-send.

### Codex allowance ring

The ring inside Stop shows the signed-in Codex account's recurring limits.
It stays blue down to 50% left, then shifts through amber to red. One window
uses the whole circle. With two, the shorter window is on the right and the
longer one on the left. Hover for percentages, local renewal times and the
last check. Grey without a coloured mark means unavailable. The centre
square still warns about session inactivity.

The optional Codex CLI must be signed in and available on PATH or in
`~/.local/bin`. The tray reads `account/rateLimits/read` through the local
Codex app server at launch, every five minutes while connected and after
a session ends with the tray open. Click the ring offline to refresh.
During a session the button still stops sharing. Checks contact the account
service without opening Skydive. They exclude one-off reset credits and
cannot measure usage attributable to Skydive alone.

### Local dictation

Click the left mic once and speak. After about 1.2 seconds of quiet following
speech, the local WebRTC detector stops recording and Whisper transcribes
the clip into an editable English draft. Click again to finish sooner or
when WebRTC detection is unavailable. Recording is limited to 60 seconds.
By default, press Enter to send. Right-click the left mic to choose draft
mode or automatic sending after two or five seconds of silence. New speech
resets the silence countdown. Typing, Escape in the bar, or finishing manually
keeps this recording as a draft. Existing drafts are never auto-sent.
The selection returns to draft mode on app restart. Automatic submission
can start a Skydive session, share the screen and use quota.

Recording, silence detection and transcription reset the session idle
timer to its full configured duration. The timer starts again once the session is idle.
Click the right mic to start voice. During a session, click or right-click it to mute or unmute. Right-click never starts a session. Muting leaves screen sharing active. Draft mode does not open a
Skydive connection or send text. An already shared screen can show your draft.

On the first click the tray checks the recorder, interpreter, packages and
cached model offline before opening the microphone. If a check fails,
expand **Settings and diagnostic report** or use **Copy diagnostics for AI**.
**Retry** checks the setup without recording. Click the blue mic again to
dictate once ready.

Install PipeWire's `pw-record` using your distribution's packages. For a
user-only Python environment, use a Python version supported by faster-whisper.
These setup commands download dependencies and the model once.

```sh
envdir="$HOME/.local/share/skydive-niri/dictation"
python3 -m venv "$envdir"
"$envdir/bin/python" -m pip install faster-whisper numpy
"$envdir/bin/python" -c 'from faster_whisper import WhisperModel; WhisperModel("base", device="cpu", compute_type="int8")'
"$envdir/bin/python" -I toolbar/check_dictation.py
```

The tray checks `SKYDIVE_DICTATION_PYTHON` first, then the environment above,
then an optional checkout environment at `.lab/dictation-env/bin/python`,
then the tray interpreter. An override must point to the Python executable.
If you change the override, update the desktop launcher environment as well
and restart the tray. For a custom launcher, put `/usr/bin/env` and the
assignment before the existing executable in its Exec field. Preserve all
existing arguments. Transcription runs locally on the CPU and writes no audio files.

## Idle timers and warning

<img src="images/toolbar-voice.png" width="329" alt="Live mic with a red idle warning inside two separate allowance arcs">

Click the clock to cycle between text only, both timers and neither. Right-click
to adjust each independently, including voice only. Presets, custom seconds
(1–86400) and Off are saved locally. The clock shows the text
and mic limits directly, including Off. The defaults are 15 seconds for text and
5 minutes for voice. Either timeout closes the whole session, including
screen sharing and the microphone. Disconnecting can save allowance, especially
during background listening. Saved history may miss context on reconnect.
Choose a longer timer or Off for continuous work.

Typing resets the countdown. Pending work, queued tasks and confirmations pause it. Unsent drafts remain in the bar. While connected, the Stop square warms from black to red over 15–60 seconds of inactivity. Detected speech, typing or work cools it in about 1.4 seconds. This is an idle warning, not a quota meter.

The illustrations show the GTK widgets rendered with simulated session states and sample limits. The red centre indicates inactivity. The outer arcs show account usage.

## Offline checks

Run from the checkout in a graphical Wayland session with the dependencies above.
The tests use simulated workers and temporary settings. They do not start a live session.

```sh
bun run typecheck
bun test
bun run test:ui
for check in toolbar/test_*.py; do
    dbus-run-session -- python3 -B "$check" || exit 1
done
```
