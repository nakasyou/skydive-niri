import { readFileSync, writeFileSync, unlinkSync } from "node:fs";
import { homedir, tmpdir } from "node:os";
import { join } from "node:path";
import { spawnSync, spawn, type ChildProcess } from "node:child_process";
import { createSocket, type Socket } from "node:dgram";
import * as readline from "node:readline/promises";
import { Database } from "bun:sqlite";
import { CommandQueue, Desktop, commandType, controlLevel, ntpNow, type CommandResult } from "./desktop/desktop";
import { backendFactory, checkOptions } from "./desktop/native";
import { BackendError, parseBackends } from "./desktop/selector";
import { HistorySync, RestoreRejected, retryRestore, type RestoreMode, type Frame } from "./history-sync";
import { check, decode, encode, event, identifier, object, offerBody, openChannel, requestClose, selectedDot, SessionState,
  type Fields, type Message } from "./protocol";
import {
  RTCPeerConnection,
  RTCRtpCodecParameters,
  MediaStreamTrack,
  RtpPacket,
  RtpHeader,
  type RTCDataChannel,
} from "werift";

interface CodexAuth {
  tokens?: {
    access_token?: string;
    account_id?: string;
  };
}

class HistoryStore {
  readonly db: Database;

  constructor(dbPath = join(homedir(), ".skydive-niri.sqlite3")) {
    this.db = new Database(dbPath);
    this.db.run(`
      CREATE TABLE IF NOT EXISTS tasks (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        session_id TEXT NOT NULL,
        request TEXT NOT NULL,
        source TEXT NOT NULL,
        state TEXT NOT NULL,
        created REAL NOT NULL,
        activated REAL,
        deactivated REAL,
        submission_id TEXT
      )
    `);
    if (!this.db.query("SELECT 1 FROM pragma_table_info('tasks') WHERE name='submission_id'").get())
      this.db.exec("ALTER TABLE tasks ADD COLUMN submission_id TEXT");
    this.db.exec("CREATE UNIQUE INDEX IF NOT EXISTS local_submissions ON tasks(submission_id)");
    this.db.run(`
      CREATE TABLE IF NOT EXISTS history_items (
        id INTEGER PRIMARY KEY AUTOINCREMENT,
        session_id TEXT NOT NULL,
        task_id INTEGER,
        created_at INTEGER NOT NULL,
        kind TEXT NOT NULL,
        payload TEXT NOT NULL
      )
    `);
  }

  createTask(sessionId: string, request: string, submissionId: string): number {
    const now = Date.now() / 1000;
    const res = this.db
      .query(
        "INSERT INTO tasks (session_id, request, submission_id, source, state, created, activated) VALUES (?, ?, ?, 'text', 'active', ?, ?)"
      )
      .run(sessionId, request, submissionId, now, now);
    return Number(res.lastInsertRowid);
  }

  localTask(submission: unknown) {
    if (typeof submission !== "string") return null;
    return this.db.query<{ id: number }, [string]>("SELECT id FROM tasks WHERE submission_id=?")
      .get(submission)?.id ?? null;
  }

  activateTask(taskId: number) {
    this.db.run("UPDATE tasks SET state='active',activated=?,deactivated=NULL WHERE id=?", [Date.now() / 1000, taskId]);
  }

  finishTask(taskId: number, state: "done" | "dismissed" = "done") {
    const now = Date.now() / 1000;
    this.db
      .query("UPDATE tasks SET state = ?, deactivated = ? WHERE id = ?")
      .run(state, now, taskId);
  }

  listTasks(limit = 10): Array<{ id: number; request: string; source: string; state: string; created: number }> {
    return this.db
      .query("SELECT id, request, source, state, created FROM tasks ORDER BY id DESC LIMIT ?")
      .all(limit) as any;
  }

  append(sessionId: string, kind: string, payload: unknown, taskId?: number | null) {
    try {
      this.db
        .query("INSERT INTO history_items (session_id, task_id, created_at, kind, payload) VALUES (?, ?, ?, ?, ?)")
        .run(
          sessionId,
          taskId ?? null,
          Date.now(),
          kind,
          typeof payload === "string" ? payload : JSON.stringify(payload)
        );
    } catch {}
  }

  recent(limit = 10): Array<{ session_id: string; created_at: number; kind: string; payload: string }> {
    return this.db
      .query("SELECT session_id, created_at, kind, payload FROM history_items ORDER BY id DESC LIMIT ?")
      .all(limit) as any;
  }
}

function loadCodexAuth() {
  const authPath = join(process.env.CODEX_HOME || join(homedir(), ".codex"), "auth.json");
  const raw = JSON.parse(readFileSync(authPath, "utf8")) as CodexAuth;
  const accessToken = raw.tokens?.access_token;
  const accountId = raw.tokens?.account_id;
  if (!accessToken) {
    throw new Error(`No tokens.access_token found in ${authPath}`);
  }
  return { accessToken, accountId };
}

class H264RtpSender {
  private seq = Math.floor(Math.random() * 65535);
  private readonly origin = Math.floor(Math.random() * 0xffffffff);

  constructor(
    private readonly track: MediaStreamTrack,
    private readonly ssrc: number,
    private readonly payloadType = 97
  ) {}

