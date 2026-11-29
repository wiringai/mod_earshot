#!/usr/bin/env python3
"""Calls to the pipecat-freeswitch package's own test bot, through mod_earshot.

Run by pipecat_freeswitch.sh, inside the rig container. The bot (the package's
bench/tone_bot.py, a Pipecat pipeline with FreeSWITCHFrameSerializer) listens on 8766 and
writes what it saw of each call to /captures/<uuid>-bot.jsonl.
"""
import asyncio
import json
import os
import sys
import time
import urllib.request

from live_test import Rig, heard_agent

BOT = "http://127.0.0.1:8766"
CAPTURES = "/captures"


def configure(**cfg):
    req = urllib.request.Request(BOT + "/config", json.dumps(cfg).encode(), {"Content-Type": "application/json"})
    return json.load(urllib.request.urlopen(req, timeout=5))


def bot_log(u):
    try:
        return [json.loads(line) for line in open(os.path.join(CAPTURES, f"{u}-bot.jsonl"))]
    except OSError:
        return []


async def bot_event(u, kind, timeout=10):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        hit = [e for e in bot_log(u) if e["kind"] == kind]
        if hit:
            return hit[0]
        await asyncio.sleep(0.1)
    return None


async def one_call(rig, dest="pcfs", wait=12.0, during=None):
    """One call to the bot. Returns (called leg, ms of bot tone heard in all, its longest stretch,
    seconds until the called leg hung up or None, number of files played)."""
    esl = rig.esl
    m = esl.mark()
    t0 = time.monotonic()
    a, b, rec = await rig.call(dest, record=True)
    if during:
        await during(a, b)
    gone = await esl.wait(m, "CHANNEL_HANGUP_COMPLETE", timeout=wait, **{"Unique-ID": b})
    took = time.monotonic() - t0 if gone else None
    await esl.api(f"uuid_record {a} stop {rec}")
    await rig.hangup(a, b)
    await asyncio.sleep(0.3)
    plays = len(esl.find(m, "mod_audio_stream::play", **{"Unique-ID": b}))
    return b, heard_agent(rec, total=True), heard_agent(rec), took, plays


