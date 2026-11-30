# Earshot API

`mod_earshot` registers a dialplan **app** and an **API** named `earshot` (plus a
`uuid_audio_stream`/`audio_stream` compat shim), a set of `earshot::` custom events, and a
few `EARSHOT_*` channel variables. Options are **named** (`key=value`) — no positional order
to memorize, and new options never shift an existing one.

- **App** (dialplan, current channel): `<action application="earshot" data="<verb> …"/>`
- **API** (fs_cli / ESL, explicit uuid **first**): `earshot <uuid> <verb> …`

## Verbs

### `start <url> [key=value …]`
Begin streaming the channel's audio to `url` (`ws://` or `wss://`, at most 2000 bytes; a longer
URL is refused with an error, never shortened).

| Option | Values | Default | Notes |
|---|---|---|---|
| `id` | `<name>` | *(default stream)* | fan-out: name this stream so many can run on one channel |
| `proto` | `native` `twilio` `openai` `deepgram` `vapi` `elevenlabs` `gemini` `pipecat` `assemblyai` `cartesia` | `native` | wire adapter (see [Protocol adapters](#protocol-adapters)) |
| `codec` | `pcmu` `pcma` `l16` `opus` | `pcmu` | g711 = 8-bit telephony (½ the bytes); some protos pin the codec; `opus` is `proto=native` only (see [Opus](#opus)) |
| `rate` | `8000` `16000` `24000` | `8000` | wire rate; resampled to/from the channel rate (`opus`: 8000, 12000, 16000, 24000 or 48000) |
| `opus_bitrate` | `6000`…`128000` | chosen by libopus for the rate | `codec=opus`: bits per second for the caller's audio |
| `opus_frame` | `20` `40` `60` | `20` | `codec=opus`: ms of caller audio per packet; longer = fewer headers on the wire, that much more delay |
| `dir` | `in` `out` `both` | `both` | `in` = caller→agent only (read-only **fork**, no playback); `both` = bidirectional agent |
| `ready` | `firstframe` `connect` `manual` | `firstframe` | when playback opens (see [Ready gate](#ready-gate)) |
| `vad` | `on` | off | module-side VAD → `speech_started`/`speech_stopped` |
| `vad_barge` | `on` | off | back-compat alias for `interruptible=speech` |
| `interruptible` | `none` `dtmf` `speech` `any` | `none` (or `speech` if `vad_barge=on`) | what interrupts the agent's playback |
| `ignore_backchannel` | `on` | off | require *sustained* speech before a speech-barge (drops short "yeah/okay") |
| `sensitivity` | `low` `medium` `high` | — | preset for the sustained-speech gate (600 / 300 / 150 ms) |
| `barge_min_ms` | `<n>` | `0` | ms of sustained caller speech before a speech-barge (`0` = immediate) |
| `barge_fade_ms` | `<n>` | `0` | fade playback out over N ms instead of a hard cut |
| `vad_notify` | `on` | off | also send `{"type":"speech_started"}` to the agent |
| `vad_mode` / `vad_voice_ms` / `vad_silence_ms` | ints | `2` / `200` / `500` | VAD aggressiveness + endpointing budget |
| `dtmf` | `on` | off | capture caller DTMF → `earshot::dtmf` + forward to the agent |
| `mask` | `on` | off | start in a PCI masking window (mute audio + redact DTMF to the agent) |
| `commands` | `true` | false | **opt-in** control channel (agent can drive the call) |
| `metrics` | `<seconds>` | `0` | emit `earshot::metrics` every N seconds |
| `corr` | `auto` \| `<id>` | `auto` | correlation id; `auto` = SIP Call-ID |
| `auth` | `<token>` (no spaces) | — | `Authorization` header. A value **containing a space** (`Bearer <key>`, `Token <key>`) must be passed via the **`EARSHOT_AUTH`** channel variable instead — the option list is split on spaces, so `auth=Bearer …` would truncate to `Bearer` |
| `greeting` | `<file>` (no spaces) | — | welcome audio played into the channel the moment the [ready gate](#ready-gate) opens, ahead of the agent's first words (see [Welcome greeting](#welcome-greeting)). A path **with spaces** goes via the **`EARSHOT_GREETING`** channel variable |

Caller context (customer id, tier, call reason, …) is passed to the agent at connect via the **`EARSHOT_META`** channel variable — see [Caller context](#caller-context).

### `stop` · `pause` · `resume`
Tear down / suspend / resume the stream. `pause` freezes both directions: caller audio and DTMF
stop going to the agent, queued agent audio is held (not dropped) and barge-in is suspended until
`resume`, which also opens a `ready=manual` gate. FreeSWITCH's own audio (ringback, hold music)
keeps flowing while paused.
Channel hangup also tears down cleanly.

### `flush` — barge-in
Immediately drop queued agent audio (also driven by protocol clear signals and `vad_barge`).

### `send <text|json>`
Write a raw message to the agent socket.

### `mask on|off`
Toggle the PCI masking window on **every stream of the channel** (fan-out streams included);
operator control, and the agent can also toggle it via the control channel.

### `status` · `metrics`
Return per-stream JSON. `metrics` also fires an `earshot::metrics` event. Fields include
`proto`, `corr`, `id`, `tx/rx_frames`, `tx/rx_bytes`, `play_drops`, `commands`, `speech_starts`,
`talking`, `dtmf`, `masking`, `ws_connected`, `ws_reconnects`, `ws_queue_drops`, and the latency
KPIs `first_audio_ms`, `response_ms` / `response_ms_max`, `turns`, `response_max_at_ms`, `overlaps`,
`waiting_ms` ([The caller's wait](#the-callers-wait)), `ws_rtt_ms`.

**Targeting a fan-out stream:** every non-`start` verb accepts an `id=<name>` immediately after the
verb, e.g. `earshot <uuid> status id=transcribe`, `earshot <uuid> stop id=supervisor`.

## Control channel (`commands=true`)

The agent sends `{"type":"command","action":…}` over the same socket; Earshot maps each whitelisted
action to a thread-safe `uuid_*` API, audits it via `earshot::command`, and replies `command_result`.

```jsonc
{"type":"command","action":"transfer","to":"2000","id":"c1"}   // -> uuid_transfer
{"type":"command","action":"send_dtmf","digits":"1"}
{"type":"command","action":"mask","state":"on"}                // PCI masking
```
Actions: `transfer · hangup · send_dtmf · play · stop_play · record · setvar · hold · bridge · park · mask`.
Off by default; unknown/disabled → `{"ok":false,"error":…}`.

## Events (subclass `earshot::…`)

| Event | Key headers | Fires when |
|---|---|---|
| `earshot::connected` | `url`, `stream-id`, `proto` | the agent's WebSocket handshake completes for the first time |
| `earshot::reconnected` | `url`, `stream-id`, `proto` | a later connection completes, after the first was lost |
| `earshot::disconnected` | `reason`, `stream-id`, `proto` | a connection ended (closed by either side) |
| `earshot::error` | `reason`, `stream-id`, `proto` | a connection attempt failed (`connect timeout`, the library's reason), or `gave_up` once reconnecting stops (`reconnect_max=` / `reconnect_deadline=`; also sets `earshot_failed=true`) |
| `earshot::ready` | `corr` | playback gate opens (also sets `earshot_ready=true`) |
| `earshot::speech_started` / `earshot::speech_stopped` | `corr` | VAD turn boundaries (sets `earshot_talking`) |
| `earshot::turn` | `turn`, `response-ms`, `speech-ms`, `at-ms`, `corr`, `stream-id` | the agent answered the caller (needs `vad=on`): how long the caller waited, how long they had spoken, and where in the stream they stopped. See [The caller's wait](#the-callers-wait) |
| `earshot::dtmf` | `digit` or `masked` | caller DTMF (`masked=true`, digit redacted, during a mask window) |
| `earshot::transcript` | `text`, `final`, `corr`, `stream-id` | STT result (`proto=assemblyai`); `final=true` is an end-of-turn result, `false` a partial |
| `earshot::command` | `action`, `api`, `ok`, `result` | a control-channel command ran |
| `earshot::metrics` | counters + latency KPIs (`first-audio-ms`, `ws-rtt-ms`, …), `stream-id`, `proto`, `final` | periodic / on-close / on-demand. The counters are the stream's running totals; `final=true` marks the one sent as the stream closes, which every stream sends. `first-audio-ms` is 0 until the agent has sent audio, and at least 1 after |

All subclasses are reserved, so ESL subscribers receive them: `event plain CUSTOM earshot::metrics`.

## The caller's wait

With `vad=on` the module measures, for each time the caller stops talking, how long it was until
they heard the agent. It is measured where the agent's audio is put into the call, so it includes
the network, the agent's thinking and anything queued in between.

| Where | Field | Meaning |
|---|---|---|
| `earshot::turn`, as each turn completes | `response-ms` | this turn's wait |
| | `speech-ms`, `at-ms`, `turn` | how long the caller had spoken, where in the stream they stopped (ms from its start), the turn's number |
| `earshot::metrics` and `earshot <uuid> metrics` | `response-ms`, `response-ms-max`, `turns` | the last wait, the longest, how many were measured |
| | `response-max-at-ms` | where in the stream the longest wait was: go there in the recording |
| | `overlaps` | times the caller stopped while the agent was still talking |
| | `waiting-ms` | how long a caller with no answer yet has been waiting; on the `final` event, the wait they hung up on |

How a wait is counted:

- **From the caller's last sound**, not from the moment the detector reports the stop, which is
  `vad_silence_ms` later. (Releases before 0.4.3 counted from the report, so their figures were
  shorter by about that much.)
- **To the agent's first speech played** after the agent was quiet. Silence sent by the
  agent is not an answer, and neither is audio received but not yet played.
- **A background sound is not speech.** Some agents mix an ambience (an office, a call centre)
  under everything they send, so their audio never falls silent. The module tracks the level
  the agent's audio rests at between utterances and counts as speech only audio about 15 dB
  above it, once there has been 100 ms of it; the utterance then counts from its first loud
  frame. A background that begins before the agent has spoken is found within a few seconds.
  Two limits: a background resting above -40 dBFS is treated as the agent talking, and an
  agent whose voice is less than about 15 dB above its own background is not heard as
  speaking (its turns show as `waiting-ms`, not as waits).
- **An agent already talking when the caller stops** gives no wait to measure; that is an
  overlap. A caller who goes on talking before the agent answers cancels the earlier stop.

`vad=on` by itself only measures and raises events. It does not interrupt the agent
(`interruptible=`) or tell it anything (`vad_notify=`), so it is safe beside an agent that has
its own speech detection. The detector is tuned with `vad_mode`, `vad_voice_ms` and
`vad_silence_ms`. Not measured: read-only streams (`dir=in`) and file playback
(`EARSHOT_COMPAT_PLAYBACK=file`), where the module plays nothing.

## Opus

`codec=opus` sends the caller's audio as Opus and plays Opus from the agent, for links where
64 kbit/s per call each way is too much. It works with `proto=native`; the other adapters speak a
vendor's protocol, and those carry G.711 or PCM.

```
earshot <uuid> start wss://agent.example/ws codec=opus rate=16000 opus_bitrate=16000
```

- **Caller to agent:** each binary message is one Opus packet, mono, `opus_frame` ms long
  (20 by default), encoded from audio at `rate`.
- **Agent to caller:** each binary message is one Opus packet. It may be encoded at any Opus
  rate and any legal length (2.5 to 120 ms); an Opus decoder produces whatever rate it is asked
  for, so the agent does not have to match `rate`. A message that is not a valid packet is
  dropped.
- Text messages (`clear`, commands, DTMF) are unchanged.
- No loss protection and no silence suppression: a WebSocket loses nothing, and the agent's
  speech detection is given a steady stream.

What it saves, measured on the test rig with a steady tone as the caller (speech will differ):

| Caller audio | Audio bytes | With TCP, IP and WebSocket headers (about 60 bytes a message) |
|---|---|---|
| G.711, 20 ms messages | 64 kbit/s | about 88 kbit/s |
| Opus, `rate=16000 opus_bitrate=16000` | 15.7 kbit/s | about 40 kbit/s |
| Opus, `rate=8000`, default bitrate | 8.7 kbit/s | about 33 kbit/s |
| Opus, `rate=8000 opus_frame=60` | 7.2 kbit/s | about 15 kbit/s |

The middle column is measured; the right-hand one adds the headers by arithmetic, and TLS adds a
little more. At 20 ms the headers outweigh the Opus itself, which is what `opus_frame=60` is for,
at the price of 40 ms more delay towards the agent.

What it costs: encoding one call at 16 kHz took 0.29% of one core and decoding 0.02%, in the unit
test on the development machine. G.711 costs almost nothing, so do not turn Opus on where the
agent sits next to FreeSWITCH.

On a call that is 8 kHz end to end (most telephone calls), a higher `rate` saves nothing and adds
no quality: there is nothing above 4 kHz to carry. `rate=16000` or more is for wideband call legs.

The module must have been built with libopus (`libopus-dev` at build time; the release packages
are). A build without it refuses `codec=opus` with an error that says so, as does `codec=opus`
with another `proto=` or a rate Opus does not have.

## Prometheus exporter

`tools/earshot_exporter.py` turns those events into a `/metrics` page. It is one file, standard
library only, and it only listens: it sends FreeSWITCH no command, so it cannot slow a call, and
calls do not depend on it.

```bash
EARSHOT_ESL_PASSWORD=... tools/earshot_exporter.py --listen 127.0.0.1:9755
# or: --esl-password-file /etc/earshot/esl-password   --esl-host 127.0.0.1 --esl-port 8021
```

Every stream is counted when it closes, with no option set. Add `metrics=<seconds>` to a stream's
start options and its counters also move while the call is up.

| Metric | What it is |
|---|---|
| `earshot_streams_open` | streams with an agent connection made and not yet closed |
| `earshot_connections_total`, `earshot_reconnections_total`, `earshot_disconnections_total` | agent connections made, re-made, ended |
| `earshot_connection_errors_total{reason}` | failed attempts (`connect_timeout`, `other`) and streams that gave up (`gave_up`) |
| `earshot_streams_closed_total` | streams that ended |
| `earshot_caller_audio_frames_total`, `…_bytes_total` | caller audio sent to agents |
| `earshot_agent_audio_frames_total`, `…_bytes_total` | audio received from agents |
| `earshot_playback_dropped_total` | agent audio dropped because the playback buffer was full |
| `earshot_send_queue_dropped_total` | messages to agents dropped because the agent or the network was too slow |
| `earshot_barge_ins_total`, `earshot_turns_total`, `earshot_commands_total`, `earshot_dtmf_total`, `earshot_stream_reconnects_total` | what the names say |
| `earshot_first_audio_seconds` (histogram) | stream start to the agent's first audio |
| `earshot_response_seconds_max` (histogram) | the slowest agent response of each stream (needs `vad=on`) |
| `earshot_stream_duration_seconds`, `earshot_agent_rtt_seconds` (histograms) | stream length; WebSocket ping round trip to the agent |
| `earshot_exporter_connected` | 1 while the exporter is connected to FreeSWITCH |

The only labels are `proto` (the adapter) and `reason`. No call, caller, URL or customer becomes a
label, so the page is the same size whatever the traffic (about 700 series, all present at zero
from the start, so a `rate()` is never empty).

```yaml
# the three alerts worth having first
- alert: EarshotAgentSlowToSpeak
  expr: histogram_quantile(0.95, sum by (le, proto) (rate(earshot_first_audio_seconds_bucket[10m]))) > 2
- alert: EarshotAgentUnreachable
  expr: sum by (proto) (rate(earshot_connection_errors_total[5m])) > 0.1
- alert: EarshotDroppingAudio
  expr: sum(rate(earshot_send_queue_dropped_total[5m])) + sum(rate(earshot_playback_dropped_total[5m])) > 0
```

## Ready gate

Playback into the channel is held until media is confirmed flowing, so an agent's first words never
land in silence. `ready=firstframe` (default) opens on the agent's first audio frame; `ready=connect`
on the WS handshake; `ready=manual` waits for `earshot <uuid> resume`. Opening fires `earshot::ready`
and sets the `earshot_ready` channel variable.

## Welcome greeting

`greeting=<file>` (or the `EARSHOT_GREETING` channel variable for paths with spaces) plays an audio
file to the caller **the instant the ready gate opens**, ahead of the agent's first words — a
module-owned prompt that never lands in silence and needs no round-trip to the model. The file is
loaded once at `start` and resampled to the channel rate (any format FreeSWITCH can open; bounded to
15 s). It is emitted into the playout *before* any agent audio — whichever thread opens the gate
emits it first — so it leads in **every** `ready` mode (`firstframe`, `connect`, `manual`), with the
agent's reply queued behind it. Use `ready=connect` when you want the greeting to play as soon as the
socket connects rather than waiting on the agent's first frame. Barge-in (`flush` / `vad_barge`) cuts
it like any other playout. Read-only forks (`dir=in`) never play back and ignore it.

For a **dynamic** greeting, prefer the agent's own (e.g. Deepgram's `greeting` in
`EARSHOT_SESSION_CONFIG`) or pre-render the text to a file — `greeting=` is a fixed audio prompt, not
TTS.

## Caller context

Set the **`EARSHOT_META`** channel variable to pass per-call context to the agent at setup — a
customer id, account tier, call reason, campaign, anything. Earshot sends it verbatim as the
**`X-Earshot-Meta`** header on the WebSocket handshake (alongside `X-Call-ID` / `X-Channel-UUID` /
`X-Correlation-ID`), so it's readable by any agent framework at connect, regardless of `proto`.
Keep it compact and single-line (it's an HTTP header) — JSON is the natural shape:

```xml
<action application="set" data="EARSHOT_META={&quot;customer_id&quot;:&quot;C-8842&quot;,&quot;tier&quot;:&quot;gold&quot;,&quot;reason&quot;:&quot;billing&quot;}"/>
```

This is transport-level context for the handshake; proto-specific in-band session config (voices,
models, prompts) still goes through `EARSHOT_SESSION_CONFIG`.

## Protocol adapters

`proto=` selects how audio + control map onto the wire, so an existing agent works unchanged.
Full framing details in [FEATURES.md](../FEATURES.md#2-protocol-adapters--); in brief:

- **`native`** — raw binary frames + `{"type":"playAudio"|"clear"}` JSON control.
- **`twilio`** — Twilio Media Streams (`connected`/`start`/`media`/`mark`, base64 µ-law, mark echo).
- **`openai`** — OpenAI Realtime (`session.update`, `input_audio_buffer.append`, `response.output_audio.delta`; `realtime` subprotocol, auth via `EARSHOT_AUTH`).
- **`deepgram`** — Deepgram Voice Agent (`Settings`, raw binary audio, `UserStartedSpeaking`); a `KeepAlive` every
  8 seconds while the stream is paused or masked, so the session survives it).
- **`vapi`** — Vapi WebSocket transport (raw binary audio, `speech-update`/`user-interrupted` control). The
  operator does a REST `POST /call` with `transport.provider="vapi.websocket"` and passes the returned
  per-call `websocketCallUrl` as the `start` url; match `codec=`/`rate=` to the call's `audioFormat`
  (e.g. `codec=l16 rate=16000` ↔ `pcm_s16le`/16000, or `codec=pcmu rate=8000` ↔ `mulaw`/8000).
- **`elevenlabs`** — ElevenLabs Conversational AI (`user_audio_chunk` / `{type:audio}`, auto `ping`→`pong`).
  The audio formats are settings of the agent at ElevenLabs. Its output is played in whatever
  format it announces (`pcm_<rate>` or `ulaw_8000`); start the stream with the `codec=` and `rate=`
  that match its **input** format (`codec=pcmu rate=8000` for `ulaw_8000`, `codec=l16 rate=16000`
  for `pcm_16000`), or the log will say the agent cannot understand the caller.
- **`gemini`** — Gemini Live (`setup`, then `realtimeInput.audio` at 16 kHz once the server sends
  `setupComplete`; `serverContent` at 24 kHz back; resampled). The default model is
  `models/gemini-3.8-live`; name your own in `EARSHOT_SESSION_CONFIG`.
- **`pipecat`** — Pipecat protobuf `Frame{ audio: AudioRawFrame }` (binary L16).
- **`assemblyai`** — AssemblyAI Universal-Streaming **STT** (`wss://streaming.assemblyai.com/v3/ws?sample_rate=…`).
  Transcription only: PCM16 audio out (`codec=l16`, coalesced to ≥50 ms chunks), `transcript` JSON in →
  [`earshot::transcript`](#events-subclass-earshot) events. Use `dir=in` as a read-only fork; auth is the
  raw API key in the `Authorization` header via `EARSHOT_AUTH`. No audio comes back (no playback).
- **`cartesia`** — Cartesia ink-whisper **STT** (`wss://api.cartesia.ai/stt/websocket?model=ink-whisper&…`).
  Transcription only: PCM16 audio out (`codec=l16`, ~100 ms chunks), `{"type":"transcript",…}` in →
  [`earshot::transcript`](#events-subclass-earshot). Use `dir=in`. The raw API key rides the URL as
  `access_token=` (with `encoding=pcm_s16le`, `sample_rate=`, `cartesia_version=`) — no auth header needed.

For `openai`/`deepgram`/`gemini`/`elevenlabs`, provide the full session config (voice/model/keys) via
the `EARSHOT_SESSION_CONFIG` channel variable; otherwise Earshot sends an audio-format default. For
`vapi` the assistant/voice/model are set in the `POST /call` body, not over the socket.

## Channel variables

`EARSHOT_AUTH` and `EARSHOT_SESSION_CONFIG` usually hold API keys, and FreeSWITCH copies every
channel variable into the call's events and its CDR. Each `start` therefore takes them off the
channel once it has read them: set them immediately before the `start` they are for, once per
stream.

| Variable | Purpose |
|---|---|
| `EARSHOT_AUTH` | `Authorization` header value, spaces allowed (`Bearer <key>`). **Removed from the channel by the `start` that reads it** |
| `EARSHOT_SESSION_CONFIG` | verbatim first message for openai/deepgram/gemini/elevenlabs. **Removed from the channel by the `start` that reads it** |
| `EARSHOT_KEEP_CREDENTIAL_VARS` | `true` leaves the two variables above on the channel after `start` (they then appear in every event and in the CDR) |
| `EARSHOT_META` | opaque caller context → `X-Earshot-Meta` handshake header (see [Caller context](#caller-context)) |
| `EARSHOT_GREETING` | welcome-audio file path (alternative to `greeting=` for paths with spaces) |
| `EARSHOT_NO_RECONNECT` | disable auto-reconnect (default: reconnect with jittered backoff; with `EARSHOT_COMPAT_PLAYBACK=file` the default is no reconnect, and `false` here turns it on) |
| `EARSHOT_CONNECT_TIMEOUT` | seconds one connection attempt may take before it is abandoned (default 20, range 1 to 120); the `connect_timeout=` start option wins |
| `EARSHOT_LIVENESS` | seconds a connected agent may send nothing, not even a pong, before it is dropped (default 20, minimum 2; `off` disables); the `liveness=` start option wins |
| `EARSHOT_PING` | seconds between WebSocket pings (default 5, minimum 1, at most half of the liveness window); the `ping=` start option wins |
| `EARSHOT_RECONNECT_MAX` | failed attempts in a row after which the stream stops reconnecting (default: no limit); the `reconnect_max=` start option wins |
| `EARSHOT_RECONNECT_DEADLINE` | seconds the stream may stay down before it stops reconnecting (default: no limit); the `reconnect_deadline=` start option wins |
| `EARSHOT_TLS_NO_HOSTNAME_CHECK` | skip wss cert/hostname checks (dev only) |
| `earshot_ready` / `earshot_talking` / `earshot_masking` | **set by** Earshot for dialplan logic |

## Box-level TLS (environment)

Mutual TLS and custom-CA verification are configured **per box** (not per stream), via process
environment variables read once at module load and applied to every agent connection:

| Env var | Purpose |
|---|---|
| `EARSHOT_TLS_CLIENT_CERT` | PEM client certificate to present (enables mTLS) |
| `EARSHOT_TLS_CLIENT_KEY` | matching private key (unencrypted PEM) |
| `EARSHOT_TLS_CA` | verify the agent against this private CA **instead of** the system trust store — applies to **every** connection on the box, so public-CA endpoints (OpenAI, Deepgram) will fail; set only when all agents chain to this CA |

One client identity per box — libwebsockets binds client TLS material at the shared-context level, so
distinct per-stream certificates are not supported.

## Compatibility

`uuid_audio_stream` / `audio_stream` accept mod_audio_stream's positional syntax
(`start <url> <mix> <rate>`) and run existing dialplans unchanged — registered only when those names
are free (won't collide with a loaded `mod_audio_stream`). See [FEATURES.md](../FEATURES.md).

What the dialect covers: caller audio as binary L16 at the requested rate, the metadata argument
as the first text message, `streamAudio` (raw L16) from the agent, `send_text`, `pause`, `resume`,
`stop`, and the `mod_audio_stream::connect`, `::json`, `::disconnect` and `::error` events.

| mod_audio_stream variable | Here |
|---|---|
| `STREAM_EXTRA_HEADERS` | the `Authorization` header is sent; other headers are not (use `EARSHOT_META` for caller context) |
| `STREAM_HEART_BEAT` | seconds between WebSocket pings; the connection is dropped after three intervals without an answer |
| *(none: earshot's own)* `EARSHOT_COMPAT_OPTIONS` | earshot start options for a stream started in this dialect, which has no place for them: `EARSHOT_COMPAT_OPTIONS=vad=on metrics=10` turns on [the caller's wait](#the-callers-wait) for an existing `uuid_audio_stream` controller. `proto=`, `codec=`, `rate=` and `id=` are the dialect's and are ignored here |
| `STREAM_BUFFER_SIZE` and the `STREAM_TLS_*` set | not read: frames are 20 ms; TLS is set per box ([Box-level TLS](#box-level-tls-environment)) |

### Who plays the agent's audio

By default **the module plays `streamAudio` itself**, straight into the call. Nothing else is needed,
and a barge-in is `{"control":{"command":"clear"}}` from the agent or `uuid_audio_stream <uuid> clear_playback`.

The community mod_audio_stream does not play anything: it writes each block to
`<temp_dir>/<uuid>_<n>.tmp.<ext>` and raises `mod_audio_stream::play` with
`{"audioDataType":..,"sampleRate":..,"file":..}` as the event body, and an application plays the
file over the event socket. Software written for that, such as
[pipecat-freeswitch](https://github.com/marujofln/pipecat-freeswitch), needs the same behaviour. Set

```xml
<action application="set" data="EARSHOT_COMPAT_PLAYBACK=file"/>
```

before `uuid_audio_stream ... start` (or the global variable of that name, for the whole box) and the
module does exactly that: file names, numbering from 0, event body, `raw` as `.r8`/`.r16`/`.r24`/`.r32`/`.r48`,
`wav`/`mp3`/`ogg` written as sent, files removed when the stream ends. In this mode the module plays
nothing and `clear_playback` has nothing to clear: playback and barge-in belong to whoever plays the files.
A connection that is lost is not reopened either, as with that module (`mod_audio_stream::disconnect`
or `::error` says so): software written for it takes each connection for a new call, and would greet the
caller again. `EARSHOT_NO_RECONNECT=false` turns reconnecting back on.

Checked against pipecat-freeswitch 0.3.0 itself (its own test bot, on Pipecat 1.17, in
`test/live/pipecat_freeswitch.sh`): the bot's speech is heard in full and the hang-up follows it, an
interruption stops playback, and keys pressed by the caller reach the pipeline. Two things that come with
file playback and are not this module's to change: FreeSWITCH discards a little of the caller's audio every
time a `playback` starts, so with the package's fixed 40 ms blocks only about a quarter of what the caller
says while the bot is speaking reaches the pipeline (about 80% with the package's `lookahead()` processor,
which the package recommends); and without the variable the package does not work: it waits 30 s for files
that never come before it hangs up, and its interruption stops nothing.