  sendNalus(nalus: Buffer[], monotonic: number, mtu = 1150) {
    const timestamp = (this.origin + Math.round(monotonic * 90)) >>> 0;
    for (let nIdx = 0; nIdx < nalus.length; nIdx++) {
      const nalu = nalus[nIdx]!;
      const isLastNalu = nIdx === nalus.length - 1;
      if (nalu.length <= mtu) {
        const pkt = new RtpPacket(
          new RtpHeader({
            payloadType: this.payloadType,
            sequenceNumber: this.seq++ & 0xffff,
            timestamp,
            ssrc: this.ssrc,
            marker: isLastNalu,
          }),
          nalu
        );
        this.track.writeRtp(pkt);
      } else {
        const naluHeader = nalu[0]!;
        const fNri = naluHeader & 0xe0;
        const naluType = naluHeader & 0x1f;
        const fuIndicator = fNri | 28;
        let offset = 1;
        while (offset < nalu.length) {
          const end = Math.min(offset + mtu - 2, nalu.length);
          const isStart = offset === 1;
          const isEnd = end === nalu.length;
          const fuHeader =
            (isStart ? 0x80 : 0) | (isEnd ? 0x40 : 0) | naluType;
          const payload = Buffer.allocUnsafe(2 + (end - offset));
          payload[0] = fuIndicator;
          payload[1] = fuHeader;
          nalu.copy(payload, 2, offset, end);

          const pkt = new RtpPacket(
            new RtpHeader({
              payloadType: this.payloadType,
              sequenceNumber: this.seq++ & 0xffff,
              timestamp,
              ssrc: this.ssrc,
              marker: isLastNalu && isEnd,
            }),
            payload
          );
          this.track.writeRtp(pkt);
          offset = end;
        }
      }
    }
  }
}

/**
 * Decodes incoming Opus RTP packets via ffmpeg and plays them through PipeWire (`pw-play`).
 */
class AudioPlayer {
  private udp: Socket | null = null;
  private ff: ChildProcess | null = null;
  private pw: ChildProcess | null = null;
  private sdpPath: string | null = null;
  private port = 0;

  start(payloadType = 96) {
    if (this.udp) return;
    this.port = 40000 + Math.floor(Math.random() * 10000);
    this.sdpPath = join(tmpdir(), `skydive-audio-in-${process.pid}-${this.port}.sdp`);
    const sdp = [
      "v=0",
      "o=- 0 0 IN IP4 127.0.0.1",
      "s=SkydiveAudio",
      "c=IN IP4 127.0.0.1",
      "t=0 0",
      `m=audio ${this.port} RTP/AVP ${payloadType}`,
      `a=rtpmap:${payloadType} opus/48000/2`,
      "",
    ].join("\r\n");
    writeFileSync(this.sdpPath, sdp);

    this.ff = spawn(
      "ffmpeg",
      [
        "-loglevel",
        "warning",
        "-protocol_whitelist",
        "file,udp,rtp",
        "-i",
        this.sdpPath,
        "-f",
        "s16le",
        "-ar",
        "48000",
        "-ac",
        "2",
        "pipe:1",
      ],
      { stdio: ["ignore", "pipe", "pipe"] }
    );
    this.ff.stderr?.on("data", (d) => {
      const s = d.toString().trim();
      if (s) console.error(`[audio:ffmpeg] ${s}`);
    });
    this.ff.on("exit", (code, sig) => {
      console.log(`[audio:ffmpeg] exited code=${code} sig=${sig}`);
    });
    this.ff.on("error", (err) => {
      console.error(`[audio:ffmpeg] spawn error:`, err);
    });

    this.pw = spawn(
      "pw-play",
      ["--raw", "--rate", "48000", "--channels", "2", "--format", "s16", "-"],
      { stdio: ["pipe", "ignore", "pipe"] }
    );
    this.pw.stderr?.on("data", (d) => {
      const s = d.toString().trim();
      if (s) console.error(`[audio:pw-play] ${s}`);
    });
    this.pw.on("exit", (code, sig) => {
      console.log(`[audio:pw-play] exited code=${code} sig=${sig}`);
    });
    this.pw.on("error", (err) => {
      console.error(`[audio:pw-play] spawn error:`, err);
    });

    if (this.ff.stdout && this.pw.stdin) {
      this.ff.stdout.pipe(this.pw.stdin);
    }
    this.udp = createSocket("udp4");
    console.log(`[audio] AudioPlayer started (udp://127.0.0.1:${this.port}, pt=${payloadType} -> pw-play)`);
  }

  writeRtp(pkt: RtpPacket) {
    if (!this.udp || !this.port) return;
    try {
      const raw = pkt.serialize();
      this.udp.send(raw, this.port, "127.0.0.1");
    } catch {}
  }

  stop() {
    try { this.udp?.close(); } catch {}
    try { this.ff?.kill(); } catch {}
    try { this.pw?.kill(); } catch {}
    if (this.sdpPath) {
      try { unlinkSync(this.sdpPath); } catch {}
    }
    this.udp = null;
    this.ff = null;
    this.pw = null;
    this.sdpPath = null;
  }
}

/**
 * Captures microphone audio via `pw-record` -> `ffmpeg` (Opus RTP) -> WebRTC Audio Track.
 */
class MicStreamer {
  private udp: Socket | null = null;
  private pw: ChildProcess | null = null;
  private ff: ChildProcess | null = null;
  private watchdog: ReturnType<typeof setInterval> | null = null;
  private restartTimer: ReturnType<typeof setTimeout> | null = null;
  private lastPacketAt = 0;
  private packetCount = 0;
  private rtpSeq = Math.floor(Math.random() * 0x8000);
  private rtpTs = Math.floor(Math.random() * 0x7fffffff);
  private recentPeak = 0;
  private lastStartArgs: {
    track: MediaStreamTrack;
    ssrc: number;
    payloadType: number;
    pcmFile?: string;
    target?: string;
  } | null = null;
  public active = false;

