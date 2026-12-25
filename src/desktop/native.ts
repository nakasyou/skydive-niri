import { closeSync, existsSync } from "node:fs";
import { spawn, type ChildProcess } from "node:child_process";
import { createInterface } from "node:readline";
import { join } from "node:path";
import type { Readable } from "node:stream";
import type { Activity } from "./control";
import type { Action, Backends, BackendFactory, Display, FrameProof, InputBackend, VideoFrame } from "./desktop";
import { ProcessOverlay } from "./overlay";
import { BackendError, choices, selectBackends, type Capabilities, type Options, type Role, type Selection } from "./selector";

export function splitAnnexBNalus(buf: Buffer): Buffer[] {
  const nalus: Buffer[] = [];
  let i = 0;
  let start = -1;
  // The separator belongs to the next NAL. A payload may itself end in 0x01.
  while (i + 3 <= buf.length) {
    if (buf[i] !== 0 || buf[i + 1] !== 0 || buf[i + 2] !== 1) { i++; continue; }
    let end = i;
    while (end > start && buf[end - 1] === 0) end--;
    if (start >= 0 && end > start) nalus.push(buf.subarray(start, end));
    start = i += 3;
  }
  if (start >= 0 && start < buf.length) nalus.push(buf.subarray(start));
  return nalus;
}

export class FrameReader {
  private bytes = Buffer.alloc(0);
  constructor(private complete: (request: number, generation: number, frame: VideoFrame) => void) {}
  push(chunk: Buffer) {
    this.bytes = Buffer.concat([this.bytes, chunk]);
    while (this.bytes.length >= 32) {
      const b = this.bytes, length = b.readUInt32LE(8);
      if (b.toString("ascii", 0, 4) !== "SDN1" || length < 4 || length > 16 * 1024 * 1024)
        throw new BackendError("Invalid native video packet");
      if (b.length < 32 + length) return;
      const id = b.readUInt32LE(4), generation = b.readUInt32LE(12);
      const monotonic = b.readDoubleLE(16), capturedAt = b.readDoubleLE(24);
      if (!Number.isFinite(monotonic) || !Number.isSafeInteger(capturedAt)) throw new BackendError("Invalid capture clock");
      const nalus = splitAnnexBNalus(b.subarray(32, 32 + length));
      this.bytes = b.subarray(32 + length);
      this.complete(id, generation, { id, nalus, monotonic, capturedAt });
    }
  }
}
type Response = { utf8?: boolean; caps: Capabilities; display: Display; selected: Selection; error?: string; unsupported?: Role };
type Pending = { finish: (error?: Error, value?: unknown) => void; video: boolean };
class Unsupported extends BackendError {
  constructor(readonly role: Role, message: string) { super(message); }
}

