# Earshot — Features

Earshot (`mod_earshot`) is the reliable, protocol-flexible FreeSWITCH ↔ AI-agent audio
bridge: it taps a channel's audio, streams it to an agent over a WebSocket, and plays the
agent's audio back to the caller — full duplex, on one leg, with the reliability the stock
tooling never delivered.

> Status legend: **✓ shipped** · ◐ partial · ☐ planned
> The core call path — full-duplex audio, VAD/turn-taking, barge-in, DTMF/PCI masking, fan-out, and
> the control channel — is validated end-to-end on real SIP calls (`sipp` + real audio). Protocol
> adapters vary by vendor: `native`, `openai`, `deepgram`, `vapi`, `assemblyai`, `cartesia`, `elevenlabs`, `gemini`,
> and `pipecat` are validated against the live service/schema; `twilio` is framing/echo-tested. Every listed
> adapter has now been run against its real vendor (or, for pipecat, its official schema). See the table in [README](README.md).

---

## At a glance

| Area | Capability |
|---|---|
| Transport | Full-duplex WebSocket (ws/wss), own service thread, never blocks the media path |
| Protocols | `native`, `twilio`, `openai`, `deepgram`, `vapi`, `elevenlabs`, `gemini`, `pipecat`, `assemblyai` + `cartesia` (STT) |
| Audio | G.711 µ-law/a-law + L16, Opus for `proto=native`; transparent resampling 8 k ↔ 16 k ↔ 24 k |
| Turn-taking | Module-side VAD endpointing + speech events, ready-gate, barge-in (`flush` / `clear`), Twilio mark echo |
| Fan-out | Many named streams per channel (`id=`); `dir=in` read-only forks (transcription + supervisor) |
| Call control | Agent-driven control channel (transfer, hangup, DTMF, play, record, …) |
| DTMF & PCI | Caller DTMF capture + forward; maskable window mutes audio + redacts digits to the agent |
| Reliability | Auto-reconnect w/ jittered backoff, bounded outbound queue |
| Observability | `earshot::metrics` events + on-demand JSON + lifecycle events |
| Correlation | SIP Call-ID + channel UUID on the handshake and in the agent's start payload |
| Migration | Drop-in `uuid_audio_stream` / `audio_stream` compat (mod_audio_stream syntax) |

---

## 1. Full-duplex audio bridge  ✓

One media-bug tap carries both directions on a single caller leg:

- **caller → agent** via `SMBF_READ_STREAM`
- **agent → caller** via `SMBF_WRITE_REPLACE`

The playback direction is the headline: every other FreeSWITCH streaming module has
long-standing bugs where agent audio decodes but never reaches the caller. Earshot's
`WRITE_REPLACE` path is validated with real audio in both directions simultaneously.

```xml
<action application="answer"/>
<action application="earshot" data="start ws://agent.internal:9099/ws codec=pcmu"/>
```

## 2. Protocol adapters  ✓

An agent written for any of these speaks to Earshot unmodified — the adapter handles framing,
base64, and the session handshake.

| `proto=` | Wire format | Barge-in signal |
|---|---|---|
| `native` | raw binary frames + small JSON control (`playAudio` / `clear`) | `clear` |
| `twilio` | Twilio Media Streams (`connected`/`start`/`media`/`mark`), base64 µ-law | `clear` |
| `openai` | OpenAI Realtime (`session.update`, `input_audio_buffer.append`, `response.output_audio.delta`) | `speech_started` |
| `deepgram` | Deepgram Voice Agent (`Settings`, raw binary audio) | `UserStartedSpeaking` |
| `vapi` | Vapi WebSocket transport (raw binary audio; per-call `websocketCallUrl` from `POST /call`) | `speech-update`(user) / `user-interrupted` |
| `assemblyai` | AssemblyAI Universal-Streaming **STT** — PCM16 out (≥50 ms chunks), `transcript` in → `earshot::transcript`; `dir=in` fork, no playback | — (transcription) |
| `cartesia` | Cartesia ink-whisper **STT** — PCM16 out (~100 ms chunks), `{type:transcript}` in → `earshot::transcript`; `access_token` in the URL, `dir=in` fork, no playback | — (transcription) |
| `elevenlabs` | ElevenLabs Conversational AI (`convai` subprotocol; `user_audio_chunk` / `{type:audio}`; µ-law or `codec=l16 rate=16000` for pcm_16000 agents), auto `ping`→`pong` | `interruption` |
| `gemini` | Gemini Live (`setup`, `realtimeInput.audio` 16k out / `serverContent` 24k PCM in; **JSON over binary frames**) | `serverContent.interrupted` |
| `pipecat` | Pipecat protobuf `Frame{ audio: AudioRawFrame }` (binary, L16) | `InterruptionFrame` |

