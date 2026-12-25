# Skydive protocol and drawing implementation notes

These notes cover the arm64 macOS executable `Skydive.app/Contents/MacOS/Skydive`, build `26.1217.1002610` (SHA-256 `c879ad275dd42ac5b51829d4ad0408dcc3ef4e06bcd6af3d55c6af9bab18f4aa`). All addresses are virtual addresses in this binary. The findings come from static analysis of Swift type information, constants, and branches. The analysis used no traffic captures from the live service.

## Findings from the binary

| Area | Evidence | Behavior |
| --- | --- | --- |
| Capabilities advertised at connection time | `0x100b5e1d0`, `0x100b5e4c0`, and arrays starting at `0x100fbd998` | `computer.timing.client_action_freshness` is a boolean. The drawing extensions are `canvas`, `canvas.list`, `ink`, and `annotations.clear`. The preview name is `label_text`. |
| Action freshness | `0x100b6dc30`, `0x10026cc40`, `0x10042c8ec`, `0x1003623e0` | Updates can include `input_video_capture_ntp_ms`. The client filters out old frames, checks timestamps against earlier frames, and offsets a comparison threshold by 50 ms. An invalid context yields `skipped` with the code `stale_context`. |
| Commands and drawing | Near `0x100b6aad0`, `0x100b6deb4`, `0x100b6e004`, and `0x100e8aac0` | The command ID links `begin`, `delta`, `ready`, and `cancelled` updates. The `points` field for ink is an array of strings. A label's `preview` includes `at` and `style`. Shape dimensions are in image pixels. The `angle` field specifies the mouse pointer's orientation in degrees (±360°). |
| Marker (`computer.ink`, `tool: "bg"`) | `0x100b69a70`, `0x100b69f28`, `0x100b6a0f4`, `0x100ab5830`, `0x100acb6cc` | Position with `move`, set color and width with `down`, then draw with one or more `move` commands. Send `lift` to finish. Each `move` takes 1–2,048 points. All other marker gestures require `points: []`. The separate `on` and `off` gestures control the background of subsequent `text1` annotations. |
| Results and cancellation | `0x1002697d8`, `0x10026e35c`, `0x100366740`, `0x100366910` | `computer.command.results` includes `results` and `held_modifiers`. Canceling a running confirmation yields `interrupted` with the code `review_cancelled`. Creating a canvas returns no output. Listing more than 32 canvases fails with `too_many_canvases`. |
| Command timing | `0x100269a5c`, `0x100a394c4`, `0x100a39598` | A successful command's `timestamp` and a `computer.wait` deadline use the same monotonic clock in seconds. For a half-second wait after a result, send its timestamp plus 0.5. The duration in `computer.sleep.ms` remains in milliseconds. |
| DataChannel | `0x100b9a720`, `0x100b998a8`, `0x100bb2d94`, `0x100bb30c8` | The client passes the receive buffer's `data` to the event decoder. Events are limited to 64 KiB. Some send paths set the binary flag and others leave it unset. |
| History page requests | `0x100b54f3c`, `0x10036f660`, `0x10036fb78` | A request for page 0 with `stream = gzip-binary-v1` starts a stream. A loop advances the index through subsequent pages. |
| Archive order | `0x10044ba6c`, `0x10044be18`, `0x10044d028`, `0x10044e5e4` | Deferred tasks come first, followed by files grouped by owning task, then history items sorted by `created DESC, id ASC`. The usual page limit is 256 KiB, including array brackets and commas. If the first record exceeds the limit, it gets a page of its own. |
| History sequence numbers and conflicts | `0x10044acf8`, `0x10044ae20`, `0x100e75fa1`, `HistorySession` | The client finds the highest six-digit suffix among IDs matching `sessionN/window0/itemNNNNNN` in the current session. It checks file updates against the existing revision. |
| Chunked transfers | `0x10044b7dc`, `0x100b5537c` | The client compresses each page's JSON array with gzip, then splits it into chunks. Each binary chunk starts with the header shown below. |

All integers are big-endian. Each chunk can carry up to 32 KiB of payload.

