# Changelog

All notable changes to Earshot (`mod_earshot`). Format follows
[Keep a Changelog](https://keepachangelog.com/); versions follow [SemVer](https://semver.org/).

## [Unreleased]

## [0.4.5] — 2026-11-30

### Fixed
- **The module could abort FreeSWITCH on libwebsockets 4.3** (Debian 13, Ubuntu 24.04). The library counts every context and connection on a log context; a context that
  names none shares one default, and distribution builds change that count without a lock.
  The module runs one context per core, each on its own thread, so the count was raced and
  drifted. Once it had drifted low, the library's own assertion on it (`lwsl_refcount_cx`)
  aborted the process. It was seen when the module was unloaded on a box that had taken
  calls; in a test it also happened with the module left loaded, after a few thousand
  connections opened eight at a time. Each context now has its own log context. libwebsockets 4.0 to 4.2 have no such count and were not affected. A new unit
  test, `ws_pool`, starts and shuts the pool down 40 times with streams in between: it
  aborted every time before the change.

## [0.4.4] — 2026-11-29

### Fixed
- **The caller's wait is measured for agents that play a background sound.** An agent that
  mixes an ambience under everything it sends never falls silent, and 0.4.3 took any audio
  above -40 dBFS for the agent speaking: on such calls every time the caller stopped was
  counted as an overlap and no turn was measured (`turns=0`). Found on the first fleet
  calls with `vad=on`, where the agent's office ambience sat around -45 dBFS. The module now
  tracks the level the agent's audio rests at and counts as speech only audio about 15 dB
  above it, sustained for 100 ms. On two recorded calls of that agent: three turns each and
  no overlaps, where 0.4.3 reported none and three. For an agent that sends true silence
  the figures are unchanged. See docs/API.md, "The caller's wait", for the two limits.

## [0.4.3] — 2026-11-29

### Added
- **The caller's wait, turn by turn.** A new `earshot::turn` event for each turn the agent
  answers (`response-ms`, `speech-ms`, `at-ms`), and in the metrics: `response-max-at-ms`
  (where in the stream the longest wait was), `overlaps` (the caller stopped while the agent
  was still talking) and `waiting-ms` (a caller still waiting; on the final event, the wait
  they hung up on). Needs `vad=on`, which by itself only measures.
- `EARSHOT_COMPAT_OPTIONS`: earshot start options for a stream started with
  `uuid_audio_stream`, whose syntax has no place for them (for example `vad=on metrics=10`).
- **Opus on the WebSocket**: `codec=opus` with `proto=native` sends the caller's audio as one
  Opus packet per binary message and plays Opus from the agent, for links where 64 kbit/s per
  call is too much (measured: 7 to 16 kbit/s of audio). `rate=` 8000 to 48000, `opus_bitrate=`,
  `opus_frame=20|40|60`. Needs libopus at build time; a build without it, another `proto=`, or
  a rate Opus does not have is refused with an error. See docs/API.md, "Opus".
- **docs/WHEN-TO-USE.md**: when Earshot is the right choice and when it is not, now that
  OpenAI and Pipecat (1.17) take SIP calls directly.
- **A Prometheus exporter**, `tools/earshot_exporter.py`: one standard-library file that
  listens to the module's events on the event socket and serves them as `/metrics`
  (streams open and closed, connection errors, audio both ways, drops, time to first audio,
  slowest response, round trip to the agent). Labels are the adapter and the error reason
  only. See docs/API.md, "Prometheus exporter".
- `earshot::connected`, `::reconnected`, `::disconnected` and `::error` carry `stream-id` and
  `proto`; `earshot::metrics` carries `final=true` on the snapshot every stream sends as it
  closes.
- **Hostile-agent tests.** `test_fuzz` feeds every adapter damaged vendor messages and noise
  (a fixed, reproducible sequence); a new `sanitize` CI job builds the whole unit suite with
  AddressSanitizer and UndefinedBehaviorSanitizer (`-DEARSHOT_SANITIZE=ON`) and runs the fuzz
  test long. The live rig's `hostile` scenario does the same to a real FreeSWITCH: damaged
  messages, 5 MB frames, JSON nested 100,000 deep, 20,000 frames at once.
- **A load test**, `test/live/load.sh`: the same calls with and without a stream, at rising
  call counts, with every call's audio checked. Results and how to read them: docs/PROOF.md.
- **`uuid_audio_stream` can behave like the community mod_audio_stream for playback.** With
  `EARSHOT_COMPAT_PLAYBACK=file` (a channel or global variable) each `streamAudio` block is
  written to `<temp_dir>/<uuid>_<n>.tmp.<ext>` and announced with `mod_audio_stream::play`, and
  the module plays nothing: what software written for that module expects, such as
  pipecat-freeswitch, which plays the files over the event socket. The default is unchanged:
  the module plays the audio itself. In this mode a lost connection is not reopened (that
  module never does, and its agents take each connection for a new call);
  `EARSHOT_NO_RECONNECT=false` turns it back on. Checked against pipecat-freeswitch 0.3.0's
  own test bot: `test/live/pipecat_freeswitch.sh`.
- The compat shim reads `STREAM_EXTRA_HEADERS` (the `Authorization` header) and
  `STREAM_HEART_BEAT`, and raises `mod_audio_stream::connect`.
- **A live test rig**: `test/live/run.sh` runs real calls through the module on a real
  FreeSWITCH in one container (no carrier, no keys): audio both ways, the events, every
  command refusal, reconnect, timeouts, the Twilio dialect, and commands racing a stop or a
  hangup, with an AddressSanitizer mode. See `test/live/README.md`.
- **The connection timers are settable per stream.** `connect_timeout=<seconds>` (how long one
  connection attempt may take, default 20, 1 to 120), `liveness=<seconds>|off` (how long a
  connected agent may send nothing, not even a pong, before it is dropped; default 20) and
  `ping=<seconds>` (default 5), as `start` options or the `EARSHOT_CONNECT_TIMEOUT`,
  `EARSHOT_LIVENESS` and `EARSHOT_PING` channel variables. The defaults are what they were.
  The connect timeout used to be libwebsockets' own, fixed at 20 seconds: an agent on a
  platform that holds the handshake open while it starts (a cold serverless instance) was
  abandoned at 20 seconds and reconnected to, which left the first session running next to
  the second. A stream can now wait longer for it, or give up sooner.
- A connection attempt that is abandoned reports `connect timeout` as its reason, once.

- **A stream can stop reconnecting.** `reconnect_max=<attempts>` and
  `reconnect_deadline=<seconds>` (or `EARSHOT_RECONNECT_MAX` / `EARSHOT_RECONNECT_DEADLINE`)
  end the retries after that many failed attempts in a row, or once the agent has been gone
  that long. The stream then fires one `earshot::error` with `reason=gave_up` and sets
  `earshot_failed=true` on the channel, so a dialplan can fall back to a person. With neither
  set a stream keeps trying, as before.
- `earshot::reconnected`, fired when a later connection completes.

### Changed (check your dialplans)
- **`response-ms` and `response-ms-max` are measured differently, and read higher.** The wait
  now runs from the caller's last sound (it ran from the detector's report of the stop,
  `vad_silence_ms` later, so figures were short by about that much: 500 ms by default) to the
  agent's first audible audio played into the call (it ended at any audio received, so an
  agent that sends silence between answers read as answering at once). A stop with the agent
  still talking is counted in `overlaps`, not as a turn. Alerts with thresholds on these
  figures need a second look.
