# When to use Earshot, and when not to

Two years ago, putting an AI agent on a phone call meant running a media server and streaming
audio out of it. That is no longer the only way. Several agent stacks now take the call
themselves, over SIP, with no media server in between. If you are starting from nothing, one of
those may be the shorter road, and this page says so.

Earshot is for the other case: **a FreeSWITCH already owns the call, and should keep owning it.**

Facts about other products on this page were checked in November 2026 against the sources linked
at the bottom. They change; check them again before you decide.

## The short answer

| Your situation | Use |
|---|---|
| New build, no FreeSWITCH, the agent is OpenAI's realtime voice model | Point your SIP trunk at OpenAI. You do not need Earshot. |
| New build, no FreeSWITCH, the agent is a Pipecat pipeline | Pipecat's own SIP transport (1.17 and later), or a hosted transport. You do not need Earshot. |
| You want someone else to run the telephony | A hosted agent platform that takes a SIP trunk (ElevenLabs, Vapi, LiveKit Cloud). You do not need Earshot. |
| Calls already run through your FreeSWITCH: IVR, queues, human agents, recording, your carriers | **Earshot.** The agent joins the call you already have. |
| The call needs more than one listener, card-number masking, or a way out when the agent fails | **Earshot**, on a FreeSWITCH. |
| The agent runs somewhere that only accepts HTTP and WebSocket traffic | **Earshot**, on a FreeSWITCH. |

## The two shapes

```
Direct SIP                         FreeSWITCH owns the call

caller                             caller
  │ SIP + RTP                        │ SIP + RTP
carrier                            carrier
  │ SIP + RTP                        │ SIP + RTP
agent stack                        FreeSWITCH ── IVR, queue, recording, transfer, humans
(the call ends here)                 │ one WebSocket (mod_earshot)
                                   agent
                                   (a guest on the call)
```

On the left the agent stack *is* the far end of the call. On the right the agent is a guest on a
call that exists before it joins and can go on after it leaves.

## What direct SIP gives you

It is one moving part fewer, and that matters. There is no media server to install, patch, size
and watch.

**OpenAI.** You point a SIP trunk at a per-project address
(`sip:<project>@sip.api.openai.com;transport=tls`). OpenAI sends your application a webhook for
each incoming call; the application accepts or rejects it, then steers the session over a
WebSocket. Signalling must be TLS and audio must be SRTP. Keypad digits arrive as events.
Transfer is a SIP REFER sent back to your trunk provider, and in OpenAI's words "your provider
handles the remaining transfer flow." A connected call is limited to two hours. OpenAI can place
outbound calls through your trunk as well.

**Pipecat.** From 1.17, `SIPTransport` makes the pipeline itself a SIP endpoint. It registers to
a SIP server or works against a trunk, answers and places calls, and handles DTMF, hold and
REFER transfers. It handles one call per transport instance. Its own documentation notes two
things worth knowing before you choose it:

- its transfers "need a peer that processes REFER — a SIP PBX or registrar (FreeSWITCH, Asterisk,
  Kamailio), not a carrier PSTN trunk";
- without a registration, inbound calls only work when the carrier can reach the bot's own
  listening address, "which requires a stable, reachable address."

**Hosted platforms.** ElevenLabs, Vapi and LiveKit each accept a SIP trunk and run the media
for you.

If one of these fits and you have no FreeSWITCH, use it. Adding a FreeSWITCH only to run Earshot
is more to operate, for no gain.

## What you give up when the agent stack is the far end of the call

None of these are faults in those products. They follow from where the call ends.

- **The call cannot outlive the agent.** If the agent's process, region or vendor fails, the far
  end of the call is gone. On FreeSWITCH the call stays up: with `reconnect_deadline=` set, the
  module gives up after that long, sets `earshot_failed=true` and raises an event, and your
  dialplan or application can move the caller to a queue or a person.
- **Transfer depends on your carrier.** A REFER asks the other side to move the call, and not
  every carrier trunk accepts one. On FreeSWITCH a transfer is a local bridge: the
  agent sends `transfer` on the control channel and FreeSWITCH does the rest, with the caller ID
  and headers you choose.