  start(track: MediaStreamTrack, ssrc: number, payloadType = 96, pcmFile?: string, target?: string) {
    if (this.active) return;
    this.active = true;
    this.lastPacketAt = Date.now();
    this.packetCount = 0;
    this.lastStartArgs = { track, ssrc, payloadType, pcmFile, target };
    const udp = createSocket("udp4");
    this.udp = udp;

    udp.on("message", (msg) => {
      if (this.udp !== udp || !this.active) return;
      try {
        const pkt = RtpPacket.deSerialize(msg);
        pkt.header.ssrc = ssrc;
        pkt.header.payloadType = payloadType;
        pkt.header.sequenceNumber = this.rtpSeq++ & 0xffff;
        pkt.header.timestamp = (this.rtpTs = (this.rtpTs + 960) >>> 0);
        track.writeRtp(pkt);
        this.lastPacketAt = Date.now();
        this.packetCount++;
        if (this.packetCount === 1) {
          console.log(`[mic] Opus RTP streaming active (ssrc=${ssrc}, pt=${payloadType})`);
        }
      } catch {}
    });

    const scheduleRestart = (reason: string) => {
      if (this.udp !== udp || !this.active || pcmFile || this.restartTimer) return;
      console.warn(`[mic] ${reason} — restarting microphone stream in 500ms...`);
      this.restartTimer = setTimeout(() => {
        this.restartTimer = null;
        if (!this.active || !this.lastStartArgs) return;
        const a = this.lastStartArgs;
        this.stop();
        this.start(a.track, a.ssrc, a.payloadType, a.pcmFile, a.target);
      }, 500);
    };

    udp.bind(0, "127.0.0.1", () => {
      if (this.udp !== udp || !this.active) return;
      const addr = udp.address();
      if (typeof addr === "string") return;
      const port = addr.port;
      if (pcmFile) {
        this.ff = spawn(
          "ffmpeg",
          [
            "-loglevel",
            "quiet",
            "-re",
            "-f",
            "s16le",
            "-ar",
            "48000",
            "-ac",
            "2",
            "-i",
            pcmFile,
            "-re",
            "-f",
            "lavfi",
            "-i",
            "anullsrc=r=48000:cl=stereo",
            "-filter_complex",
            "[0:a][1:a]concat=n=2:v=0:a=1[a]",
            "-map",
            "[a]",
            "-c:a",
            "libopus",
            "-b:a",
            "32k",
            "-application",
            "voip",
            "-frame_duration",
            "20",
            "-payload_type",
            String(payloadType),
            "-f",
            "rtp",
            `rtp://127.0.0.1:${port}`,
          ],
          { stdio: ["ignore", "ignore", "ignore"] }
        );
        console.log(`[mic] Streaming PCM file (${pcmFile}) -> Opus RTP`);
        return;
      }
      const pwArgs = ["--raw", "--rate", "48000", "--channels", "2", "--format", "s16"];
      if (target) {
        pwArgs.push("--target", target);
      }
      pwArgs.push("-");
      this.pw = spawn("pw-record", pwArgs, { stdio: ["ignore", "pipe", "pipe"] });
      this.pw.stdout?.on("data", (d: Buffer) => {
        for (let i = 0; i + 1 < d.length; i += 8) {
          const v = Math.abs(d.readInt16LE(i));
          if (v > this.recentPeak) this.recentPeak = v;
        }
      });
      this.pw.stderr?.on("data", (d) => {
        const s = d.toString().trim();
        if (s) console.error(`[mic:pw-record] ${s}`);
      });
      this.pw.on("exit", (code, sig) => {
        if (this.active) scheduleRestart(`pw-record exited (code=${code}, sig=${sig})`);
      });
      this.pw.on("error", (err) => {
        console.error(`[mic:pw-record] error:`, err);
        if (this.active) scheduleRestart("pw-record error");
      });
      this.ff = spawn(
        "ffmpeg",
        [
          "-loglevel",
          "warning",
          "-f",
          "s16le",
          "-ar",
          "48000",
          "-ch_layout",
          "stereo",
          "-i",
          "pipe:0",
          "-c:a",
          "libopus",
          "-b:a",
          "32k",
          "-application",
          "voip",
          "-frame_duration",
          "20",
          "-payload_type",
          String(payloadType),
          "-f",
          "rtp",
          `rtp://127.0.0.1:${port}`,
        ],
        { stdio: ["pipe", "ignore", "pipe"] }
      );
      this.ff.stderr?.on("data", (d) => {
        const s = d.toString().trim();
        if (s) console.error(`[mic:ffmpeg] ${s}`);
      });
      this.ff.on("exit", (code, sig) => {
        if (this.active) scheduleRestart(`ffmpeg exited (code=${code}, sig=${sig})`);
      });
      this.ff.on("error", (err) => {
        console.error(`[mic:ffmpeg] error:`, err);
        if (this.active) scheduleRestart("ffmpeg error");
      });
      if (this.pw.stdout && this.ff.stdin) {
        this.pw.stdout.pipe(this.ff.stdin);
        this.ff.stdin.on("error", () => {});
      }
      this.watchdog = setInterval(() => {
        if (!this.active) return;
        const staleMs = Date.now() - this.lastPacketAt;
        if (staleMs > 4000) {
          scheduleRestart(`no Opus RTP packets for ${(staleMs / 1000).toFixed(1)}s (total=${this.packetCount})`);
        }
      }, 2000);
      console.log(`[mic] Microphone streaming started (PipeWire target=${target ?? "default"} -> Opus RTP)`);
    });
  }

  getStatus() {
    const peakPct = Math.round((this.recentPeak / 32768) * 100);
    this.recentPeak = 0;
    return {
      active: this.active,
      packets: this.packetCount,
      lastPacketAgoMs: this.lastPacketAt ? Date.now() - this.lastPacketAt : -1,
      peakPct,
    };
  }

  stop() {
    if (!this.active) return;
    this.active = false;
    if (this.watchdog) {
      clearInterval(this.watchdog);
      this.watchdog = null;
    }
    if (this.restartTimer) {
      clearTimeout(this.restartTimer);
      this.restartTimer = null;
    }
    try { this.pw?.kill(); } catch {}
    try { this.ff?.kill(); } catch {}
    try { this.udp?.close(); } catch {}
    this.pw = null;
    this.ff = null;
    this.udp = null;
    this.lastStartArgs = null;
    console.log("[mic] Microphone streaming stopped");
  }
}