| Byte offsets | Data |
| --- | --- |
| 0–7 | `origin_revision` (UInt64) |
| 8–15 | `page_index` (UInt64) |
| 16–19 | `chunk_index` (UInt32) |
| 20–23 | `chunk_count` (UInt32) |
| 24 onward | Part of the gzip stream for this page |

A standard page response is a `memory.history.page` JSON event carrying a Base64-encoded chunk of uncompressed data. The client validates both incoming text and byte sequences as UTF-8 JSON events. The analysis found no code path that decompresses arbitrary incoming binary data.

## Acknowledgments and command ordering

- On `session.created`, the client checks the event against the session ID from the HTTPS response, the requested revision, and all six fields of the `history` object it sent. Only then does it commit the history update to SQLite. The restore plan determines the remaining item count and the last item sequence number (`0x100b66a90`, `0x100b4f9d4`).
- Text submissions use the same value for `event_id` and `submission_id`. The client also uses `client_event_id` to track acknowledgments for confirmation results, unsuccessful commands, and successful commands that return output. Pending user input and confirmation results prevent further pointer actions. Once the server acknowledges user input, the client invalidates all earlier frames (`0x100269dd0`, `0x10026d660`, `0x10026dc6c`, `0x100354ad8`).
- A repeated `input.accepted` for a text submission with matching IDs is a no-op within the same session. It does not invalidate frames a second time. Result acknowledgments remain single-use (`0x10026d5b4`–`0x10026d5f8`, `0x10026d67c`–`0x10026d6c4`).
- A rejection identifies the affected event in `error.client_event_id` (`0x100b6d820`–`0x100b6d86c`). This releases the corresponding pending input. The Linux client associates commands with the submission current when each command first arrives, so a late rejection of a command or review result cannot interrupt a newer submission.
- Batch sequence numbers start at 1 and increase by one. Gaps, duplicates, and commands received during an incomplete state update are protocol errors. Command names must start with `computer.` (`0x100343e94`, `0x10026d38c`, `0x100353d1c`, `0x100b6f138`).
- Release all keys before typing text. A held key cannot be tapped again. Symbolic shortcuts and confirmation prompts also require all mouse buttons to be up (`0x100a7a8e8`, `0x100a7a984`, `0x100a7b4f4`, `0x100a7a09c`).
- `computer.confirm` requires an `action`, an `at` coordinate pair and a positive `ms` duration of at most 10,000 (`0x100b70148`–`0x100b710dc`). The next click without coordinates uses the point shown during the completed review. Canceling a queued review stops dependent commands in the order they became ready, even when an earlier preview arrived first.
- The action label must contain 1–32 Unicode scalars and no carriage returns or line feeds. The client trims Foundation's `CharacterSet.whitespaces` from both ends and displays `continue` if the result falls outside the native wording rules. Valid labels start with a letter and may contain letters, combining marks, spaces, straight or curly apostrophes and hyphens (`0x100b70e38`, `0x100b7111c`, `0x100a37344`–`0x100a37388`). The Linux client also rejects embedded NUL characters.
- `computer.canvas` requires a nonempty `canvas_id` string without whitespace, plus `origin` and `size` as pairs of integers. The title is optional (`0x100b6ffec`, `0x100b6e3e0`, `0x100b70c68`, `0x100b70f78`, `0x100b71040`).
- `computer.drag` holds the mouse button down across `computer.move` commands until `computer.release` releases it (`0x100b6f664`). While the button is down, the client uses the difference between successive cursor positions to move the pointer. The client also accepts the older drag format with an explicit endpoint.
- Commands to switch, dismiss, or finish a task identify it by `task_id`. The client uses `submission_id` to look up the local task number. If the mapping is unknown, the client does not mark another task as complete. `computer.hangup` checks frame freshness. On success, it stops further commands and media streams and closes the connection.

## Saving and restoring history