- **`earshot::connected` fires when the agent's handshake completes**, as documented. It used
  to fire as soon as `start` returned, before any connection existed, so an unreachable agent
  produced `connected` followed by errors. It now fires once, on the first connection; an
  application that treated it as "stream started" should use the `+OK` reply to `start`.
- **Agent commands: `transfer`, `play` and `record` arguments are allowlisted.** An agent
  granted these actions could name any dialplan but `inline` (so `LUA:script.lua` ran a script
  as the dialplan), play any URL (`http://`, `shout://`: a request from inside your network to
  an address the agent chose) and record to any absolute path FreeSWITCH can write, or to a
  stream that leaves the box. Now:
  - `transfer` may name only the `XML` dialplan, unless `dialplans=<name,...>` lists another;
  - `record` takes a relative path, or an absolute path under `record_dir=<dir,...>`. **With
    no `record_dir=`, an absolute record path is refused**;
  - `play` and `record` refuse stream schemes unless `media_schemes=<scheme,...>` lists them
    (`tone_stream`, `silence_stream` and `local_stream` stay allowed for `play`).
- **A command whose API failed reports `ok:false`.** FreeSWITCH's `uuid_*` APIs return
  success and put `-ERR ...` in their output; the `command_result` sent to the agent and the
  `earshot::command` audit said `ok:true`. Both now say `ok:false` with the reason in `error`.