- Twilio **marks echo at their position** in the audio, in order (agents that wait on marks work; marks
  on audio discarded by a clear are echoed at once, as Twilio does).
- OpenAI negotiates the `realtime` WebSocket subprotocol automatically (auth via `EARSHOT_AUTH`).
- ElevenLabs' `ping` keepalive is answered with `pong` automatically (no dropped sessions), and its
  audio is played in the format the agent announces at connect (`pcm_<rate>` or `ulaw_8000`).
- Gemini's asymmetric rates (16 kHz in / 24 kHz out) are resampled transparently to the channel; caller
  audio is held until the server's `setupComplete`.
- Deepgram's Voice Agent is sent a `KeepAlive` every 8 seconds while a stream is paused or masked.
- Pipecat frames are hand-encoded protobuf — the codec is a pure-C unit (`es_pb`) with its own tests.
- `openai`/`deepgram`/`gemini`/`elevenlabs` session config (voice/model/keys/prompt) defaults to an
  audio-format handshake, or supply a full JSON via the `EARSHOT_SESSION_CONFIG` channel variable.

## 3. Codecs & resampling  ✓

- G.711 **µ-law** / **a-law** and **L16** (unit-tested against the canonical ITU/Sun algorithms).
- **Transparent resampling** (FreeSWITCH's bundled speex resampler, no extra dependency) between
  the channel rate and the wire rate — so 16 kHz / 24 kHz agents (e.g. OpenAI `pcm16` @ 24 k) work
  even on an 8 kHz telephony channel. Validated at 8↔16 k and 8↔24 k with amplitude preserved.

```
start ... codec=l16 rate=24000     # pcm16 agent; earshot resamples from the 8k channel
```

- **Opus** (`codec=opus`, `proto=native`) for a link where 64 kbit/s per call is too much: one
  Opus packet per binary message, both ways. Measured on the test rig: 7 to 16 kbit/s of caller
  audio in place of 64. `opus_bitrate=` and `opus_frame=20|40|60` tune it; details and the cost
  in CPU in [docs/API.md](docs/API.md#opus).

```
start ... codec=opus rate=16000 opus_bitrate=16000
```

## 4. Ready-gate  ✓

Designs out "answered into silence": hold playback until media is confirmed flowing, then fire
`earshot::ready` + set the `earshot_ready` channel variable so the dialplan can react.

```
start ... ready=firstframe    # default: open on the agent's first audio frame
          ready=connect       # open as soon as the WebSocket connects
          ready=manual        # open only on an explicit `earshot <uuid> resume`
```

A **welcome greeting** can ride this gate — see [§15](#15-caller-context--welcome-greeting--).

## 5. Barge-in — a policy engine  ✓

Turn detection stays live during playback; when the caller interrupts, buffered agent audio is
dropped — but *what* interrupts, *when*, and *how* are all configurable:

- **What interrupts** — `interruptible=none|dtmf|speech|any` (caller speech via module VAD, caller
  DTMF, both, or nothing). `vad_barge=on` is the back-compat alias for `interruptible=speech`.
- **Ignore backchannels** — `ignore_backchannel=on` (or `sensitivity=low|medium|high`, or an explicit
  `barge_min_ms=<n>`) requires *sustained* caller speech before cutting the agent, so short "yeah/okay"
  don't interrupt.
- **Graceful fade** — `barge_fade_ms=<n>` fades the playout to silence over a linear ramp instead of a
  hard cut (no click); default `0` = instant cut.
- **Manual / protocol** — `earshot <uuid> flush`, and Twilio `clear` / OpenAI `speech_started` /
  Deepgram `UserStartedSpeaking` all map to the same flush. DTMF barge is suppressed inside a PCI
  masking window.

```
start ... interruptible=speech sensitivity=medium ignore_backchannel=on barge_fade_ms=40
```

The `barges` counter is surfaced in `earshot::metrics`.

## 6. VAD endpointing — module-side  ✓

Energy VAD (FreeSWITCH's native `switch_vad`, hangover-aware) runs on the caller's audio in the
media tap, so **any** agent gets turn boundaries — even one that does no endpointing of its own.
It is endpointing (speech, then `vad_silence_ms` of silence), not a turn-prediction model. Off by
default, and meant to stay off for agents that run their own VAD; see
[docs/MODULE-VS-AGENT.md](docs/MODULE-VS-AGENT.md).
On each transition Earshot fires an event, sets `earshot_talking`, and can act on it:

- **`earshot::speech_started` / `earshot::speech_stopped`** events (+ `earshot_talking=true|false` var).
- **Auto barge-in** (`vad_barge=on`): the instant the caller speaks, the agent's queued playback is
  flushed — barge-in that works regardless of the agent's protocol.
- **Turn notify** (`vad_notify=on`): send `{"type":"speech_started"}` / `{"type":"speech_stopped"}`
  to the agent, giving it free endpointing.
- `speech_starts` + `talking` are surfaced in metrics.

```
start ... vad=on vad_barge=on           # endpointing + interrupt-on-speech
          vad_voice_ms=200              # speech held this long -> started (default 200)
          vad_silence_ms=500            # silence this long -> stopped (endpoint budget, default 500)
          vad_mode=2                    # -1 native energy, 0..3 fvad aggressiveness (default 2)
```

**Validated**: real caller audio → `speech_started` + `speech_stopped` events fired, `earshot_talking`
flipped, `speech_starts` counted, and the agent received the turn notifications over the WebSocket.

## 7. Control channel — agent drives the call  ✓  *(opt-in)*

The agent sends `{"type":"command","action":…}` over the same WebSocket; Earshot maps each
**whitelisted** action to the equivalent thread-safe `uuid_*` FreeSWITCH API, executes it, fires an
`earshot::command` audit event, and echoes a `command_result`. Turns an LLM's tool calls into real
telephony actions. **Off by default** — enable per stream with `commands=true`.

| action | effect |
|---|---|
| `transfer` | `uuid_transfer` — move the call to another extension/context |
| `hangup` | `uuid_kill` — end the call (optional `cause`) |
| `send_dtmf` | `uuid_send_dtmf` — send digits (e.g. navigate an IVR) |
| `play` / `stop_play` | `uuid_broadcast` / `uuid_break` — play or stop a prompt |
| `record` | `uuid_record` — start/stop recording |
| `setvar` | `uuid_setvar` — set a channel variable |
| `hold` | `uuid_hold` — hold / unhold |
| `bridge` | `uuid_bridge` — bridge to another UUID |
| `park` | `uuid_park` |

```
start ... commands=true
agent → {"type":"command","action":"transfer","to":"9000","id":"c1"}
agent ← {"type":"command_result","id":"c1","action":"transfer","ok":true}
```

Unknown actions are reported `ok:false,"error":"unsupported"`; when the gate is closed,
`ok:false,"error":"disabled"`. Every command is audited via `earshot::command`.

## 8. DTMF capture & PCI masking  ✓

Capture the caller's DTMF and forward it to the agent, with an enterprise-grade **masking window**
for card entry — a self-hosted capability a managed SaaS makes you pay dearly for.

- **Capture** (`dtmf=on`): a session `recv_dtmf` hook turns caller digits into `earshot::dtmf` events
  and forwards them to the agent (native `{"type":"dtmf","digit":"5"}` / Twilio `dtmf` event).
- **Masking window** — `earshot <uuid> mask on|off` (operator) or `{"action":"mask","state":"on"}`
  (agent, via the control channel). The window applies to **every stream on the channel**, so a
  fan-out transcription or supervisor stream goes quiet too. While masked:
  - caller → agent **audio is muted** (spoken card numbers + in-band DTMF never reach the agent),
  - DTMF is **suppressed** from the agent; an `earshot::dtmf` audit event fires with the **digit redacted**,
  - digits still flow to FreeSWITCH, so a secure collector (`play_and_get_digits`) captures the payment.
- The agent (LLM) can mask itself the moment it asks for a card, then unmask when done.

```
earshot <uuid> mask on     # card entry: nothing leaves the box
earshot <uuid> mask off
```

**Validated on real RFC2833 calls**: digits pressed outside the window reached the agent; a digit
pressed *inside* the window did **not** reach the agent (audit event still fired, redacted); and
caller→agent audio froze completely (0 frames) while masked, then resumed.

## 9. Observability  ✓

- **`earshot::metrics` events** — periodic (`metrics=<seconds>`), a final snapshot on close, and
  on-demand (`earshot <uuid> metrics` returns JSON). Fields: `tx/rx-frames`, `tx/rx-bytes`,
  `play-drops`, `commands`, `play-buffered`, `ws-connected`, `ws-reconnects`, `ws-queue-drops`,
  `duration-ms`, `speech-starts`, `talking`, `dtmf`, `masking`.
- **Prometheus exporter**: `tools/earshot_exporter.py` serves these events as `/metrics`
  (labels: adapter and error reason only). See [docs/API.md](docs/API.md#prometheus-exporter).
- **Latency KPIs** — the numbers voice teams optimize, in the same metrics: `first-audio-ms`
  (stream start → agent's first audio), `response-ms` / `response-ms-max` (the caller's last sound →
  the agent's first speech played, per turn; a background sound the agent mixes in is not speech — uses the VAD) + `turns`, and `ws-rtt-ms` (a
  WebSocket ping/pong every 5 s).
- **The caller's wait, turn by turn** — an `earshot::turn` event per answered turn, where in the
  stream the longest wait was (`response-max-at-ms`), stops with the agent still talking
  (`overlaps`), and the wait a caller hung up on (`waiting-ms` on the final event). Silence from
  the agent is not counted as an answer. `vad=on` alone measures without touching the call; for a
  `uuid_audio_stream` controller set `EARSHOT_COMPAT_OPTIONS=vad=on`. See
  [docs/API.md](docs/API.md#the-callers-wait). Validated live: first-audio ≈ 65 ms and RTT = 1 ms against a localhost agent.
- **Lifecycle events**: `earshot::connected`, `earshot::reconnected`, `earshot::ready`, `earshot::command`, `earshot::dtmf`,
  `earshot::speech_started`, `earshot::speech_stopped`, `earshot::turn` (all subclasses reserved, so ESL subscribers receive them).
- **`earshot <uuid> status`** — quick liveness JSON.

```
start ... metrics=10          # emit earshot::metrics every 10s
```

## 10. Reliability  ✓

- Auto-reconnect with **exponential backoff + jitter** (thundering-herd guard).
- **Bounded outbound queue** (drop-oldest) so a slow agent cannot make it grow without bound.
- **A reconnect starts clean**: caller audio is sent only while connected, whatever was queued
  for a lost connection is dropped (counted in `ws_queue_drops`), and the protocol preamble is
  always the first thing a new connection carries.
- **Safe to unload**: `unload mod_earshot` stops every live stream first; calls stay up.
- Single clean teardown path; no crash if the agent hangs up first.

```
EARSHOT_NO_RECONNECT=true     # channel var to disable auto-reconnect (backpressure is automatic drop-oldest)
connect_timeout=45            # start option (or EARSHOT_CONNECT_TIMEOUT): give a slow-starting agent 45 s per attempt (default 20)
liveness=60 ping=10           # start options (or EARSHOT_LIVENESS / EARSHOT_PING): drop a silent agent after 60 s (default 20; liveness=off disables)
reconnect_max=5               # start option (or EARSHOT_RECONNECT_MAX): stop after 5 failed attempts in a row
reconnect_deadline=15         # start option (or EARSHOT_RECONNECT_DEADLINE): stop once the agent has been gone 15 s
                              # either way: one earshot::error reason=gave_up, and earshot_failed=true for the dialplan
```

## 11. Correlation-first  ✓

Trace one call across LB / FreeSWITCH / controller / agent by two keys:

- Handshake headers `X-Call-ID`, `X-Channel-UUID`, `X-Correlation-ID`.
- Twilio `start.customParameters` carries `earshot_call_id` + `earshot_channel_uuid`.
- Defaults `corr` to the SIP Call-ID; override with `corr=<id>`.

## 12. mod_audio_stream compatibility  ✓

Drop-in for [amigniter/mod_audio_stream](https://github.com/amigniter/mod_audio_stream)'s positional
syntax so existing dialplans run against Earshot unchanged — native L16 at the requested rate,
resampled to the channel. Registers **only when those names are free**, so it never collides with a
still-loaded `mod_audio_stream`.

```xml
<action application="audio_stream" data="start wss://agent/ws mono 16k"/>
<!-- uuid_audio_stream <uuid> start|stop|pause|resume|send_text ... -->
```

The agent's `streamAudio` is **played by the module**. For software that expects the community
module's behaviour instead (each block written to a file and announced with `mod_audio_stream::play`,
to be played over the event socket, as [pipecat-freeswitch](https://github.com/marujofln/pipecat-freeswitch)
does), set `EARSHOT_COMPAT_PLAYBACK=file`. `STREAM_EXTRA_HEADERS` (the `Authorization` header) and
`STREAM_HEART_BEAT` are honoured. Details in [docs/API.md](docs/API.md#compatibility). The package's
own test bot runs against the module in `test/live/pipecat_freeswitch.sh`.

**Pipecat on FreeSWITCH, two ways:**

| | `proto=pipecat` | pipecat-freeswitch + `EARSHOT_COMPAT_PLAYBACK=file` |
|---|---|---|
| Pipecat side | the built-in `ProtobufFrameSerializer` | the `pipecat-freeswitch` package, unchanged |
| Who plays the bot's audio | the module, in the call's media path | the package, one `playback` per block over the event socket |
| Event-socket connection per call | none | one |
| Temporary files | none | one per block of audio |
| Barge-in | the interruption frame empties the module's buffer | `uuid_break all` from the package |
| Caller audio while the bot speaks | all of it reaches the pipeline | part is lost at each `playback` start: use the package's `lookahead()` (measured: about 80% arrives with it, about a quarter without) |
| Reconnect to the bot | yes, by default | no: each connection is a new call to the package |
| Hang-up at the end, DTMF into the pipeline | your application (the control channel has `hangup`; digits arrive as `{"type":"dtmf"}` text) | done by the package |

## 13. Multi-stream fan-out  ✓

One caller, many sinks. Start several named streams on the same channel — a bidirectional **agent**
plus read-only **forks** (`dir=in`) for live transcription, a supervisor monitor, compliance capture,
analytics — all tapping the caller audio at once. Only the agent (`dir=both`) owns `WRITE_REPLACE`,
so the forks never fight over playback.

```xml
<action application="earshot" data="start ws://agent/ws"/>                          <!-- agent (default) -->
<action application="earshot" data="start ws://stt/ws  id=transcribe dir=in proto=deepgram"/>
<action application="earshot" data="start ws://mon/ws  id=supervisor dir=in"/>
```

Every verb targets a stream by id: `earshot <uuid> status id=transcribe`, `earshot <uuid> stop id=supervisor`.
Each stream has its own protocol, codec, metrics, and lifecycle; all share the call's correlation id.

**Validated**: three streams on one channel all received the caller audio simultaneously; the agent
played back while the forks did not; stopping one fork left the others running.

## 14. Security  ◐

- `wss://` (TLS) with server-cert verification against the system trust store; optional
  `auth=<token>` → `Authorization` header (use the `EARSHOT_AUTH` channel var for a value with a
  space, e.g. `Bearer <key>` — the option list is split on spaces).
- **Credentials do not stay on the channel**: `EARSHOT_AUTH` and `EARSHOT_SESSION_CONFIG` are
  removed once the stream has read them, so they never reach events, CDRs or `uuid_dump`;
  URLs in events are shown without their query string.
- **Agent input is bounded**: declared sample rates are checked against the rates speech
  services use before any resampler is built.
- **Box-level mTLS + custom CA** ✓ *(validated end-to-end on a real SIP call)* —
  `EARSHOT_TLS_CLIENT_CERT` + `EARSHOT_TLS_CLIENT_KEY` present a client certificate on every agent
  connection; `EARSHOT_TLS_CA` verifies the agent against a private CA — note it **replaces the system
  trust store box-wide**, so don't set it on a box that also talks to public-CA vendors. One client
  identity per box (unencrypted-PEM key).
- Control channel is **opt-in** (`commands=true`) and whitelisted to call-control APIs only.
- **PCI/PII masking** shipped (§8): mute audio + redact DTMF to the agent during card entry.
- ☐ Planned: per-stream (multi-identity) mTLS, per-action command scoping, OAuth refresh, consent-gated recording.

## 15. Caller context & welcome greeting  ✓

Two setup-time touches that make an agent feel like it already knows the caller.

**Caller context** — set `EARSHOT_META` (a customer id, account tier, call reason, campaign — any
compact, single-line string; JSON is the natural shape). Earshot sends it verbatim as the
`X-Earshot-Meta` header on the WebSocket handshake, next to `X-Call-ID` / `X-Channel-UUID` /
`X-Correlation-ID`, so **any** agent framework reads it at connect, independent of `proto`. It's
transport-level handshake context; proto-specific session config (voice, model, prompt) still rides
`EARSHOT_SESSION_CONFIG`.

```xml
<action application="set" data="EARSHOT_META={&quot;customer_id&quot;:&quot;C-8842&quot;,&quot;tier&quot;:&quot;gold&quot;}"/>
```

**Welcome greeting** — `greeting=<file>` (or `EARSHOT_GREETING` for a path with spaces) plays a fixed
audio prompt into the channel the moment the [ready gate](#4-ready-gate--) opens, **ahead of the
agent's first words** — no model round-trip, and it never lands in silence. Loaded once at `start`
and resampled to the channel rate (any format FreeSWITCH can open, bounded to 15 s). It's emitted
before any agent audio by whichever thread opens the gate, so it leads in **every** `ready` mode;
barge-in cuts it like any other playout. Use `ready=connect` to greet as soon as the socket connects
rather than on the agent's first frame. For a *dynamic* greeting use the agent's own (e.g. Deepgram's
`greeting`) or pre-render to a file — `greeting=` is a prompt, not TTS.

```
start wss://agent.example/… ready=connect greeting=/opt/prompts/welcome.wav
```

---

## Command & option reference

**Options (`start …`)**: `id=<name>` · `dir=in|out|both` · `codec=l16|pcmu|pcma|opus` · `rate=8000|16000|24000`
· `opus_bitrate=<bits/s>` · `opus_frame=20|40|60`
· `proto=native|twilio|openai|deepgram|vapi|elevenlabs|gemini|pipecat|assemblyai|cartesia`
· `ready=firstframe|connect|manual` · `vad=on` · `vad_barge=on` · `vad_notify=on`
· `vad_mode=-1..3` · `vad_voice_ms=<n>` · `vad_silence_ms=<n>` · `dtmf=on` · `mask=on` · `commands=true`
· `metrics=<seconds>` · `corr=auto|<id>` · `auth=<token>` (or the `EARSHOT_AUTH` var for a value with a space)
· `greeting=<file>` (or the `EARSHOT_GREETING` var)

**Verbs** (all accept an optional `id=<name>` after the verb to target a fan-out stream):
`start` · `stop` · `pause` · `resume` · `flush` · `send <text>` · `mask on|off` · `status` · `metrics`

**Channel variables**: `EARSHOT_SESSION_CONFIG` (openai/deepgram/gemini/elevenlabs) · `EARSHOT_AUTH`
· `EARSHOT_KEEP_CREDENTIAL_VARS` · `EARSHOT_COMPAT_OPTIONS` · `EARSHOT_META` · `EARSHOT_GREETING` · `EARSHOT_NO_RECONNECT` · `EARSHOT_TLS_NO_HOSTNAME_CHECK`
· (set by earshot) `earshot_ready` · `earshot_talking` · `earshot_masking`

**Events**: `earshot::connected` · `earshot::reconnected` · `earshot::ready` · `earshot::metrics` · `earshot::command` · `earshot::dtmf`
· `earshot::speech_started` · `earshot::speech_stopped` · `earshot::turn` · `earshot::transcript`

See [ROADMAP.md](ROADMAP.md) for what's next.