type RemoteTask = { row: Fields; sinceRevision: number };
type TaskSnapshot = ReadonlyMap<unknown, RemoteTask>;
type TaskSelection = { local: number | null; remote?: RemoteTask };

// A turn's commands share a selection in execution order. A removal only
// hides it from snapshots taken after the edit, including the live overlay.
function selectionAt(turn: TaskSelection, tasks: TaskSnapshot): TaskSelection {
  if (!turn.remote) return turn;
  const remote = tasks.get(turn.remote.row.id);
  return remote?.sinceRevision === turn.remote.sinceRevision ? { remote, local: turn.local } : { local: null };
}

export class SkydiveSession {
  private pc: RTCPeerConnection | null = null;
  private dc: RTCDataChannel | null = null;
  private rtpSender: H264RtpSender | null = null;
  private audioTrack: MediaStreamTrack | null = null;
  private audioSsrc = 0;
  private audioPlayer = new AudioPlayer();
  private micStreamer = new MicStreamer();
  readonly history: HistoryStore;
  private sessionId = "unknown";
  private turn: TaskSelection = { local: null };
  private tasks: TaskSnapshot = new Map();
  private get selection() { return selectionAt(this.turn, this.tasks); }
  private state = new SessionState();
  private opening?: AbortController;
  private closing?: Promise<void>;
  private audioPayloadType?: number;
  private newHistory = false;
  private commands?: CommandQueue;
  constructor(private readonly desktop: Desktop, dbPath?: string) {
    this.history = new HistoryStore(dbPath);
  }
  private historyTimer?: ReturnType<typeof setTimeout>;
  private sync?: HistorySync;

  get reviewState(): "busy" | "empty" | "idle" {
    const sync = this.sync;
    if (!this.connected || !sync || sync.incomplete || this.state.busy ||
        this.selection.local != null || sync.tasks.some(task => task.state !== "done")) return "busy";
    return sync.tasks.length ? "idle" : "empty";
  }

  syncStatus() {
    if (!this.sync) return "No active history";
    const { revision, tasks, incomplete } = this.sync;
    return { revision, incomplete, tasks: tasks.map(({ id, state, title }) => ({ id, state, title })) };
  }
  private frameTimer: ReturnType<typeof setInterval> | null = null;
  private frameDebounceTimer: ReturnType<typeof setTimeout> | null = null;
  private frameInFlight = false;
  private frameRequested = false;
  private onTurnEnd: ((reason: string) => void) | null = null;
  public connected = false;
  public reasoningEffort = "xlow";
  public micTarget?: string;

  async startFresh() {
    await this.close("new history");
    this.newHistory = true;
  }

  async connect(enableMic = false): Promise<void> {
    if (this.closing) await this.closing;
    if (this.connected) return;
    check(!this.opening, "Connection already in progress");
    let mode: RestoreMode = "pagedTasks";
    for (;;) {
      const controller = new AbortController();
      this.opening = controller;
      const state = this.state = new SessionState();
      try {
        await this.open(enableMic, state, controller.signal, mode);
        return;
      } catch (error) {
        if (this.state === state) await this.close("connection failed", false);
        if (!(error instanceof RestoreRejected)) throw error;
        mode = error.mode;
        console.warn(`[history] Retrying restore with ${mode}`);
      } finally {
        if (this.opening === controller) this.opening = undefined;
      }
    }
  }