### Fixed
- A transcriber stream (`proto=assemblyai`, `proto=cartesia`) no longer plays binary
  messages from the transcriber into the call. Those adapters are documented as audio in
  only; a binary message was decoded and played all the same.
- `first-audio-ms` is at least 1 once the agent has sent audio. An agent on the same host
  can answer in under a millisecond, which read as 0: "no audio yet".
- **ElevenLabs: the agent's audio is played in the format the agent announces.** The audio
  format is a setting of the agent at ElevenLabs, sent in `conversation_initiation_metadata`;
  the adapter ignored it and decoded with the stream's `codec=`/`rate=`, so an agent set to
  `pcm_16000` behind a stream started with the defaults played as noise. Output now follows
  the announcement (`pcm_<rate>` or `ulaw_8000`). The format the agent expects from the
  caller cannot be changed in mid-call: a mismatch is logged once, with the `codec=` and
  `rate=` that fix it.
- **Gemini Live: caller audio waits for `setupComplete`**, as the API requires, on every
  connection. The default model is now `models/gemini-3.8-live`; the old default used a
  `-latest` alias that no Live model has. Name your model in `EARSHOT_SESSION_CONFIG`.
- **Deepgram Voice Agent: a paused or masked stream is kept alive.** With no audio going out,
  Deepgram closes the session (`CLIENT_MESSAGE_TIMEOUT`). The adapter now sends
  `{"type":"KeepAlive"}` every 8 seconds while audio is withheld, and none while it flows.
- **Twilio dialect: the echoed `mark` and the `dtmf` message carry a `sequenceNumber`**, in
  step with `start`, `media` and `stop`, as Twilio's do.
- **A stream that stops now closes its WebSocket properly.** Stopping used to cut the
  connection: the agent saw an abnormal close (1006) on every call end, and a message queued
  just before the stop, such as the Twilio dialect's `stop`, was never sent. What is queued is
  now sent first, then a Close frame with status 1000. This is bounded at 150 ms, so an agent
  that has stopped reading cannot delay a hangup or a transfer; a healthy agent takes a few
  milliseconds. It holds when the agent is talking at that moment, the usual case when a
  caller hangs up in mid-sentence.
- **An agent's `record` to a relative path goes to FreeSWITCH's recordings directory.**
  FreeSWITCH resolves a relative record path against the channel's `sound_prefix`, the
  directory its prompts are played from, so `record` with `file: "x.wav"` wrote among the
  prompts (where an agent could overwrite one) and a later `stop` by the same name failed.
  The module now writes it under the recordings directory, on start and on stop. **If you
  collected agent recordings from the prompts directory, look in `recordings/` instead.**
- **Commands that arrive while a stream is closing can no longer crash FreeSWITCH.** `flush`,
  `status`, `metrics` and `send` from the event socket, and a caller's DTMF digit, could run on
  one thread while another thread tore the same stream down, and use its playback buffer or
  connection after they were freed (an assertion or a use-after-free, in a window of tens of
  milliseconds around every stop and hangup). Teardown and every verb now run under one
  per-stream lock; a verb that loses the race answers `-ERR ... is closing`.
- A second `stop` for a stream that is already stopping is refused; it used to remove the
  media bug twice.
- A `start` that failed after voice-activity detection was set up leaked the detector.

## [0.4.2] — 2026-11-18

A hardening release. Upgrade if agents you do not fully control can connect, if API keys
travel in `EARSHOT_AUTH` / `EARSHOT_SESSION_CONFIG`, or if anyone ever runs
`unload mod_earshot` or `reload mod_earshot` on a box with calls.

### Security
- **API keys no longer leak into events, CDRs and `uuid_dump`.** `EARSHOT_AUTH` (the
  `Authorization` value) and `EARSHOT_SESSION_CONFIG` (vendor session JSON, often with keys and
  the prompt) stayed on the channel after the stream had copied them. FreeSWITCH adds every
  channel variable to channel events, so the keys went to every ESL listener in each
  `earshot::*`, `MEDIA_BUG_*` and `CHANNEL_*` event until hangup, and into the XML/JSON CDR. Both
  are now removed from the channel as soon as the stream has read them, before its first event.
  On a test call: 29 events and the CDR carried the keys before, none after; the agent still
  receives the header. It also means a credential set for one stream is no longer sent to the
  next stream started on the same call (the transcription key reaching the supervisor socket in
  a fan-out dialplan).
