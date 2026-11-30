# What has been tested, and how to run it yourself

A module that sits in the media path of every call should not be taken on trust. This page lists
what is tested, what the results were, and the command that repeats each one. Everything here runs
with Docker and nothing else: no carrier, no vendor keys, no SignalWire token.

| Question | Test | Result |
|---|---|---|
| Does it work on a real call? | `test/live/run.sh`: 20 scenarios of real calls on a real FreeSWITCH | 320 of 320 checks pass |
| Can a broken or hostile agent crash FreeSWITCH? | `test/live/run.sh hostile`, and the `fuzz` unit test under sanitizers | no: see below |
| What does it cost per call? | `test/live/load.sh` | about 0.2 to 0.35 MB of memory and no thread; 300 streaming calls at once with no audio lost |
| Does it leak or corrupt memory? | `test/live/run.sh --asan`; the unit suite with AddressSanitizer and UBSan | no errors; see below for the one known leak, which is libwebsockets' |
| Are the latency figures right? | `test/live/run.sh turns`: an agent that answers after known delays | yes, to within a few tens of ms: see below |
| Can I watch it in production? | `tools/earshot_exporter.py`, checked by `test/live/run.sh exporter` | [Prometheus exporter](API.md#prometheus-exporter) |

## A hostile or broken agent

The agent is the one party the module takes arbitrary bytes from. Two tests send it bad ones.

**On a live call** (`test/live/run.sh hostile`): for each of the ten adapters, twice over, an agent
sends 400 damaged versions of that vendor family's real messages and random noise, then:

- a 1 MB text message that is not JSON, 1 MB of JSON nested 100,000 deep, 1 MB of nested arrays
- a 5 MB text message and a 5 MB binary one (the limit is 4 MB: they are dropped unread)
- three minutes of audio in a single message, and ten minutes of audio sent in one burst
- sample rates of 0, -1 and 4 billion
- 20,000 two-byte binary frames at once
- 5,000 `hangup` commands at once on a stream where commands are not enabled

After each attack FreeSWITCH is the same process, the call is still up, the stream is still
connected and still sending the caller's audio, and it stops cleanly. After all of them an ordinary
agent on the same call is heard in full. Result: 103 of 103 checks, 520,260 hostile messages, and no AddressSanitizer report when the module is built with it. Memory rose in the first round and
levelled off in the second (+94 MB, then +15 MB), which is the allocator reaching its working size: each
connection may hold a 4 MB receive buffer and a few seconds of queued audio.

**In the unit suite** (`ctest -R fuzz`, built with `-DEARSHOT_SANITIZE=ON`): every adapter is fed
damaged messages from a fixed, reproducible sequence (cut short, bits flipped, numbers pushed to
their limits, pieces repeated, noise spliced in, control characters, deep nesting), as text and as
binary, with reconnects in between; the protobuf reader and the command-argument guards are fed
directly. Under AddressSanitizer and UndefinedBehaviorSanitizer one byte read or written out of
bounds stops the test. CI runs 300,000 messages per adapter on every push; the last run here was 3.3 million messages, clean.

What a hostile agent *can* do is what you allow it: with `commands=true` it may transfer or hang up
the call, which is the feature. Grant actions one by one (`commands=transfer,hangup`) and see
[SECURITY.md](../SECURITY.md) for the argument rules.

## Cost per call

`test/live/load.sh` places N calls twice on the same FreeSWITCH: once plain, once with a stream on
every call whose agent talks the whole time, so the module is sending the caller's audio and
playing the agent's on every call at once. The difference between the two runs is the module.

| Calls at once | FreeSWITCH CPU without / with (one core = 100%) | Memory without / with | Memory added per call | Threads without / with | Frames per second per call (lowest) | Longest gap between frames | Agent heard on recorded calls | Audio dropped |
|---|---|---|---|---|---|---|---|---|
| 50 | 30% / 51% | 262 / 279 MB | 349 KB | 132 / 135 | 50.0 | 49 ms | 99% | 0 |
| 100 | 44% / 34% | 314 / 338 MB | 243 KB | 232 / 235 | 50.0 | 46 ms | 99% | 0 |
| 200 | 22% / 51% | 411 / 453 MB | 212 KB | 432 / 435 | 50.0 | 63 ms | 100% | 0 |
| 300 | 33% / 87% | 519 / 577 MB | 199 KB | 632 / 635 | 50.0 | 89 ms | 99% | 0 |

Each run was measured for 60 seconds with every call up. Frames are 20 ms, so 50 a second is all of them.

How to read it:

- **Audio stayed whole at every level.** Every call delivered 50 frames a second to its agent, no
  message was dropped from a send queue, nothing was dropped from a playback buffer, no stream
  reconnected, and on the recorded calls the agent was heard for the whole call.
- **The module adds no thread per call.** FreeSWITCH's own thread count grows by two per call (its
  two legs) and is the same with streams as without, give or take three. The module's transport
  threads are started once, when it loads.