  private async open(enableMic: boolean, state: SessionState, signal: AbortSignal, mode: RestoreMode) {
    const { accessToken, accountId } = loadCodexAuth();
    const sync = new HistorySync(this.history.db, accountId || crypto.randomUUID(), this.newHistory, mode);
    const display = await this.desktop.open(signal, event => {
      if (this.state !== state) return;
      if (event?.kind === "revoked") {
        console.error("[desktop]", event.reason ?? "Access revoked");
        void this.close("Desktop unavailable");
        return;
      }
      if (event?.kind === "lost" || event?.kind === "restored") console.warn("[desktop]", event.kind, event.reason ?? "");
      this.commands?.interrupt(event);
      if (this.connected && !this.desktop.policy.paused) this.scheduleFrame(0);
    });
    signal.throwIfAborted();
    console.log(`[desktop] ${display.name} (${display.logical.width}x${display.logical.height}), Level ${controlLevel(this.desktop.backends)}`);
    this.desktop.overlay.setMicState(enableMic);
    this.desktop.overlay.onUiMic = (on) => this.toggleMic(on);
    this.desktop.overlay.onUiText = (txt) => {
      try { if (this.connected) this.sendText(txt); } catch (e) { console.warn("[input]", e); }
    };
    this.desktop.overlay.onUiClose = () => {
      void this.close("UI close").then(() => process.exit(0));
    };

    const headers: Record<string, string> = {
      Authorization: `Bearer ${accessToken}`,
      "User-Agent": "Skydive/1.0 (macOS) SkydiveEvents/1",
      "OAI-Client-Version": "26.1217.1002610",
      "X-Skydive-Preview": "1",
      "Content-Type": "application/json",
    };
    if (accountId) headers["ChatGPT-Account-ID"] = accountId;

    let dot_id: string | undefined;
    const preflight = AbortSignal.any([signal, AbortSignal.timeout(10_000)]);
    try {
      const [usageRes, tboRes] = await Promise.all([
        fetch("https://chatgpt.com/backend-api/wham/usage", { headers, signal: preflight }),
        fetch("https://chatgpt.com/backend-api/tbo/primary", { headers, signal: preflight }),
      ]);
      console.log(`[preflight] wham/usage=${usageRes.status} tbo/primary=${tboRes.status}`);
      if (tboRes.ok) dot_id = selectedDot(await tboRes.json());
    } catch (e) {
      console.warn("[preflight] warning:", e);
    }

    signal.throwIfAborted();
    // The helper reports x264's level_idc. Older helpers default to level 3.1.
    const level = (display.h264Level ?? 31).toString(16).padStart(2, "0");
    const pc = new RTCPeerConnection({
      iceServers: [{ urls: "stun:stun.l.google.com:19302" }],
      codecs: {
        audio: [
          new RTCRtpCodecParameters({
            mimeType: "audio/opus",
            clockRate: 48000,
            channels: 2,
          }),
        ],
        video: [
          new RTCRtpCodecParameters({
            mimeType: "video/H264",
            clockRate: 90000,
            rtcpFeedback: [
              { type: "nack" },
              { type: "nack", parameter: "pli" },
              { type: "ccm", parameter: "fir" },
            ],
            parameters:
              `level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e0${level}`,
          }),
        ],
      },
    });
    this.pc = pc;

    const audioTrack = new MediaStreamTrack({ kind: "audio" });
    const videoTrack = new MediaStreamTrack({ kind: "video" });
    const audioTr = pc.addTransceiver(audioTrack, { direction: "sendrecv" });
    const videoTr = pc.addTransceiver(videoTrack, { direction: "sendonly" });
    this.audioTrack = audioTrack;
    this.audioSsrc = audioTr.sender.ssrc;

    let audioRtpCount = 0;
    pc.ontrack = (ev) => {
      console.log(`[audio] ontrack kind=${ev.track.kind} id=${ev.track.id}`);
      if (ev.track.kind === "audio") {
        let playerStarted = false;
        ev.track.onReceiveRtp.subscribe((pkt) => {
          if (this.pc !== pc || !state.ready) return;
          audioRtpCount++;
          if (!playerStarted) {
            playerStarted = true;
            this.audioPlayer.start(pkt.header.payloadType);
          }
          if (audioRtpCount === 1 || audioRtpCount % 50 === 0) {
            console.log(
              `[audio] recv RTP #${audioRtpCount} (pt=${pkt.header.payloadType}, seq=${pkt.header.sequenceNumber}, bytes=${pkt.payload.length})`
            );
          }
          this.audioPlayer.writeRtp(pkt);
        });
      }
    };

    const dc = this.dc = openChannel(pc);
    const ready = Promise.withResolvers<void>();
    // A transport may fail while ICE or signaling is still in flight.
    void ready.promise.catch(() => {});
    const fail = (error: unknown) => {
      if (this.dc !== dc) return;
      const message = error instanceof Error ? error.message : String(error);
      ready.reject(error instanceof Error ? error : new Error(message));
      if (error instanceof RestoreRejected) return; // connect closes the attempt before retrying
      console.error("[session]", message);
      void this.close(message, false);
    };
    signal.addEventListener("abort", () => ready.reject(new Error("Connection cancelled")), { once: true });
    dc.stateChanged.subscribe(status => {
      if (status === "closed") fail("DataChannel closed");
    });
    pc.connectionStateChange.subscribe(status => {
      if (status === "failed" || status === "closed") fail(`WebRTC ${status}`);
    });
    this.bindChannel(dc, state, sync, mode, ready, fail);

    const offer = await pc.createOffer();
    await pc.setLocalDescription(offer);
    await new Promise<void>((resolve) => {
      if (pc.iceGatheringState === "complete") return resolve();
      const t = setTimeout(resolve, 2000);
      pc.iceGatheringStateChange.subscribe((s) => {
        if (s === "complete") {
          clearTimeout(t);
          resolve();
        }
      });
    });

    const localSdp = pc.localDescription?.sdp ?? offer.sdp;
    signal.throwIfAborted();
    const res = await fetch("https://chatgpt.com/realtime/sd", {
      method: "POST",
      headers,
      signal: AbortSignal.any([signal, AbortSignal.timeout(20_000)]),
      body: offerBody({
        type: "skydive",
        model: "sd-fast",
        dot_id,
        ...sync.bootstrap(),
        computer: {
          platform: "macos",
          ...(this.reasoningEffort && this.reasoningEffort !== "default"
            ? { reasoning_effort: this.reasoningEffort } : {}),
          ...this.desktop.features,
        },
      }, localSdp),
    });
    if (!res.ok) {
      const body = await res.json().catch(() => null);
      if (body && typeof body === "object") {
        const error = (body as Fields).error ?? body;
        if (typeof error === "object") {
          const retry = retryRestore(error as Fields, mode, sync.bootstrap());
          if (retry) throw retry;
        }
      }
      throw new Error(`Session request failed: HTTP ${res.status}`);
    }
    const sdp = state.answer(await res.json());
    signal.throwIfAborted();
    const timer = setTimeout(() => fail("Timed out waiting for session.created"), 15_000);
    try {
      await pc.setRemoteDescription({ type: "answer", sdp });
      signal.throwIfAborted();
      const video = videoTr.sender.codec;
      check(video?.mimeType.toLowerCase() === "video/h264", "H264 not negotiated");
      this.rtpSender = new H264RtpSender(videoTrack, videoTr.sender.ssrc, video.payloadType);
      const audio = audioTr.sender.codec;
      this.audioPayloadType = audio?.mimeType.toLowerCase() === "audio/opus" ? audio.payloadType : undefined;
      await ready.promise;
      signal.throwIfAborted();
      await this.sendCurrentFrame(true);
      this.frameTimer = setInterval(() => void this.sendCurrentFrame(), 1000);
      if (enableMic) this.toggleMic(true);
    } finally { clearTimeout(timer); }
  }