- **URLs in events and replies are redacted.** The `url` header of `earshot::connected` and the
  `-ERR could not open websocket` reply drop the query string (`?token=`, `?access_token=`) and
  any `user:password@`; for `proto=vapi`, whose per-call URL is the credential, the path too.
- **An agent can no longer stall or bloat the box by declaring a sample rate.** The rate on a
  `streamAudio` message or a pipecat frame sized a resampler on the service thread that every
  stream on that context shares. Four 8 KB frames declaring 1 to 3 Hz produced 181 MB of
  "audio" and 120 MB of extra resident memory on a test call. Only 8000, 11025, 12000, 16000,
  22050, 24000, 32000, 44100 and 48000 Hz are accepted; audio at any other rate is dropped and
  logged once per stream.
- **A long option name no longer crashes FreeSWITCH.** `start` copied each option's key into a
  64-byte stack buffer using the key's own length; a key of 64 characters or more overran it
  (a 500-character key killed the process). Operator input, but reachable from anything that
  builds the command from call data.
- **`unload mod_earshot` with live streams no longer crashes FreeSWITCH.** Unload freed the
  transport under streams that were still running and unmapped the code their media callbacks
  were executing. It now stops every stream first, exactly as `stop` would, and waits for each
  to finish. The calls stay up without their agent, a warning says how many streams were
  stopped, and the module can be loaded and used again. With three streaming calls, FreeSWITCH
  died before; now the calls stay up through the unload, a reload and a fresh `start`.

### Fixed
- **A reconnect starts clean.** Audio queued for a connection that was then lost used to be
  sent on the next connection, ahead of the protocol preamble: Gemini closes the socket on
  anything before `setup`, OpenAI received audio before `session.update`, a Twilio-dialect
  agent got `media` before `connected`/`start`. Whatever was queued for the lost connection is
  now dropped (and counted in `ws_queue_drops`), and the preamble is always the first thing a
  connection carries. The same goes for DTMF, `send` text, turn notifications and command
  results issued while there was no connection: they used to arrive on the next one, in front
  of its preamble, and are now dropped. Messages sent before the very first connection are kept and follow the
  preamble. A partly received message from the old connection is no longer glued to the first
  message of the new one. Regression test: `test/test_ws_reconnect.c`.
- **Long URLs are sent whole or refused.** The request path was cut at 511 bytes and the URL
  at 1023 without any error, so a long signed URL lost its end. URLs up to 2000 bytes now
  work, with `Authorization` and `X-Earshot-Meta` at full size; a longer one fails the `start`
  with an error. 2000 is the bound because libwebsockets 4.1 and older cut the request line
  at 2048 bytes themselves.
