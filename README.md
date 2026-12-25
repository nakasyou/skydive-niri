# skydive-niri-and-not-niri

Unofficial Linux client for OpenAI Skydive. Share a monitor and control your
Wayland or X11 desktop with text or voice.

## Setup & Build

You'll need Skydive access, a ChatGPT sign-in through Codex, [Bun](https://bun.sh/)
and the [native dependencies](docs/guide.md#requirements).

```sh
bun install
bun run build
```

### Nix

```sh
# Run without installing
nix run github:nakasyou/skydive-niri-and-not-niri -- --mic --repl

# Development shell with Bun and all native dependencies
nix develop
```

The flake builds the native helper and overlay and puts `ffmpeg`,
`pw-record`, `pw-play` and `pactl` on `PATH`. When `bun.lock` changes, update
the `outputHash` of `node_modules` in `package.nix`.

## Usage

```sh
# Interactive REPL with microphone
bun run start

# Text only
bun run cli --repl

# Microphone with explicit reasoning effort
bun run cli --effort medium --mic --repl
```

Type a prompt to connect and send it. Press Ctrl+C to quit.

On Plasma Wayland, the optional [floating toolbar](docs/toolbar.md) lets you
send text, dictate a draft or start voice without opening a terminal.

<img src="docs/images/toolbar-idle.png" width="329" alt="Compact Skydive toolbar">

### REPL Commands

- `/mic [target]` — toggle the microphone or switch input sources
- `/mic-list` — list available audio sources
- `/mic-status` — show packet count and peak input level
- `/frame` — send the current screen frame
- `/tasks` / `/history` — show recent tasks or history entries
- `/sync` — show sync status
- `/effort <xlow|low|medium|high|xhigh>` — set reasoning effort for the next connection
- `/new` — disconnect and start a fresh history on the next connection
- `/disconnect` — close the session and stay in the REPL
- `exit` / `quit` — close the session and exit

[User guide](docs/guide.md) · [Protocol notes](docs/protocol.md)