  private bindChannel(dc: RTCDataChannel, state: SessionState, sync: HistorySync, mode: RestoreMode,
                      ready: PromiseWithResolvers<void>, fail: (error: unknown) => void) {
    this.commands = new CommandQueue(state, this.desktop, () => this.batchReporter(), fail);
    let historyQueue = Promise.resolve();
    dc.onMessage.subscribe(data => {
      if (this.dc !== dc) return;
      try {
        const message = decode(data);
        if (message.type === "session.closed") {
          const reason = `session.closed (${message.reason ?? "unknown"})`;
          if (!state.ready) ready.reject(new Error(reason));
          void this.close(reason, false);
          return;
        }
        if (message.type === "error") {
          const error = object(message.error);
          const reason = String(error.message ?? "Server error");
          if (!state.ready) return fail(retryRestore(error, mode, sync.bootstrap()) ?? reason);
          console.error("[server]", reason);
          const kind = state.rejectInput(error);
          if (!kind && error.client_event_id != null) return;
          if (kind === "user") {
            const task = this.history.localTask(error.client_event_id);
            if (task == null) return;
            this.history.finishTask(task, "dismissed");
            if (task !== this.selection.local) return;
            this.interrupt();
            this.selectTask();
          } else if (kind === "reviewResult") this.interrupt();
          this.onTurnEnd?.("server error");
          return;
        }
        if (message.type === "session.created") {
          const session = object(message.session);
          this.sessionId = state.created(session, object(sync.bootstrap().history), sync.revision);
          sync.confirm();
          this.sync = sync;
          this.newHistory = false;
          this.connected = true;
          this.history.append(this.sessionId, "session.created", session);
          console.log(`[session.created] revision=${sync.revision}, resume=${sync.history.resume}`);
          this.updateTask(sync);
          ready.resolve();
          return;
        }
        check(state.ready, "Event before session.created");
        if (message.type.startsWith("memory.")) {
          // Advance edit state synchronously in receive order. Only writes and
          // potentially large archive reads wait for DataChannel backpressure.
          const edit = message.type === "memory.update" || message.type === "memory.attachment.chunk" ||
            message.type === "memory.attachment.unavailable";
          const before = sync.revision, previousTasks = sync.tasks;
          const frames = edit ? [...sync.handle(message)] : sync.handle(message);
          if (before !== sync.revision) this.updateTask(sync, previousTasks);
          if (edit) {
            clearTimeout(this.historyTimer);
            if (sync.incomplete) this.historyTimer = setTimeout(() => {
              if (!state.ready) return;
              try {
                const rejected = sync.expire();
                if (rejected) this.write(rejected);
              } catch (e) { fail(e); }
            }, 30_000);
          }
          historyQueue = historyQueue.then(async () => {
            if (!state.ready) return;
            for (const frame of frames) {
              const deadline = Date.now() + 15_000;
              while (state.ready && dc.bufferedAmount > 512 * 1024) {
                check(Date.now() < deadline, "History send timed out");
                await Bun.sleep(10);
              }
              if (!state.ready) return;
              this.write(frame);
            }
          }).catch(fail);
          return;
        }
        this.receive(message, state, fail);
      } catch (error) { fail(error); }
    });
  }

  private write(data: Frame) {
    check(this.dc?.readyState === "open", "DataChannel unavailable");
    this.dc.send(data);
  }

  private send(message: Message) { this.write(encode(message)); }

  private updateTask(sync: HistorySync, previous?: readonly Fields[]) {
    const { tasks: rows, revision } = sync;
    if (previous?.length === rows.length && previous.every((row, i) => row === rows[i])) return;
    const shown = this.selection.remote?.row;
    const tasks = new Map<unknown, RemoteTask>();
    let activated: RemoteTask | undefined;
    for (const row of rows) {
      const old = this.tasks.get(row.id);
      // Title edits keep the mapping. Reusing an ID after deletion, a state
      // change or reassignment must not revive an earlier activation.
      const same = old && old.row.state === row.state &&
        (old.row.submission_id ?? null) === (row.submission_id ?? null);
      const task = old?.row === row ? old : { row, sinceRevision: same ? old.sinceRevision : revision };
      tasks.set(row.id, task);
      // Several rows can stay active. After restore, only a new activation starts a turn.
      if (!activated && row.state === "active" && (!previous || task.sinceRevision === revision)) activated = task;
    }
    this.tasks = tasks;
    if (!previous || activated) {
      this.selectTask(activated);
    } else if (shown !== this.selection.remote?.row) {
      this.refreshTask();
    }
  }

  private selectTask(remote?: RemoteTask, local = this.history.localTask(remote?.row.submission_id), turn?: TaskSelection) {
    if (!turn) this.turn = { remote, local };
    else {
      turn.remote = remote;
      turn.local = local;
      if (turn !== this.turn) return;
    }
    this.refreshTask();
  }

  private refreshTask() {
    const remote = this.selection.remote?.row;
    this.desktop.overlay.setTask(remote ? String(remote.title ?? remote.request ?? "") : null);
  }

  private receive(message: Message, state: SessionState, fail: (e: unknown) => void) {
    switch (message.type) {
      case "input.accepted": {
        const kind = state.receipt(message);
        if (!kind) return;
        const submission_id = message.submission_id;
        if (kind === "user") {
          this.interrupt();
          this.sync?.touch();
        }
        this.history.append(this.sessionId, message.type, { kind, submission_id, client_event_id: message.client_event_id },
          this.history.localTask(submission_id));
        break;
      }
      case "tool.call":
        this.send(event("tool.result.submit", {
          call_id: identifier(message.call_id), status: "failed", output: "Tool not declared by Skydive.",
        }));
        break;
      case "computer.label.updated":
        this.history.append(this.sessionId, "label", message.title);
        console.log("[STATUS]", message.title);
        break;
      case "annotations.clear":
        void this.commands!.clear().catch(fail);
        break;
      case "computer.commands":
        void this.commands!.enqueue(message, this.sync?.incomplete).then(() => {
          if (state.ready) this.scheduleFrame();
        }).catch(fail);
        break;
      case "computer.safety.started":
      case "computer.safety.finished":
        state.safety(message);
        this.history.append(this.sessionId, message.type, { check_id: message.check_id, outcome: message.outcome });
        break;
      case "response.done":
      case "turn.completed":
      case "session.completed":
        this.onTurnEnd?.(message.type);
        break;
      default:
        if (typeof message.delta === "string") process.stdout.write(message.delta);
        else if (typeof message.text === "string") console.log(message.text);
    }
  }