- After at least eight hours of inactivity, the client assigns a new session number and ID and carries over synchronized data (`0x100451538`). If a legacy database lacks an activity timestamp, the client resumes the saved session by default on the first connection only. The `/new` command offers an empty history until the client confirms the replacement on `session.created`. A later startup failure leaves that confirmed history available for the next connection.
- Each mutation carries `update_id`, `base_revision`, `next_task_id` and four arrays, even when empty (`upsert_tasks`, `delete_task_ids`, `upsert_files`, `delete_file_ids`). Item arrays are optional. The native task, file and mutation decoders are at `0x100b7c04c`, `0x100b7c644` and `0x100b7ca34`.
- SQLite stores a digest of the latest mutation for retry checks. The Linux client sorts JSON object keys before hashing and preserves array order. On confirmation it replaces the legacy second copy of the mutation with its digest. This local digest does not travel over the channel.
- On confirmation, the Linux client assigns a new `writer_epoch` to the account. This prevents a previously opened session from overwriting cleanup at the same revision. Archive pages and attachment reads also check ownership. The native schema includes a writer epoch and process ownership checks. Linux uses the epoch alone.
- The restore plan excludes expired items that no file references. Conversation text also has a 30-day retention period. The client applies these changes to the database when it confirms the connection. The full set of conditions that trigger cleanup on macOS remains unverified (`0x100455c3c`, `0x1004575c0`).
- New history items require finite timestamps with `created <= expires_at` and distinct positive IDs in `task_ids`. Only `user_text` carries plaintext. An `observation` can omit its sealed body and include up to one JPEG and one WAV attachment. All other kinds require nonempty `ciphertext` (`0x100b4d460`, `0x100b4d9a4`–`0x100b4dbec`).
- Each attachment ID is the lowercase SHA-256 digest of the transferred bytes. The client verifies the size and digest before committing or returning the bytes (`0x100b4c4e4`, `0x100b54ed8`, `0x100454b64`). An observation, image header or system prompt requires a citing file. Removing the last citation removes that item and its attachments from live state (`0x100457f48`, `0x100455c3c`, `0x10045a094`).
- When a later edit brings back a citation and its item, the client checks live attachment storage again (`0x1004541c4`, `0x1004577ec`). A copy kept for the restore snapshot can still answer archive requests while the new edit awaits a download.
- An attachment can move between observations in one update if the earlier item upsert releases its ID before the later upsert claims it. The existence query includes the item ID, so the new owner needs a fresh download (`0x1004578ec`, `0x100454200`, `0x100458cc8`, `0x10045921c`).
- To fetch an attachment, the client requires a reference in the updated file's `referenced_item_ids`. To send it back, the client requires the same reference in the snapshot from the start of the session. It rejects `memory.attachment.request` reads that include `update_id` (`0x100454410`, `0x1004547a8`, `0x10036f5e8`). The separate `memory.history.request` decoder reads only `origin_revision`, `page_index` and `stream` (`0x100e4295c`). File and history item revisions must increase with each update. Deleting a task also deletes its files.
- The client rejects a live mutation if tasks and files plus the snapshot envelope with an empty `items` array exceed 7 MiB (`0x100466f98`, `0x10046885c`, `0x100468ad0`). Larger snapshots already on disk can still use deferred file groups, then deferred inactive tasks. The client fills the remaining space with history items, newest first. The `wire_bytes` value sums individual JSON row sizes. Array delimiters count toward snapshot and page limits. The remaining item count excludes items already sent. The client rejects requests that skip over unsent pages. Transfers time out after 30 seconds of inactivity.
- If an `invalid_session` error at startup indicates that the server does not support the deferred tasks field, the client retries without deferring tasks. If the server does not support the last item sequence number, the client omits that field (`0x100345854`, `0x100345bd4`). The client retries only when it recognizes the error message and the offer contains the corresponding field. If the tasks and files still do not fit, the client uses a checkpoint. The Linux implementation determines what to defer and which size limits to apply.

## Linux implementation and compatibility limits