export class NativeClient {
  private proc: ChildProcess;
  private pending = new Map<number, Pending>();
  private serial = 0;
  private closed = false;
  private buffered = new Map<string, Activity>();
  private exited = Promise.withResolvers<void>();
  private onActivity?: (event: Activity) => void;
  readonly generation: number;
  constructor(cmd = [join(import.meta.dir, "../../native/desktop/skydive-native")], generation = 1) {
    if (cmd[0]!.startsWith("/") && !existsSync(cmd[0]!))
      throw new BackendError("Missing native helper. Run bun run build:native");
    this.generation = generation;
    const fds = process.env.SDN_TRAY_FDS?.split(",").map(Number) ?? [];
    if (process.env.SDN_TRAY_STREAMS && (fds.length !== 2 || fds.some(fd => !Number.isInteger(fd) || fd < 3)))
      throw new BackendError("Tray desktop access expired");
    if (!process.env.SDN_TRAY_STREAMS) fds.length = 0;
    delete process.env.SDN_TRAY_FDS;
    try {
      this.proc = spawn(cmd[0]!, cmd.slice(1), { stdio: ["pipe", "pipe", "inherit", "pipe", ...fds] });
    } finally {
      for (const fd of fds) closeSync(fd);
    }
    const die = (err: Error) => this.fail(new BackendError("Native helper: " + err.message));
    this.proc.once("error", die);
    if (!this.proc.stdin || !this.proc.stdout || !this.proc.stdio[3]) {
      this.fail(new BackendError("Missing native helper pipes"));
      throw new BackendError("Could not start native helper. Run bun run build:native");
    }
    this.proc.once("exit", () => {
      this.exited.resolve();
      this.fail(new BackendError("Native helper exited"));
    });
    this.proc.stdin!.on("error", die);
    const video = this.proc.stdio[3] as Readable;
    const reader = new FrameReader((id, epoch, frame) => {
      const pending = this.pending.get(id);
      if (epoch === generation && pending?.video) pending.finish(undefined, frame);
    });
    video.on("error", die);
    video.on("data", chunk => {
      try { reader.push(chunk); } catch (e) { die(e as Error); }
    });
    const lines = createInterface({ input: this.proc.stdout! });
    lines.on("error", die);
    lines.on("line", line => {
      try {
        const message = JSON.parse(line);
        if (message.generation !== this.generation) return;
        if (message.kind) {
          const e: Activity = message;
          if (!this.onActivity) {
            this.buffered.delete(e.kind);
            this.buffered.set(e.kind, e);
          }
          this.onActivity?.(e);
          return;
        }
        const pending = this.pending.get(message.id);
        if (message.error) {
          pending?.finish(message.unsupported ? new Unsupported(message.unsupported, message.error)
            : new BackendError(message.error));
        } else if (pending && !pending.video) pending.finish(undefined, message);
      } catch (err) { die(err as Error); }
    });
  }
  observe(fn?: (event: Activity) => void) {
    this.onActivity = fn;
    if (fn) {
      for (const e of this.buffered.values()) fn(e);
      this.buffered.clear();
    }
  }
  private fail(error: Error) {
    if (this.closed) return;
    this.closed = true;
    for (const request of this.pending.values()) request.finish(error);
    if (this.proc.exitCode == null && this.proc.signalCode == null) {
      this.proc.kill();
      const force = setTimeout(() => this.proc.kill("SIGKILL"), 1500);
      force.unref();
      void this.exited.promise.then(() => clearTimeout(force));
    }
    const event = { kind: "revoked", at: performance.now(), reason: error.message } as const;
    if (this.onActivity) this.onActivity(event);
    else this.buffered.set(event.kind, event);
  }
  request<T = Response>(op: string, fields: object = {}, signal?: AbortSignal): Promise<T> {
    if (this.closed) return Promise.reject(new BackendError("Native helper closed"));
    signal?.throwIfAborted();
    const id = ++this.serial;
    return new Promise<T>((resolve, reject) => {
      const abort = () => {
        this.proc.stdin!.write(JSON.stringify({ op: "cancel", id, generation: this.generation }) + "\n");
        finish(new DOMException("Interrupted", "AbortError"));
      };
      const finish = (error?: Error, value?: unknown) => {
        if (!this.pending.delete(id)) return;
        signal?.removeEventListener("abort", abort);
        clearTimeout(timer);
        if (error) reject(error); else resolve(value as T);
      };
      const timer = setTimeout(() => this.fail(new BackendError(op + " timed out")), op === "open" ? 120_000 : 8000);
      this.pending.set(id, { finish, video: op === "capture" });
      signal?.addEventListener("abort", abort, { once: true });
      this.proc.stdin!.write(JSON.stringify({ op, id, generation: this.generation, ...fields }) + "\n");
    });
  }
  async close() {
    this.observe();
    if (this.closed) return;
    const timeout = setTimeout(() => {
      this.fail(new BackendError("Helper did not stop"));
      this.proc.kill("SIGKILL");
    }, 2500);
    try { await this.request("close"); } catch { /* already disconnected */ }
    finally {
      this.proc.stdin?.end();
      await this.exited.promise;
      clearTimeout(timeout);
      this.closed = true;
    }
  }
}

// Linux input-event-codes.h values used by the native input backends.
const LINUX_KEYCODES: Record<string, number> = {
  escape: 1, esc: 1,
  "1": 2, "2": 3, "3": 4, "4": 5, "5": 6, "6": 7, "7": 8, "8": 9, "9": 10, "0": 11,
  minus: 12, "-": 12, equal: 13, "=": 13, backspace: 14, tab: 15,
  q: 16, w: 17, e: 18, r: 19, t: 20, y: 21, u: 22, i: 23, o: 24, p: 25,
  "[": 26, "]": 27, enter: 28, return: 28, ctrl: 29, control: 29,
  a: 30, s: 31, d: 32, f: 33, g: 34, h: 35, j: 36, k: 37, l: 38,
  ";": 39, "'": 40, "`": 41, shift: 42, "\\": 43,
  z: 44, x: 45, c: 46, v: 47, b: 48, n: 49, m: 50,
  ",": 51, ".": 52, "/": 53,
  option: 56, alt: 56, space: 57, capslock: 58,
  f1: 59, f2: 60, f3: 61, f4: 62, f5: 63, f6: 64, f7: 65, f8: 66, f9: 67, f10: 68,
  f11: 87, f12: 88,
  home: 102, up: 103, pageup: 104, left: 105, right: 106, end: 107, down: 108, pagedown: 109,
  insert: 110, delete: 111,
  cmd: 125, command: 125, meta: 125, super: 125,
};

// Only map printable US characters when the device lacks a UTF-8 text channel.
const shifted = '~!@#$%^&*()_+{}:"<>?|';
const unshifted = "\x601234567890-=[];',./\\";
function textKeys(ch: string) {
  const index = shifted.indexOf(ch);
  const name = ch === " " ? "space" : ch === "\t" ? "tab" : ch === "\n" || ch === "\r" ? "enter" :
    index >= 0 ? unshifted[index]! : ch.toLowerCase();
  const code = LINUX_KEYCODES[name];
  if (!code || !/^[\x20-\x7e\n\r\t]$/.test(ch)) throw new Error("Backend requires US keyboard text");
  return index >= 0 || /[A-Z]/.test(ch) ? [42, code] : [code];
}