- **One listener.** The audio goes to the agent and nowhere else. On FreeSWITCH one call can
  feed the agent, a live transcriber and a supervisor at once
  ([fan-out](../FEATURES.md#13-multi-stream-fan-out--)).
- **No place to mask.** When the caller reads out a card number, something in front of the agent
  has to stop the audio and the digits. Earshot's
  [masking window](../FEATURES.md#8-dtmf-capture--pci-masking--) does that for every stream on
  the call, while FreeSWITCH still collects the digits.
- **Recording is the agent stack's, if it has one.** FreeSWITCH records the whole call in one
  place, both sides, before, during and after the agent, whichever vendor is on the other end.
- **The agent must be reachable over SIP and RTP.** That means UDP ports and an address the
  carrier can reach, or a vendor that provides them. Many places an agent would otherwise run
  well (serverless containers, an ordinary HTTPS load balancer) carry only HTTP and WebSocket
  traffic. With Earshot the agent is a WebSocket server and nothing else; SIP, RTP, NAT and
  codecs stay on FreeSWITCH, where you already solved them.
- **One vendor per trunk.** Earshot's adapters put OpenAI, Gemini, ElevenLabs, Deepgram, Vapi,
  Pipecat or your own server behind the same dialplan line. Changing vendor, or sending one call
  in ten to another, is a change to `proto=` and the URL.
- **No measurement from the caller's side.** Earshot reports
  [time to first audio, response time per turn, drops and reconnects](MODULE-VS-AGENT.md) as
  FreeSWITCH saw them, which is what the caller heard.

## When not to use Earshot

- **You have no FreeSWITCH and no other reason to run one.** See above.
- **You need wideband audio from a vendor's own protocol.** Earshot carries Opus only to an
  agent that speaks its native protocol ([`codec=opus`](API.md#opus)); the vendor adapters carry
  G.711 or 16-bit PCM, as those vendors' WebSocket protocols do.
- **The link between FreeSWITCH and the agent loses packets.** A WebSocket is TCP: one lost
  packet holds up the audio behind it. Keep the agent close to FreeSWITCH (same region, private
  network). Across a poor link, RTP to a SIP endpoint copes better.
- **You want an agent framework, a speech engine or an IVR builder.** Earshot is none of them.
  It carries audio and call control between FreeSWITCH and whichever of those you choose.
- **You want a vendor to call when it breaks.** Earshot is MIT-licensed software you run.
  [Paid help exists](../README.md#support-and-services), but nobody runs it for you.

## Using both

The two shapes combine. A FreeSWITCH can bridge a call to OpenAI's SIP address like any other
SIP destination, and a Pipecat bot using `SIPTransport` can register to a FreeSWITCH as an
extension; that is the PBX its transfer notes ask for. FreeSWITCH then still owns the call,
records it and transfers it. Neither arrangement is tested in this repository.

What Earshot adds over bridging is the part that lives between the call and the agent: the
masking window, several streams on one call, the agent's control channel with each action
allowed one by one, barge-in handled in the media path, a fallback when the agent is gone, and
latency measured at the edge. If you need none of those, a plain bridge is simpler.

## If you are comparing FreeSWITCH modules

That is a different question. What Earshot does is in [WHY.md](../WHY.md) and the README, which
also says how it relates to `mod_audio_stream`. For Pipecat users already on FreeSWITCH, the two ways to connect are compared
in [FEATURES.md](../FEATURES.md#12-mod_audio_stream-compatibility--).

## Sources

- OpenAI, [Realtime API with SIP](https://developers.openai.com/api/docs/guides/realtime-sip):
  SIP address, TLS and SRTP, webhook and accept flow, REFER transfer, two-hour limit, outbound
  calls.
- Pipecat 1.17.0, `pipecat/transports/sip/transport.py`, module documentation: scope of
  `SIPTransport`, one call per instance, the REFER and reachable-address notes quoted above.
- ElevenLabs, [SIP trunking](https://elevenlabs.io/agents/integrations/sip-trunking); Vapi and
  LiveKit document their SIP trunk support in their own docs.
- Everything said about Earshot is tested as described in [PROOF.md](PROOF.md).