- The Linux client limits sleep durations and future wait deadlines to 60 seconds.
- Linux tracks safety checks from the first update for a command ID through dispatch. A denial in that interval skips the command, including when it arrives between `begin` and `ready`. All checks still pending at dispatch must allow the action. If a denial prevents a review from opening, dependent actions stop. An independent `canvas.list` or `annotations.clear` first received after that denial waits for any remaining checks.
- Withdrawing a queued command produces a local event. Only reportable completions enter the wire protocol. Preview-only withdrawals and local clears have no ready order. Within a batch, an unsuccessful or withdrawn ready command skips subsequent commands from the same turn except `release` and `confirm.cancel`. This also applies to a list or clear command following a failed or skipped click in the same batch. The exact macOS behavior for mixed batches and overlapping checks remains unverified.
- The client normalizes numeric task IDs, so `1.0` and `1` refer to the same task. The task store resolves the local target from the successful operation and the snapshot captured when the command became ready. If an edit activates a new task while the previous command waits, completion of the older command must not change the new selection or end its turn.
- On startup Linux selects the first active task. On later edits it looks for the first newly active task or active task assigned to another submission, even if an earlier row is still active. A missing `submission_id` and JSON `null` both mean no submission, matching the native optional string decoder (`0x100e43ae0`, `0x100b7c2f8`).
- During a pending user or review acknowledgment, Linux suppresses drawing previews and skips commands received as `ready` except for `release`, `confirm.cancel`, `annotations.clear` and `canvas.list`. The client checks for pending acknowledgments at both receipt and dispatch. The command owns the preview frame. Each queued preview patch retains the frame reference it had on arrival. A later timestamp cannot authorize an earlier patch. Revoking the command's frame invalidates all queued patches before display. This also applies when a batch has already failed or the ready payload is malformed. An explicit timestamp on a ready command takes precedence over the preview timestamp. After suppression, any operation that needs a frame must supply a timestamp on `ready` or its batch. This applies even before the first frame invalidation. A missing timestamp then produces `stale_context`. An acknowledgment does not cancel an independent list or clear in progress. Whether macOS carries a preview's acknowledgment state forward remains unverified.
- In [`controls.cpp`](../src/controls.cpp), `Frames` accepts reference timestamps from the start of capture through the handoff to the RTP sender, with a 50 ms tolerance at each end. The local limits are 64 frames and a maximum frame age of five seconds. User submissions and monitor loss invalidate earlier frames and any frame being captured. Physical activity also sets a per-action capture-time threshold. The 50 ms timestamp tolerance never applies to that threshold. Once earlier frames have been invalidated, the client also skips commands without timestamps. The macOS client has a branch that compares capture timestamps directly. The difference between libdatachannel's time estimates and the live server's estimates has not been measured.
- The [command state machine](../src/command.cpp) tracks each command from its first update to a single terminal result. The [scheduler](../src/scheduler.cpp) retains the head of the queue until the overlay acknowledges preview removal and all safety checks allow execution. Before starting an action it rechecks cancellation, input acknowledgments and frame freshness. Preparing text transfers its chunks to a dedicated waiting state. Only a second check of the gates can start sending those chunks. The sending state owns the progress counter. Each phase owns its data and declares its possible successor types. The executable payload determines the operation. A task operation always carries a validated task ID. A command in rollback retains its failure or interruption until the overlay acknowledges restoration. Only the transition to a terminal result delivers a completion. The success type determines the operation and its output. A successful review returns `continued` or `elapsed`. Canceling an open review interrupts it. Only a canvas listing can fail directly with `too_many_canvases`. Skipped commands can inherit that reason. Duplicate updates and late cancellations cannot release input held by a subsequent command. The protocol converts the typed result to JSON for logging and transmission.
- The drawing state serializes all scene submissions. Each active command holds exclusive ownership of its render or restoration reply. If the command is destroyed, the overlay loop takes over restoration and waits for its acknowledgment before advancing the queue. Each transaction records the operation when it starts and returns that same operation on commit or rollback. A new partial draft keeps the last acknowledged scene for the same command. Skipping or withdrawing the command removes that preview from the rollback target. Preview invalidation during a pending clear leaves the clear in control of the next scene. A rejected or interrupted drawing restores the previous scene, including any still-valid preview, before the next action. If the overlay rejects restoration or fails to acknowledge it in time, the command terminates and the client closes the session.
- The [executor](../src/controls.cpp) advances waits, confirmation prompts, input and drawing one step per iteration. A pending `confirm.cancel` records the reviews it targets and waits for safety approval. Once authorized it may interrupt an open review immediately, with its own result delivered in queue order. A denial or withdrawal before approval leaves the review intact. Canceling a confirmation also cancels dependent commands in other batches of the same turn. Leaving the running state releases unfinished input and closes an open review without waiting for unrelated drawing replies. A successful hold transfers its keys or buttons to the turn that pressed them. A delayed failure or result acknowledgment from an older review cannot release those inputs or cancel the next turn. Pointer motion invalidates the cached position until the backend completes the operation. The client accepts left, middle and right mouse buttons and the legacy `double` click alias. Unknown button names fail before input is sent. The client sends one key chord or a UTF-8 chunk of up to 16 characters at a time. When the input backend completes a chunk synchronously, the next iteration checks for activity and cancellation without an idle delay. Keystrokes already delivered remain in effect after an interruption. The client sends text to the desktop only from the finalized command, ignoring partial input strings.
- [`drawing.cpp`](../src/drawing.cpp) validates drawing commands and sends a shared scene to the selected overlay. Canvases appear as regions of that overlay. Clearing the overlay closes its canvases. The Linux client remembers the last 32 closed IDs and includes them in the list limit. The macOS client uses separate windows and glass effects, and its selection hit testing differs from the Linux client's. The client interprets signed ink coordinates as offsets from the previous position. Drawings with a specified speed take at most five seconds. A scene is limited to 1 MiB and 1,024 shapes, with up to 8,192 points per path.
- Capture, input, activity and overlay backends are selected together. See the [backend options](guide.md#desktop-control) in the user guide.

## Desktop and media lifecycle

Each [session](../src/application.cpp) owns its [desktop backends](../src/desktop/desktop.cpp),
overlay, protocol and peer. The [event loop](../src/event_loop.hpp) checks
single-turn completion and deadlines between command steps. The REPL gives the
session a turn after each input line. Disconnect and exit requests take priority
over the next command step. Closing the session cancels pending
work, releases held input and signals any capture in progress to stop.
The session worker handles protocol events, local activity and input using
its own thread-default GLib context. Each capture
produces one Annex B H.264 access unit of at most 16 MiB, a monotonic acquisition
time and an NTP timestamp. The client allows one capture in flight and checks
its generation before sending. When device loss pauses control, the client
discards both frames and errors from that capture, even after devices return.
A capture still blocked after eight seconds times out. The capture task owns
the encoder and the video reader or PipeWire frame buffer. Session shutdown
requests cancellation and releases input without waiting for a blocked read.
If the native call returns later, the task releases its resources on exit.
The input backend checks freshness and held state immediately before injecting input.

[libdatachannel](../src/media.cpp) negotiates WebRTC, packetizes H.264 and
Opus, and manages RTCP. The worker reads up to eight DataChannel messages per
iteration and checks the overlay again before sending media or advancing a
desktop command. On orderly closure it drains queued messages in order without
advancing desktop commands. Transport errors still end the session immediately.
When a single turn completes, the worker releases held input and stops media.
It applies history updates already in the receive queue before exiting, subject
to the original deadline. Later messages do not extend the turn.

The microphone requires a remote audio direction of `recvonly` or `sendrecv` and
negotiated Opus. Muting discards buffered samples. If the microphone fails to
start or restart, the overlay returns to muted and screen sharing and text
remain available. A source that has sent audio can restart after a failure.
An error or timeout before the first packet of an attempt ends that attempt
without scheduling another restart. A playback failure disables the player for that session
and leaves the data channel and microphone available. libportal manages RemoteDesktop
and ScreenCast sessions, opening the PipeWire connection and connecting to
EIS. The Notify backend submits one input event at a time over GDBus and
waits asynchronously for its reply, including each key-up in a normal release.
An interrupted drag invalidates the cached cursor position. The client commits
a destination only after its input sequence completes. Interruption discards
unsent events and releases pressed keys and buttons immediately on the same
connection. The X11 backend checks each XTEST request directly through XCB
so that error reporting is independent of GTK's process-wide Xlib handler.

The [GTK overlay](../src/overlay/gtk-overlay.hpp) owns the default GLib
context on the main thread. The worker posts updates to that context and
passes drawing scenes as C++ values. It checks for cancellation while waiting
for the first draw, scene updates or a review decision. Each overlay has its
own view, drawing surfaces and queue for text and microphone events. Closing
the window or unmapping the active X11 overlay cancels any
pending review. The GNOME Shell extension communicates over D-Bus. Loss of
the active overlay ends the connection.

## Reproducing the checks

See [Verification](guide.md#verification) for the regression and isolated display tests.