  private batchReporter() {
    const turn = this.turn, tasks = this.tasks;
    return (id: string, command: Fields, result: CommandResult) => this.report(id, command, result, turn, tasks);
  }

  private report(id: string, command: Fields, result: CommandResult, turn: TaskSelection, tasks: TaskSnapshot) {
    const selection = selectionAt(turn, tasks);
    const type = commandType(command);
    const targeted = ["task.activate", "task.dismiss", "task.finish"].includes(type);
    const remote = targeted ? tasks.get(command.task_id) : undefined;
    const task = targeted ? this.history.localTask(remote?.row.submission_id) : selection.local;
    this.history.append(this.sessionId, "command", command, task);
    this.history.append(this.sessionId, "command_result", { command_id: id, ...result }, task);
    if (result.status === "failed") this.send(event("client.error", {
      command_id: id, code: "command_failed", message: "Command did not complete",
      observed_at_ntp_ms: ntpNow(),
    }));
    this.state.result(id, result, type === "confirm", this.desktop.input.heldModifiers, message => this.send(message));
    if (result.status !== "succeeded") return;
    if (type === "hangup") {
      void this.close("computer.hangup");
      return;
    }
    this.sync?.touch();
    if (type === "task.activate") {
      if (!remote) return;
      if (task != null) this.history.activateTask(task);
      this.selectTask(remote, task, turn);
    } else if (targeted || type === "finish" || type === "stop") {
      if (task != null) this.history.finishTask(task, type === "task.dismiss" ? "dismissed" : "done");
      if (targeted && command.task_id !== selection.remote?.row.id && (task == null || task !== selection.local)) return;
      this.selectTask(undefined, null, turn);
      if (turn === this.turn) this.onTurnEnd?.(type);
    }
  }

  private interrupt() {
    this.commands?.interrupt();
    if (this.connected) this.scheduleFrame(0);
  }

  getMicStatus() {
    return this.micStreamer.getStatus();
  }

  toggleMic(force?: boolean, pcmFile?: string, target?: string) {
    if (target !== undefined) this.micTarget = target;
    const next = force ?? !this.micStreamer.active;
    if (this.connected && next !== this.micStreamer.active) this.interrupt();
    if (next && this.connected && this.audioTrack && this.audioPayloadType !== undefined) {
      if (this.micStreamer.active) this.send({ type: "audio_clear" });
      this.micStreamer.stop();
      this.micStreamer.start(this.audioTrack, this.audioSsrc, this.audioPayloadType, pcmFile, this.micTarget);
      this.desktop.overlay.setMicState(true);
    } else {
      const clear = this.micStreamer.active;
      this.micStreamer.stop();
      if (clear && this.connected) this.send({ type: "audio_clear" });
      if (next) console.warn("[mic] Opus audio unavailable");
      this.desktop.overlay.setMicState(false);
    }
  }

  scheduleFrame(delayMs = 120) {
    if (this.frameDebounceTimer) clearTimeout(this.frameDebounceTimer);
    this.frameDebounceTimer = setTimeout(() => {
      this.frameDebounceTimer = null;
      this.sendCurrentFrame();
    }, delayMs);
  }

  async sendCurrentFrame(initial = false) {
    if (!this.connected || !this.rtpSender) return;
    if (this.frameInFlight) {
      this.frameRequested = true;
      return;
    }
    const sender = this.rtpSender;
    this.frameInFlight = true;
    try {
      await this.desktop.frame(({ nalus, monotonic }) => {
        if (this.rtpSender === sender && this.connected) sender.sendNalus(nalus, monotonic);
      });
    } catch (e) {
      if (initial) throw new BackendError("First frame unavailable: " + String(e));
      if (this.rtpSender === sender && !this.desktop.policy.paused) {
        console.error("[capture] frame error:", e);
        void this.close("Capture lost");
      }
    } finally {
      this.frameInFlight = false;
      if (this.frameRequested && this.connected) this.scheduleFrame(0);
      this.frameRequested = false;
    }
  }

  sendText(prompt: string) {
    if (!this.dc || !this.connected) {
      throw new Error("Session is not connected");
    }
    const submission_id = this.state.submit(prompt, message => this.send(message));
    this.interrupt();
    this.selectTask(undefined, this.history.createTask(this.sessionId, prompt, submission_id));
    this.history.append(this.sessionId, "input.text.append", { submission_id }, this.selection.local);
    console.log(`[send] input.text.append (task #${this.selection.local})`);
  }

  waitTurn(timeoutSec: number): Promise<string> {
    return new Promise((resolve) => {
      const timer = setTimeout(() => {
        this.onTurnEnd = null;
        resolve(`timeout ${timeoutSec}s`);
      }, timeoutSec * 1000);
      this.onTurnEnd = (reason) => {
        clearTimeout(timer);
        this.onTurnEnd = null;
        resolve(reason);
      };
    });
  }

  private stopMedia() {
    if (this.frameTimer) {
      clearInterval(this.frameTimer);
      this.frameTimer = null;
    }
    if (this.frameDebounceTimer) {
      clearTimeout(this.frameDebounceTimer);
      this.frameDebounceTimer = null;
    }
    this.micStreamer.stop();
    this.audioPlayer.stop();
  }