- **No more seconds of silence before a transfer or hangup on a quiet box** (#29). When the
  agent ended the call or asked for a transfer, FreeSWITCH could wait 5 to 10 s before the
  bridge or BYE. The transport's service thread relied on the `lws_service` timeout to run
  its housekeeping, and libwebsockets ignores that timeout: on a context whose only stream
  had just closed, the thread slept with nothing to wake it and `es_ws_destroy` waited out
  its whole bound. Other calls' audio on the same context hid it, so it showed with one call
  or very few. The thread now arms a libwebsockets timer to bound its sleep; teardown takes
  about 15 ms. Not specific to TLS or to a libwebsockets version (reproduced on 4.0.20,
  4.1.6 and 4.3.3 over plain `ws://`).
- **Reconnect works when the call is alone on its context.** For the same reason a stream
  waiting on its reconnect backoff never retried after the second failed attempt unless
  another stream's traffic woke the thread. Regression test for both: `test/test_ws_idle.c`.

### Changed
- `EARSHOT_AUTH` and `EARSHOT_SESSION_CONFIG` are consumed by `start`, including one that is
  refused (duplicate stream id, URL too long). A
  dialplan that set them once and started several streams, or stopped and restarted a stream,
  must set them again before each `start`, or set `EARSHOT_KEEP_CREDENTIAL_VARS=true` to keep
  the old behaviour (and the old exposure). `EARSHOT_META` is not a credential and stays.
- The `url` header of `earshot::connected` shows `?...` in place of a query string.
- A URL whose host name is 256 bytes or longer is refused; it used to be cut.
- `ws_queue_drops` also counts messages dropped because their connection was lost.
- The docs said the outbound queue "buffers audio across a brief blip". It never did: caller
  audio is sent only while connected. They now say what happens.

### Known limits
- The credential variables are on the channel from the moment the dialplan sets them until
  `start` runs. Events in that window still carry them: with the usual `set` then `earshot`
  pair, that is the `CHANNEL_EXECUTE` / `CHANNEL_EXECUTE_COMPLETE` of the `set` and the
  `CHANNEL_EXECUTE` of `earshot`. Keep the `set` directly before the `start`.
- A credential placed in the URL or in `auth=` is still visible in FreeSWITCH's own record of
  the API command (the `API` / `BACKGROUND_JOB` events and the console log), which the module
  does not control. Prefer `EARSHOT_AUTH`.

## [0.4.1] — 2026-10-04

### Fixed
- **`pause` now pauses.** It stops caller audio and DTMF going to the agent, holds queued
  agent audio and suspends barge-in until `resume` (mod_audio_stream semantics, which
  controllers rely on for "pause until pickCall"). Before, it only closed the ready-gate: the
  agent kept hearing the caller while "paused", and in the default `ready=firstframe` mode the
  next agent frame reopened the gate. `status` reports `paused`.
- **Agent audio frames of any size are played whole.** The native/Deepgram/Vapi binary path
  (clamped at 8 KB: 256 ms of L16 at 16 kHz), the pipecat protobuf path and the base64 JSON
  paths (16 KB) decoded into one fixed buffer and silently dropped the rest of a larger frame.
  Large frames are now decoded in pieces. Regression test: `test/test_proto_audio.c`
  (native L16/PCMU, pipecat protobuf, OpenAI base64 delta).
- **`mask on|off` covers every stream on the channel**, including fan-out transcription or
  supervisor streams, from the operator API and from the agent's `mask` command, and a stream
  started inside an open window starts masked before its media bug goes live. Before, it
  masked only the stream it was addressed to, so a side stream kept receiving the card number.
- **Twilio marks are echoed at their position in the audio**, after the audio queued before
  each mark has played, in order. Before, every pending mark was echoed only once the whole
  play buffer drained. Marks pinned to audio discarded by a flush/clear are still echoed at
  once (Twilio reports cleared marks too).
- **The caller hears FreeSWITCH's own audio while the agent is silent.** WRITE_REPLACE used to
  replace every outbound frame with silence when no agent audio was queued, which muted the
  controller's ringback (`uuid_broadcast`) and hold music until the agent's first word. The
  frame is now left untouched unless agent audio is being played; for 300 ms after the last
  agent frame the line stays silent, so gaps between chunks of one utterance do not let the
  underlying audio blip through. A barge-in hands the line back at once.
- Cross-thread control flags (`ready`, `paused`, `masking`) are read and written with
  atomics instead of plain loads and stores.

### Changed
- `es_ws.h` no longer calls itself a reviewed draft; the header describes the shared
  service-thread pool that has been in place since 0.1.0.
- Docs: new `docs/MODULE-VS-AGENT.md` explaining what module-side VAD is (energy endpointing, not a
  turn model), when to leave it off (agents with their own VAD), and why edge latency metrics differ
  from agent-side metrics; README/FEATURES/WHY say "VAD endpointing" instead of "turn detection".

## [0.4.0] — 2026-10-03

### Added
- The `uuid_audio_stream` compat API now speaks the mod_audio_stream agent dialect, so
  agents and controllers written for that module run unchanged behind Earshot:
  `{"type":"streamAudio",...}` audio is played to the caller (L16 at the stated rate,
  resampled to the channel rate when they differ); `{"control":{"command":...}}`
  messages are surfaced as the `mod_audio_stream::json` event, with `clear` also
  acting as a barge-in; `clear_playback` drops queued agent audio; the metadata after
  `<rate>` is sent to the agent as the first text frame; connect failures and closes
  are mirrored as `mod_audio_stream::error` / `mod_audio_stream::disconnect`.

### Changed
- README: removed the commercial support section.

## [0.3.0] — 2026-08-15

### Security
- **Control-channel argument validation (control-channel RCE hardening).** The agent control
  channel translated `{"type":"command",...}` into `uuid_*` APIs with arguments taken verbatim from
  the agent, and the action whitelist was framed as the security boundary. It wasn't: `uuid_broadcast`
  accepts FreeSWITCH's `app::args` execute form, so `{"action":"play","file":"system::…"}` ran a
  dialplan application (shell command → **RCE**); `uuid_transfer` with `dialplan=inline`, `uuid_record`
  paths, and `uuid_setvar` of `execute_on_`/`api_on_` variables were similar escalation vectors.
  Arguments are now validated before execution (new pure-C, unit-tested `es_cmdguard`): the `::`
  app-exec form, the `inline` dialplan, `..` path traversal, whitespace (which the space-joined
  argument string let an agent use to forge a later positional argument — e.g. smuggling `inline`
  through a `transfer` destination), and execution-triggering variable names (`setvar` is restricted
  to identifier-shaped names, excluding the `execute`/`hook`/`api_on` families by substring) are all
  rejected, and blocked attempts are recorded in the `earshot::command` audit with a reason.
  Requires the opt-in control channel (`commands=`), so default deployments were never exposed.
- **Per-action `commands=` allowlist.** `commands=` now accepts a comma list of allowed actions
  (`commands=play,hangup`) in addition to `commands=true` (all, back-compat) / `false` (off), so
  enabling one capability no longer grants `transfer`/`setvar`/`record`.
- **`setvar` is fail-closed behind a `setvars=` name allowlist.** A name denylist cannot secure
  `setvar` — identifier-clean variables such as `transfer_after_bridge` reach the `inline` dialplan
  (RCE) through their *value* when FreeSWITCH later space-splits it — so only variable names listed
  in `setvars=<name,...>` are settable, and none are settable by default.

### Added
- **Start-option robustness.** `ES_MAX_ARGV` raised 16 → 48 so the full documented option set
  parses — previously any option past the 13th slot was silently merged into the last field and
  mis-parsed (e.g. `vad=` swallowing `on vad_barge=on metrics=10`); the parser now also warns when
  it hits the token limit.
- **Unrecognized-option warning.** A mistyped start option (e.g. `vad_slience_ms=`) is now logged
  instead of silently ignored. Only the option *key* is logged, never the value, so a typo'd
  `auth=` cannot leak a token.
- **mod_audio_stream mix-type warning.** The compat shim now warns when handed a `stereo`/`mixed`
  mix-type it can't honor (Earshot streams a single mono track) instead of silently downmixing.
- **Capacity documentation.** `docs/ARCHITECTURE.md` now states per-stream (play buffer, up to
  2 MB) and per-session (greeting PCM, up to ~1.4 MB) memory so fleets are sized, not surprised.

### Changed
- **Control-channel commands run on a worker pool, not the WebSocket service thread.** A blocking
  `uuid_*` API (`transfer`/`bridge`/`record`/`broadcast`) no longer stalls audio for the other
  calls sharing that shared service thread; a call's commands keep their submission order (routed
  to a stable worker by channel UUID).