class NativeInput implements InputBackend {
  private held = new Set<string>();
  buttonHeld = false;
  get heldModifiers() {
    return [...this.held].filter(key => [29,42,56,125].includes(LINUX_KEYCODES[key]!));
  }
  isKeyHeld(name?: string) {
    return name == null ? this.held.size > 0 : [...this.held].some(k => LINUX_KEYCODES[k] === LINUX_KEYCODES[name.toLowerCase()]);
  }
  constructor(private client: NativeClient, readonly isolated: boolean, private utf8: boolean) {}
  reset() { this.held.clear(); this.buttonHeld = false; }
  async release() {
    try { await this.client.request("release"); } finally { this.reset(); }
  }
  async perform(a: Action, _display: Display, signal: AbortSignal, frame?: FrameProof) {
    if (a.type === "text") {
      const characters = Array.from(a.text);
      const chords = this.utf8 ? undefined : characters.map(textKeys);
      for (let i = 0; i < characters.length; i += this.utf8 ? 16 : 1) {
        const action = chords ? { type: "hotkey", keys: chords[i] } :
          { type: "text", text: characters.slice(i, i + 16).join("") };
        await this.client.request("input", { action, frame: frame?.id }, signal);
      }
      return;
    }
    const names = "keys" in a ? a.keys.map(k => k.toLowerCase() === "spotlight" ? "super" : k.toLowerCase()) : [];
    const keys = names.map(k => LINUX_KEYCODES[k]);
    if (keys.length > 16 || keys.includes(undefined)) throw new Error("Unsupported key");
    const kind = a.type === "move" && this.buttonHeld ? "drag" : a.type;
    await this.client.request("input", { action: { ...a, keys }, kindOfInput: kind, frame: frame?.id }, signal);
    if (a.type === "hold") this.held.add(names[0]!);
    if (a.type === "down") this.buttonHeld = true;
  }
}

class SelectedOverlay extends ProcessOverlay {
  constructor(private selected: Selection, private candidates: readonly Selection["overlay"][]) {
    super(selected.overlay);
  }
  override async start(d: Display, signal: AbortSignal) {
    const errors: string[] = [];
    for (const candidate of this.candidates) {
      signal.throwIfAborted();
      this.backend = candidate;
      try {
        await super.start(d, signal);
        console.log("[desktop]", { ...this.selected, overlay: candidate });
        return;
      } catch (error) {
        this.stop();
        errors.push(candidate + " " + String(error));
      }
    }
    throw new BackendError("Cannot start overlay " + errors.join(", "));
  }
}

let generation = 0;
export async function checkOptions(options: Options, executable?: string[]) {
  const client = new NativeClient(executable, ++generation);
  try {
    const { caps } = await client.request("probe");
    selectBackends(caps, options);
  } finally { await client.close(); }
}
export function backendFactory(options: Options, executable?: string[]): BackendFactory {
  return async signal => {
    const skip = new Set<string>();
    for (;;) {
      const client = new NativeClient(executable, ++generation);
      let selected: Selection | undefined;
      try {
        const { caps } = await client.request("probe", {}, signal);
        const available = Object.fromEntries(Object.entries(caps).map(([role, values]) =>
          [role, values.filter((v: string) => !skip.has(role + ":" + v))])) as unknown as Capabilities;
        selected = selectBackends(available, options);
        const opened = await client.request("open", { ...selected, autoInput: !options.input,
          autoActivity: !options.activity }, signal);
        const chosen = opened.selected;
        for (const [role, value] of Object.entries(options))
          if (chosen[role as Role] !== value) throw new BackendError("--" + role + " " + value + " unavailable");
        const input = new NativeInput(client, chosen.input === "multi-seat", !!opened.utf8);
        const overlay = new SelectedOverlay(chosen, options.overlay ? [chosen.overlay] :
          choices.overlay.filter(v => caps.overlay.includes(v)));
        const display = opened.display;
        const native: Backends = {
          input, overlay,
          capture: {
            async open() { return display; },
            capture(_, s) { return client.request<VideoFrame>("capture", {}, s); },
            close: () => client.close(),
          },
          activity: {
            detection: chosen.activity === "evdev" ? "physical" : chosen.activity,
            async start(_, interrupt) {
              client.observe(event => {
                interrupt(event);
                if (event.kind === "lost" || event.kind === "revoked" || event.kind === "click" ||
                    event.kind === "keyboard" || (event.kind === "pointer" &&
                    (chosen.activity === "cursor" || input.buttonHeld))) input.reset();
              });
            },
            stop() { client.observe(); },
          },
        };
        return native;
      } catch (e) {
        await client.close();
        if (e instanceof Unsupported && selected && !options[e.role] && !signal.aborted) {
          console.warn("[desktop]", e.message);
          skip.add(e.role + ":" + selected[e.role]);
          continue;
        }
        throw new BackendError((selected ? JSON.stringify(selected) + " " : "") + String(e));
      }
    }
  };
}