  async close(reason = "manual", notify = true): Promise<void> {
    if (this.closing) return this.closing;
    const pc = this.pc, dc = this.dc;
    const closeEvent = this.state.closing();
    this.connected = false;
    this.state.closed();
    this.pc = null;
    this.dc = null;
    this.rtpSender = null;
    this.audioTrack = null;
    this.audioPayloadType = undefined;
    const commands = this.commands;
    this.commands = undefined;
    this.turn = { local: null };
    this.tasks = new Map();
    clearTimeout(this.historyTimer);
    this.sync = undefined;
    this.opening?.abort();
    this.onTurnEnd?.(reason);
    this.stopMedia();
    const shutdown = async () => {
      // A completed hangup already awaited release in the serialized queue.
      // It is still reporting from inside that queue when close() runs.
      if (reason !== "computer.hangup") {
        try { await commands?.drain(); } catch (error) { console.warn("[keys]", error); }
      }
      await this.desktop.stop();
      if (!pc) return;
      try {
        if (notify && closeEvent && dc?.readyState === "open") {
          await requestClose(dc, closeEvent);
        }
      } catch (error) {
        console.warn("[disconnect]", error);
      } finally {
        await pc.close();
      }
    };
    this.closing = shutdown();
    try { await this.closing; }
    finally { this.closing = undefined; }
  }
}

async function main() {
  const { rest: args, options } = parseBackends(process.argv.slice(2));
  let timeoutSec = 25;
  let enableMic = false;
  let fresh = false;
  let micTarget: string | undefined;
  let audioFile: string | undefined;
  let effort = "xlow";
  const filtered: string[] = [];

  for (let i = 0; i < args.length; i++) {
    if (args[i] === "--") { filtered.push(...args.slice(i + 1)); break; }
    if (args[i] === "--timeout" && args[i + 1]) {
      timeoutSec = Number(args[++i]) || 25;
    } else if (args[i] === "--new") {
      fresh = true;
    } else if (args[i] === "--mic") {
      enableMic = true;
    } else if (args[i] === "--mic-target" && args[i + 1]) {
      micTarget = args[++i];
      enableMic = true;
    } else if (args[i] === "--audio-file" && args[i + 1]) {
      audioFile = args[++i];
    } else if (args[i] === "--effort" && args[i + 1]) {
      effort = args[++i]!;
    } else {
      if (args[i]!.startsWith("--") && args[i] !== "--repl") throw new BackendError("Unknown option " + args[i]);
      filtered.push(args[i]!);
    }
  }

  if (Object.keys(options).length) await checkOptions(options);
  const session = new SkydiveSession(new Desktop(backendFactory(options)));
  session.reasoningEffort = effort;
  session.micTarget = micTarget;
  if (fresh) await session.startFresh();

  process.on("SIGINT", async () => {
    await session.close("SIGINT");
    process.exit(0);
  });

  if (audioFile || (filtered.length && filtered[0] !== "--repl")) {
    try {
      await session.connect(!audioFile && enableMic);
      if (audioFile) session.toggleMic(true, audioFile);
      else session.sendText(filtered.join(" "));
      await session.waitTurn(timeoutSec);
    } finally { await session.close("single shot ended"); }
    return;
  }

  // Interactive REPL (pure Skydive APIs only)
  const rl = readline.createInterface({
    input: process.stdin,
    output: process.stdout,
  });
  console.log(
    "Skydive REPL (/mic、/frame、/tasks、/history、/sync、/effort、/new、/disconnect、exit)"
  );
  try {
    while (true) {
      const line = (await rl.question("\nskydive> ")).trim();
      if (!line) continue;
      if (line === "exit" || line === "quit") {
        await session.close("exit");
        break;
      }
      if (line === "/new") {
        await session.startFresh();
        console.log("[history] Next connection will start a new history.");
        continue;
      }
      if (line === "/disconnect") {
        await session.close("manual /disconnect");
        continue;
      }
      if (line === "/mic-status") {
        console.log("[mic-status]", session.getMicStatus());
        continue;
      }
      if (line === "/mic-list") {
        const res = spawnSync("pactl", ["list", "short", "sources"], { encoding: "utf8" });
        console.log(res.stdout?.trim() || res.stderr || "No sources found");
        continue;
      }
      if (line === "/mic" || line.startsWith("/mic ")) {
        const target = line.startsWith("/mic ") ? line.slice(5).trim() : undefined;
        if (target) session.micTarget = target;
        if (!session.connected) {
          await session.connect(true);
        } else {
          session.toggleMic(target ? true : undefined, undefined, target);
        }
        continue;
      }
      if (line === "/frame") {
        session.sendCurrentFrame();
        console.log("[frame] Sent current screen frame");
        continue;
      }
      if (line === "/sync") {
        console.log(session.syncStatus());
        continue;
      }
      if (line === "/tasks") {
        const rows = session.history.listTasks(10);
        for (const r of rows.reverse()) {
          console.log(`  #${r.id} [${r.state}] (${r.source}) ${r.request}`);
        }
        continue;
      }
      if (line === "/history") {
        const rows = session.history.recent(10);
        for (const r of rows.reverse()) {
          console.log(`  [${new Date(r.created_at).toLocaleTimeString()}] (${r.kind}) ${r.payload.slice(0, 120)}`);
        }
        continue;
      }
      if (line.startsWith("/effort ")) {
        session.reasoningEffort = line.slice(8).trim() || "xlow";
        console.log(`[effort] Set reasoning_effort=${session.reasoningEffort} (次回接続時に反映)`);
        continue;
      }
      try {
        if (!session.connected) {
          await session.connect(enableMic);
        }
        session.sendText(line);
      } catch (err) {
        if (err instanceof BackendError) throw err;
        console.error("Error:", err);
      }
    }
  } catch (err: any) {
    if (err?.code !== "ABORT_ERR" && err?.name !== "AbortError") {
      throw err;
    }
  } finally {
    await session.close("REPL closed");
    rl.close();
  }
}

if (import.meta.main) main().catch((err) => {
  console.error("Fatal:", err);
  process.exit(1);
});