### Fixed
- **Use-after-free in the command result echo.** A worker echoing a command result no longer races
  the media-bug teardown that frees the stream's WebSocket — the echo re-locates the stream under a
  session read-lock and is fenced against `es_ws_destroy` by a per-stream mutex.
- **WebSocket receive path gated on `suppress_events`, not just `kill`.** On the orphan-teardown
  timeout path a late inbound frame could reach a sink after the owner freed its play buffer; the
  receive path now also bails on `suppress_events` (set synchronously when teardown starts).
- **Negative reconnect jitter.** Backoff jitter is computed with an unsigned modulo; the previous
  signed cast could go negative and pull the next reconnect slightly early.
- **Mark-queue leak.** A Twilio mark name is freed when the 64-deep mark queue is full
  (`switch_queue_trypush` does not take ownership on failure).

### Internal
- **The module now compiles on same-repo pull requests.** The FreeSWITCH build previously ran only
  on push to `main`, so a compile break in `mod_earshot.c` could pass PR review and land on main; it
  now builds against real FreeSWITCH on same-repo PRs (fork PRs still skip — no secret).
- **`.deb` / module build job fixed.** `cpack -G DEB` gained `file`/`dpkg-dev`, and the artifact
  stage is a real image (`docker create` could not instantiate the former `scratch` stage) — the job
  now produces `mod_earshot.so` + a `.deb` for FS 1.10/1.11.
- **Fuzzing for `es_proto_on_text`.** `test_command_dispatch` now feeds malformed/hostile JSON —
  structural garbage must be ignored, command-shaped garbage must not crash — run under ASan/UBSan.

## [0.2.0] — 2026-08-06

