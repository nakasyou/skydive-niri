# skydive-niri-and-not-niri

Unofficial Linux client for OpenAI Skydive. Share a monitor and control your
Wayland or X11 desktop with text or voice.

## Setup & Build

You'll need Skydive access, a ChatGPT sign-in through Codex
and the [native dependencies](docs/guide.md#requirements).

```sh
cmake -S . -B build -G Ninja
cmake --build build
```

### Nix

```sh
nix run . -- --mic --repl
nix build
nix develop
```

The flake builds the C++ client with CMake and includes the GStreamer
plugins for audio. Run `result/bin/skydive-linux` after `nix build`.
Use `nix develop` for the CMake commands above, including test builds.

## Usage

```sh
# Start with the microphone on
./build/skydive-linux --mic

# Use the terminal REPL with the microphone off
./build/skydive-linux --repl

# Send one prompt and exit
./build/skydive-linux "Describe the active window"
```

By default the client opens the overlay and connects immediately. Screen
sharing starts once the session is ready.

### REPL Commands

- `/mic [target]` — toggle the microphone or switch input sources
- `/mic-list` — list available audio sources
- `/mic-status` — show packet count and peak input level
- `/frame` — send the current screen frame
- `/tasks` / `/history` — show recent tasks or history entries
- `/sync` — show sync status
- `/effort <xlow|low|medium|high|xhigh|default>` — set reasoning effort for the next connection
- `/new` — disconnect and start a fresh history on the next connection
- `/disconnect` — close the session and stay in the REPL
- `exit` / `quit` — close the session and exit

[User guide](docs/guide.md) · [Protocol notes](docs/protocol.md)