async def s_package(rig):
    """pipecat-freeswitch's bot, with EARSHOT_COMPAT_PLAYBACK=file"""
    m0 = rig.esl.mark()
    # 1. the bot speaks for 3 s and ends the call: all of it is heard, then the hang-up
    for lookahead, speed, label in ((False, 0.0, "fixed blocks"), (True, 1.5, "lookahead, 1.5x real time")):
        configure(scenario="speak_end", tone_seconds=3.0, lookahead=lookahead, tone_speed=speed)
        b, ms, _, took, plays = await one_call(rig)
        log = bot_log(b)
        rig.check(f"[speak, {label}] the bot accepted the call (bearer token and channel UUID arrived)",
                  any(e["kind"] == "connected" for e in log))
        # Measured in 200 ms windows, and a window holding the seam between two played files
        # may not count as tone: 2600 to 2800 ms is what a whole 3 s tone measures here.
        rig.check(f"[speak, {label}] the caller hears the 3 s tone", 2400 <= ms <= 3300, f"{ms} ms")
        rig.check(f"[speak, {label}] the bot hangs up, and only after the tone", took is not None and took >= 2.9,
                  f"{took}")
        rig.note(f"{label}: {ms} ms heard, {plays} files played, hang-up after {took and round(took, 2)} s")

    # 1b. the bot speaks for 3 s and listens for 1 s more: the caller's audio at the bot's pipeline.
    #     The package plays each block with its own `playback`, and FreeSWITCH flushes the caller's
    #     audio each time one starts: with 40 ms blocks nearly all of it is lost while the bot
    #     speaks (the package's README says the same of the community module), and the package's
    #     lookahead processor is the cure. Both are measured; only the second is a check.
    for lookahead, label in ((False, "fixed 40 ms blocks"), (True, "lookahead")):
        configure(scenario="listen", tone_seconds=3.0, tone_speed=1.5, lookahead=lookahead)
        b, ms, _, took, plays = await one_call(rig)
        fin = await bot_event(b, "finished", 5) or {}
        arrivals = fin.get("input_arrivals") or []
        got = sum(n for _, n, _ in arrivals) / 16000.0
        loud = sum(1 for _, _, rms in arrivals if rms > 1000)
        share = 100 * loud // max(1, len(arrivals))
        rig.check(f"[listen, {label}] caller audio arrives at the bot's pipeline for the whole call (about 4 s)",
                  3.5 <= got <= 4.5, f"{got:.2f} s")
        if lookahead:
            rig.check("[listen, lookahead] and most of it is the caller, not silence", share >= 60, f"{share}%")
        rig.note(f"{label}: {plays} files played, {share}% of the caller's audio reached the bot "
                 f"({ms} ms of bot tone heard)")

    # 2. an interruption 1.5 s into a 5 s tone: playback stops and stays stopped
    configure(scenario="interrupt", tone_seconds=5.0, interrupt_after_s=1.5, tone_speed=1.0)
    b, ms, _, took, plays = await one_call(rig)
    rig.check("[interrupt] the tone stops at the interruption (1.5 s of 5 s)", 800 <= ms <= 1700, f"{ms} ms")
    rig.check("[interrupt] the bot then ends the call", took is not None, f"{took}")
    rig.note(f"interrupt: {ms} ms heard, {plays} files played")

    # 3. keys pressed by the caller reach the bot's pipeline
    configure(scenario="dtmf", tone_seconds=4.0)

    async def press(a, b):
        await bot_event(b, "connected", 5)
        await asyncio.sleep(0.5)
        await rig.esl.api(f"uuid_send_dtmf {a} 1590#")

    b, _, _, took, _ = await one_call(rig, during=press)
    digits = "".join(e["digit"] for e in bot_log(b) if e["kind"] == "dtmf")
    rig.check("[dtmf] the keys reach the bot as InputDTMFFrame, in order", digits == "1590#", repr(digits))

    # 4. one connection per call: a bot written for the community module takes a second one for a new call
    again = rig.esl.find(m0, "earshot::reconnected")
    rig.check("the module never reconnected to the bot", not again, f"{len(again)}")

    # 5. the files are gone afterwards
    left = [f for f in os.listdir("/tmp") if ".tmp." in f]
    rig.check("no playback file is left behind", not left, str(left[:3]))
    await rig.settle()


async def s_package_default(rig):
    """the same bot without the variable: what goes wrong, measured"""
    # The module plays the audio itself, so the package never sees a file: it waits out its
    # 30 s playback timeout before hanging up, its interruption stops nothing, and (reconnect
    # being on in this mode) a bot that stops reading is reconnected to and speaks again.
    configure(scenario="speak_end", tone_seconds=3.0, lookahead=False, tone_speed=0.0)
    b, ms, _, took, plays = await one_call(rig, dest="pcfsmodule", wait=40.0)
    rig.note(f"a 3 s tone, then end: {ms} ms heard, {plays} files, hang-up after {took and round(took, 1)} s")
    rig.check("[no variable] the hang-up comes late: the package waits for files that never come",
              took is None or took > 20, f"{took}")
    configure(scenario="interrupt", tone_seconds=5.0, interrupt_after_s=1.5, tone_speed=1.0)
    b, ms, _, took, plays = await one_call(rig, dest="pcfsmodule", wait=40.0)
    rig.note(f"interrupted 1.5 s into a 5 s tone: {ms} ms heard, hang-up after {took and round(took, 1)} s")
    await rig.settle()


async def main():
    rig = Rig()
    await rig.start()
    for _ in range(120):
        try:
            configure()
            break
        except OSError:
            await asyncio.sleep(1)
    else:
        print("FATAL: the bot did not come up")
        return 2
    for name, fn in (("package", s_package), ("package_default", s_package_default)):
        rig.scenario = name
        print(f"\n== {name}: {fn.__doc__.strip()}", flush=True)
        try:
            await fn(rig)
        except Exception as e:  # noqa: BLE001
            rig.check("the scenario ran to its end", False, f"{type(e).__name__}: {e}")
            await rig.esl.api("hupall")
    failed = [r for r in rig.results if not r[2]]
    print(f"\n=== RESULT: {len(rig.results) - len(failed)} passed, {len(failed)} failed ===")
    for sc, name, _, detail in failed:
        print(f"  FAIL {sc}: {name}  [{detail}]")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