### Fixed
- **Gemini adapter now works against current Gemini Live** (previously never worked). Gemini delivers
  its JSON — `setupComplete`, `serverContent` audio, interruptions — as **binary** WebSocket frames, which
  the adapter was dropping; they're now routed through the JSON parser (es_ws NUL-terminates the receive
  buffer for binary frames too — inert for raw-audio/protobuf consumers, which read by length). Also
  switched the outbound audio to the current `realtimeInput.audio` (the old `mediaChunks[]` is ignored by
  2.5+ models) and updated the default model (`gemini-2.0-flash-exp` is retired). **Live-validated**
  end-to-end (bidirectional audio on a real native-audio agent).
- **ElevenLabs adapter now works against real convai agents** (previously never connected). It now
  advertises the required **`convai`** WebSocket subprotocol (the server answers with it and rejects a
  mismatch), and it **respects `codec=`/`rate=`** instead of forcing µ-law — so `codec=l16 rate=16000`
  matches a `pcm_16000` agent while the µ-law default keeps existing telephony setups unchanged.
  **Live-validated** end-to-end (bidirectional audio on a real agent).

### Added
- **Cartesia adapter** (`proto=cartesia`) — Cartesia ink-whisper **STT** (transcription): PCM16 audio out
  (~100 ms chunks, shared coalescer with `assemblyai`), `{"type":"transcript",…}` in → `earshot::transcript`.
  Audio-in only (`dir=in` fork, no playback); the raw API key rides the URL as `access_token=` (with
  `model`/`encoding`/`sample_rate`/`cartesia_version`) — no auth header needed. **Live-validated** end-to-end.
- **AssemblyAI adapter** (`proto=assemblyai`) — AssemblyAI Universal-Streaming **STT** (transcription):
  PCM16 audio out (coalesced to ≥50 ms chunks — the vendor rejects smaller), `transcript` JSON in →
  a new **`earshot::transcript`** event (`text`, `final`, `corr`, `stream-id`). Audio-in only (use
  `dir=in` as a read-only fork; no playback); auth is the raw API key in the `Authorization` header via
  `EARSHOT_AUTH`. The transcript event is lightweight (uuid + corr, no full channel-variable copy) since
  partials fire many times per second. **Live-validated** end-to-end (accurate partial + final
  transcripts on a real call).
- **Vapi adapter** (`proto=vapi`) — Vapi's WebSocket transport: raw binary audio both ways
  (`pcm_s16le`/`mulaw`, set at REST `POST /call`), JSON control mapped to barge-in
  (`speech-update` role=user / `user-interrupted`). The per-call `websocketCallUrl` is the
  credential — no handshake, auth header, or subprotocol. **Live-validated** end-to-end on a real
  Vapi assistant (bidirectional audio + barge-in). Match `codec=`/`rate=` to the call's `audioFormat`.
- **Caller context + welcome greeting** — `EARSHOT_META` passes per-call context (customer id, tier,
  reason, …) to the agent verbatim as the `X-Earshot-Meta` handshake header, readable by any agent
  framework at connect regardless of `proto`. `greeting=<file>` (or `EARSHOT_GREETING`) plays a fixed
  audio prompt into the channel the moment the ready gate opens — ahead of the agent's first words,
  with no model round-trip — loaded once at `start` and resampled to the channel rate; pairs with
  `ready=connect` so it leads, and barge-in cuts it like any other playout.
- **Box-level mutual TLS (mTLS) + custom CA** — `EARSHOT_TLS_CLIENT_CERT` / `EARSHOT_TLS_CLIENT_KEY`
  present a client certificate on every agent connection; `EARSHOT_TLS_CA` verifies the agent against
  a private CA instead of the system trust store (**box-wide** — public-CA endpoints then fail unless
  they also chain to it). One client identity per box (libwebsockets binds client TLS material at the
  context level; applied to every pooled context at init). Configured via process environment, read
  at module load; the client key must be an unencrypted PEM. Validated end-to-end on a real SIP call
  (FreeSWITCH 1.11.1, libwebsockets 4.0.20) with live audio over the mutually-authenticated wss leg.
- **Barge-in policy engine** — `interruptible=none|dtmf|speech|any` (adds DTMF-triggered barge,
  suppressed during a PCI masking window); `ignore_backchannel` / `sensitivity=low|medium|high` /
  `barge_min_ms` require sustained caller speech so short backchannels don't cut the agent;
  `barge_fade_ms` fades the playout to silence over a ramp instead of a hard cut. Back-compat:
  `vad_barge=on` = `interruptible=speech`. New `barges` counter in `earshot::metrics`.

## [0.1.0] — 2026-08-05

