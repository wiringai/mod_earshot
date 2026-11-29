# Live test rig

Real calls through `mod_earshot` on a real FreeSWITCH, with no carrier, no agent keys
and no SignalWire token. One command:

```
test/live/run.sh              # every scenario, about 12 minutes
test/live/run.sh basic twilio # only these
test/live/run.sh --list
test/live/run.sh --asan       # the module built with AddressSanitizer
```

It needs Docker. The first run pulls a 2 GB FreeSWITCH image.

## How it works

One container runs FreeSWITCH 1.10 and the test. FreeSWITCH calls itself over SIP:
the calling leg plays a 300 Hz tone (the caller), the called leg is parked and carries
the stream. `live_test.py` is the agent (a WebSocket server), the operator (the event
socket) and the judge. The agent answers with a 440 Hz tone, and the calling leg is
recorded, so both directions are checked by frequency and not by "packets flowed".

The module is built in the container from this checkout, against the distribution's
libwebsockets (4.1.6 on Debian 12).

## What it covers

| Scenario | What it proves |
|---|---|
| `basic` | Audio both ways, handshake headers, the events, DTMF, `send`, and a `stop` the agent sees as close code 1000 |
| `hangup` | Either party hanging up closes the stream with 1000 and fires a final metrics event |
| `stop_mid_playback` | A stop with 18 s of agent audio queued returns at once and the caller stops hearing it |
| `commands` | Each allow-list refusal, each grant, `ok:false` when FreeSWITCH fails a command, where a relative recording lands |
| `unreachable` | No false `connected`, `reconnect_max=`, `reconnect_deadline=`, `connect_timeout=`, `earshot_failed` in a dialplan |
| `reconnect` | The agent drops the connection; the stream returns, says `reconnected`, and carries no backlog |
| `liveness` | A silent agent is dropped after `liveness=`; one that only answers pings is kept |
| `twilio` | `connected`, `start`, `media`, then `stop` as the last message before the close |
| `adapters` | ElevenLabs audio in the format the agent announces, Gemini's wait for `setupComplete`, Deepgram's KeepAlive through a pause, Twilio's message numbering |
| `compat` | The mod_audio_stream dialect both ways: played by the module, or written to files and announced with `mod_audio_stream::play` as the community module does, then played over the event socket |
| `app` | The dialplan application, not only the API |
| `pause_fanout` | `pause` and `resume`, and two streams on one call |
| `verb_race` | 60 rounds of operator commands and caller digits racing a stop or a hangup |
| `agent_race` | 30 rounds of an agent flooding commands into a stop or a hangup |
| `churn` | 150 short calls ten at a time: memory against the same calls without a stream, threads, close codes |
| `unload` | Unloading the module with a stream up does not take FreeSWITCH down |

After every scenario the rig checks that FreeSWITCH is still the same process and no
channel is left.

## A known artefact of the rig

The calling leg's recording has one 40 ms hole in about half of all calls. It is there when
FreeSWITCH plays a tone of its own with no stream at all (45 of 80 control calls), so it
belongs to the call FreeSWITCH places to itself in a container, not to the module. The audio
checks therefore measure the tone with one such hole allowed. With the module playing, the
agent on time and every block received, the same hole showed in 5 of 80 calls.

## The real pipecat-freeswitch package

```
test/live/pipecat_freeswitch.sh
```

Not part of `run.sh`, because it downloads and runs third-party code (in a container): the
[pipecat-freeswitch](https://github.com/marujofln/pipecat-freeswitch) package at a pinned commit, and
Pipecat from PyPI. It starts that package's own test bot (a real Pipecat pipeline with its
`FreeSWITCHFrameSerializer`, no AI services) next to the rig and places calls to it through the module
with `EARSHOT_COMPAT_PLAYBACK=file`: the bot speaks and hangs up, is interrupted, listens, and receives
keys. A last scenario leaves the variable out and measures what then goes wrong. About four minutes.
`PCFS_REPO=<checkout>` uses a copy you already have, `PCFS_REF=<commit>` another version.

## What it does not cover

- TLS (`wss://`) and client certificates: see `test/mtls`.
- Real vendor endpoints. The agent here is a stand-in that speaks each dialect as the vendor documents it;
  it proves the module's side, not that the vendor still behaves as documented.
- Load. Ten calls at a time is a race test, not a capacity figure.
- Other FreeSWITCH or libwebsockets versions than the image's.