- **CPU and memory per call are small next to the call itself.** Memory grew by about 0.2 to 0.35 MB per streaming call. With 300 calls streaming (600 call legs) FreeSWITCH as a whole used 87% of one core. The CPU column is given as measured and no per-call figure is drawn from it: the plain run at 100 calls read higher than the streaming one, three times in a row.
- **This is a comparison, not a capacity figure.** FreeSWITCH, the agents and the test all ran in
  one container on a laptop (10 CPUs given to Docker on an Apple-silicon Mac), each call is two legs because FreeSWITCH calls itself,
  and the CPU readings of a virtual machine move by several points between identical runs. Run it
  on the hardware you will use: `test/live/load.sh 200 400`.

## The caller's wait

`test/live/run.sh turns`: the caller speaks in bursts, and the agent answers each one a set time
after it hears the burst end, sending silence in between. The module's figure for each turn is
compared with what the agent did.

| The agent answered after | The module measured |
|---|---|
| 700 ms | 760 ms |
| 1,800 ms | 1,840 ms |
| 300 ms | 320 ms |

The difference is the path the audio takes each way. The third turn is answered faster than the
speech detector reports the caller's stop (500 ms), and is still measured. The same scenario
checks that a fourth burst the agent never answers shows as a caller left waiting, that an agent
talking over the caller is counted as an overlap and not as a turn, and that nothing is reported
when the detector is off, and that an agent with a noise under everything it sends (and
louder bursts in the noise) is measured the same: 700 and 1,800 ms came out as 721 and 1,799 ms,
with no overlap counted. The caller here is a tone, detected by energy; how well the detector
finds the end of real speech on a noisy line is not what this measures.

## Memory safety

- The unit suite (14 tests) passes when built with AddressSanitizer and UndefinedBehaviorSanitizer,
  on every push.
- `test/live/run.sh --asan` builds the module itself with AddressSanitizer and runs the live
  scenarios through it. Result: no AddressSanitizer report over all 20 scenarios.
- One leak is known and suppressed in the sanitizer job (`test/support/lsan.supp`): when the
  transport shuts down, libwebsockets 4.x frees the client TLS context of only one of its
  per-core contexts. It is about 10 KB per core, once, when the module is unloaded, and it
  reproduces with nothing but start-up followed by shutdown.

## Other software

- **pipecat-freeswitch**: that package's own test bot runs against the module in
  `test/live/pipecat_freeswitch.sh` (speech, hang-up, interruption, keys).
- **Vendors**: the adapters are checked against the vendors' published message references in the
  `adapters` unit test and the rig's `adapters` scenario, with a stand-in agent.

## What is not proven here

- **Real vendor endpoints.** Nothing on this page talks to OpenAI, Gemini, ElevenLabs, Deepgram or
  Twilio. The stand-ins prove the module's side of each protocol as documented, not that a vendor
  still behaves as documented.
- **TLS under load.** The load test uses `ws://` on loopback. `wss://` adds encryption cost per
  frame and is not measured here; `test/mtls` checks that it works, not what it costs.
- **Other FreeSWITCH versions.** The rig is FreeSWITCH 1.10.10 with libwebsockets 4.1.6. The module
  is also built in CI against the FreeSWITCH packages for Debian 12 and 13, but the live scenarios
  are not run there.
- **Days of uptime.** The longest single run here is minutes. The `churn` scenario (150 calls) and
  the second round of `hostile` look for growth, and find none, but they are not a soak test.