First public release. The transport, full-duplex audio path, and playout are validated
end-to-end on real SIP calls with real audio — live OpenAI Realtime and Deepgram Voice
Agent sessions (the Deepgram one from a hardware SIP phone), plus a shared-pool
concurrency + soak load test. Adapter coverage is deliberately stated per vendor, not
blanket: `openai`, `deepgram`, and `native` are live-validated on a real call; `pipecat`
against Pipecat's official protobuf schema; `twilio` via a WebSocket echo round-trip;
`elevenlabs` and `gemini` are implemented but **not yet live-validated** (see the adapter
status table in the README).

### Added

- **Full-duplex audio bridge** — caller→agent (`READ_STREAM`) and agent→caller (`WRITE_REPLACE`)
  on one leg, with real, validated playback.
- **Seven protocol adapters** (`proto=`): `native`, `twilio` (Media Streams), `openai` (Realtime),
  `deepgram` (Voice Agent), `elevenlabs` (Conversational AI, incl. `ping`→`pong`), `gemini` (Live,
  16k-in/24k-out), `pipecat` (protobuf frames).
- **Codecs + resampling** — G.711 µ-law/a-law + L16; transparent per-direction resampling (8/16/24 kHz).
- **Module-side VAD + turn events** — `earshot::speech_started/stopped`, ready-gate, speech-triggered
  barge-in (`vad_barge`), agent turn-notify (`vad_notify`).
- **Barge-in** — `flush`, protocol `clear`/`interruption`/`speech_started`, and VAD-driven.
- **Control channel** (opt-in `commands=true`) — agent-driven `transfer`/`hangup`/`send_dtmf`/`play`/
  `record`/`setvar`/`hold`/`bridge`/`park`/`mask`, whitelisted to `uuid_*` APIs, audited via
  `earshot::command`.
- **DTMF capture + PCI masking** — `earshot::dtmf` + forward to agent; a masking window mutes caller
  audio and redacts DTMF to the agent during card entry while digits still reach a secure collector.
- **Multi-stream fan-out** — many named streams per channel (`id=`); `dir=in` read-only forks
  (transcription / supervisor); per-stream lifecycle and metrics.
- **Latency KPIs** — `first_audio_ms`, per-turn `response_ms`/`response_ms_max`+`turns`, and
  `ws_rtt_ms` (WebSocket ping/pong probe).
- **Scales with sessions, not threads** — all streams share a small pool of libwebsockets
  service contexts (sized to CPU cores), not a thread + context per stream. Adds ~0 WebSocket
  threads and ~1 MB per session (vs ~1 dedicated thread + ~17 MB before), so a small box holds
  thousands of sessions where thread-per-stream hit a RAM wall near ~420. Validated: 150
  concurrent streams, a 12-minute soak with flat memory/fds/threads, mass-teardown + RST-storm
  with no crash, module unload under live load, and a ThreadSanitizer-clean fuzz run.
- **Reliability** — auto-reconnect with jittered backoff (reset only after a link proves stable),
  a **liveness timeout** that drops a hung/half-open peer and reconnects, and a bounded outbound
  queue (drop-oldest). Agent playout is buffered to hold a full burst-delivered response in order.
- **Observability** — `earshot::metrics` events (periodic / on-close / on-demand JSON); reserved
  custom subclasses; correlation by SIP Call-ID + channel UUID on the handshake.
- **mod_audio_stream compat** — `uuid_audio_stream` / `audio_stream` positional syntax, registered
  only when those names are free.
- **Packaging** — CMake build; unit tests for the portable core (`es_codec`, `es_pb`,
  incl. adversarial protobuf input); CPack `.deb`; a reproducible `Dockerfile`; CI that gates on the
  FreeSWITCH-free unit tests.

### Security

- The Pipecat protobuf parser bounds-checks against remaining bytes (no pointer-arithmetic overflow),
  found and fixed in peer review; covered by `test/test_pb.c`.
- The control channel is **off by default**, opt-in per stream, and whitelisted to call-control APIs.

[Unreleased]: https://github.com/wiringai/mod_earshot/compare/v0.4.0...HEAD
[0.4.0]: https://github.com/wiringai/mod_earshot/compare/v0.3.0...v0.4.0
[0.3.0]: https://github.com/wiringai/mod_earshot/compare/v0.2.0...v0.3.0
[0.2.0]: https://github.com/wiringai/mod_earshot/compare/v0.1.0...v0.2.0
[0.1.0]: https://github.com/wiringai/mod_earshot/releases/tag/v0.1.0
