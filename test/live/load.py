#!/usr/bin/env python3
"""Load: what mod_earshot adds to FreeSWITCH per call, and whether audio stays whole.

Run by load.sh, inside the rig container:  load.py [calls ...]   (default 50 100 200)

For each number of calls N, two runs of the same length on the same FreeSWITCH:

  without   N calls FreeSWITCH places to itself, no stream
  with      the same N calls, each streaming to an agent that talks the whole time
            (so the module is sending the caller's audio and playing the agent's on
            every call at once: the busiest a stream gets)

The difference between the two is the module's cost. During the second, the agents check
that every call's audio arrives whole and on time, the module's own counters are read for
drops, and three calls are recorded and listened to.

The agents are plain Python in separate processes; they are the load generator, not the
thing measured, and their CPU is reported so a starved generator is not mistaken for a
slow module. Everything shares one container, so the figures are a comparison on this
machine, not a capacity claim for another.
"""
import asyncio
import audioop
import json
import multiprocessing
import os
import statistics
import sys
import time
import uuid
import wave

import websockets

import live_test
from live_test import AGENT_HZ, CALLER_HZ, Rig, heard_agent, tone

live_test.EVENTS = "CHANNEL_ANSWER " + live_test.EVENTS   # how place() learns the called leg (before CUSTOM: what follows it is a subclass)

WORKERS = 4
BASE_PORT = 9300
WINDOW = 60.0          # seconds measured, after every call is up
TICKS = os.sysconf("SC_CLK_TCK")


def cpu_secs(pid):
    f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
    return (int(f[11]) + int(f[12])) / TICKS


CALLER_WAV = "/tmp/load-caller.wav"


def write_caller_wav():
    pcm, _ = tone(CALLER_HZ, 60000)
    with wave.open(CALLER_WAV, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(8000)
        w.writeframes(pcm)


def wav_ms(path):
    with wave.open(path, "rb") as w:
        return 1000 * w.getnframes() // w.getframerate()


# ---------------------------------------------------------------------------- the agents
def worker(port, out):
    chunk, _ = tone(AGENT_HZ, 100)                 # a whole number of cycles at 440 Hz: repeats cleanly
    chunk = audioop.lin2ulaw(chunk, 2)
    conns = []

    async def handle(ws, path=None):
        st = {"frames": 0, "first": None, "last": None, "max_gap": 0.0, "late": 0}
        conns.append(st)

        async def talk():
            t0 = time.monotonic()
            i = 0
            try:
                while True:
                    await ws.send(chunk)
                    i += 1
                    await asyncio.sleep(max(0.0, t0 + i * 0.1 - 0.15 - time.monotonic()))   # 150 ms ahead, as a synthesizer is
            except websockets.ConnectionClosed:
                pass

        task = asyncio.create_task(talk())
        try:
            async for msg in ws:
                if not isinstance(msg, (bytes, bytearray)):
                    continue
                now = time.monotonic()
                if st["last"] is not None:
                    gap = now - st["last"]
                    st["max_gap"] = max(st["max_gap"], gap)
                    if gap > 0.060:
                        st["late"] += 1
                else:
                    st["first"] = now
                st["last"] = now
                st["frames"] += 1
        except websockets.ConnectionClosed:
            pass
        finally:
            task.cancel()

    async def main():
        async with websockets.serve(handle, "127.0.0.1", port, max_size=None, ping_interval=None):
            stop = asyncio.Event()
            loop = asyncio.get_running_loop()
            import signal
            loop.add_signal_handler(signal.SIGTERM, stop.set)
            await stop.wait()
        t = os.times()
        out.put({"conns": conns, "cpu": t.user + t.system})

    asyncio.run(main())


async def place(rig, i, record):
    """One call to ourselves that lasts until it is hung up. Returns (calling leg, called leg, recording).

    The calling leg plays a one-minute tone from a file, over and over. A file, because
    FreeSWITCH computes a generated tone again for every call at every repeat, which showed
    as bursts of CPU in both runs; and a long one, because each time a playback starts
    FreeSWITCH discards a little of what that leg is receiving, which is the agent's audio
    this test listens to."""
    esl = rig.esl
    a = str(uuid.uuid4())
    cid = f"8{i:06d}"
    rec = f"/tmp/load-{cid}.wav" if record else None
    m = esl.mark()
    r = await esl.api(f"originate {{origination_uuid={a},origination_caller_id_number={cid},RECORD_READ_ONLY=true}}"
                      f"sofia/drachtio_mrf/park@{rig.ip}:5080 &endless_playback({CALLER_WAV})")
    if not r.startswith("+OK"):
        raise RuntimeError(f"originate failed: {r}")
    ev = await esl.wait(m, "CHANNEL_ANSWER", timeout=5, **{"Caller-Caller-ID-Number": cid, "Call-Direction": "inbound"})
    if not ev:
        raise RuntimeError("the called leg never answered")
    if rec:
        await esl.api(f"uuid_record {a} start {rec}")
    return a, ev[0]["Unique-ID"], rec


# ---------------------------------------------------------------------------- one run
async def run(rig, n, stream, record=3):
    esl = rig.esl
    calls, recs = [], []
    for i in range(n):
        a, b, rec = await place(rig, i, stream and i < record)
        calls.append((a, b))
        if rec:
            recs.append((a, rec))
        if stream:
            r = await esl.api(f"earshot {b} start ws://127.0.0.1:{BASE_PORT + i % WORKERS}/load")
            if not r.startswith("+OK"):
                raise RuntimeError(f"start failed: {r}")
        await asyncio.sleep(0.02)
    await asyncio.sleep(4.0)
    rig.esl.events.clear()                 # the answers are no longer needed; keep the event list short
    m = esl.mark()
    c0, t0, rss, thr = cpu_secs(rig.pid), time.monotonic(), rig.rss_kb(), rig.threads()
    await asyncio.sleep(WINDOW)
    wall = time.monotonic() - t0
    res = {"calls": n, "cpu_pct": 100 * (cpu_secs(rig.pid) - c0) / wall, "rss_mb": max(rss, rig.rss_kb()) / 1024,
           "threads": max(thr, rig.threads()), "up": await rig.channels()}
    for a, rec in recs:
        await esl.api(f"uuid_record {a} stop {rec}")
    await esl.api("hupall")
    for _ in range(100):
        if await rig.channels() == 0:
            break
        await asyncio.sleep(0.1)
    if stream:
        finals = await esl.wait(m, "earshot::metrics", timeout=5, count=n, final="true")
        res["finals"] = len(finals)
        res["play_drops"] = sum(int(e.get("play-drops", 0)) for e in finals)
        res["queue_drops"] = sum(int(e.get("ws-queue-drops", 0)) for e in finals)
        res["reconnects"] = sum(int(e.get("ws-reconnects", 0)) for e in finals)
        res["heard"] = [(heard_agent(rec, total=True), wav_ms(rec)) for _, rec in recs]
    await asyncio.sleep(2.0)
    return res


async def main():
    levels = [int(x) for x in sys.argv[1:]] or [50, 100, 200]
    rig = Rig()
    await rig.start()
    write_caller_wav()
    cores = os.cpu_count()
    print(f"{cores} CPUs in the container; each run is measured for {WINDOW:.0f} s with every call up\n", flush=True)
    rows, failed = [], []
    for n in levels:
        base = await run(rig, n, stream=False)
        out = multiprocessing.Queue()
        procs = [multiprocessing.Process(target=worker, args=(BASE_PORT + i, out)) for i in range(WORKERS)]
        for p in procs:
            p.start()
        await asyncio.sleep(1.0)
        try:
            load = await run(rig, n, stream=True)
        finally:
            for p in procs:
                p.terminate()
        got = [out.get(timeout=10) for _ in procs]
        for p in procs:
            p.join()
        conns = [c for g in got for c in g["conns"] if c["frames"]]
        agent_cpu = 100 * sum(g["cpu"] for g in got) / (WINDOW + 8)
        fps = [c["frames"] / max(c["last"] - c["first"], 1e-6) for c in conns]
        gaps = sorted(1000 * c["max_gap"] for c in conns)
        late = sum(c["late"] for c in conns)
        frames = sum(c["frames"] for c in conns)
        row = {
            "calls": n, "base_cpu": base["cpu_pct"], "load_cpu": load["cpu_pct"],
            "base_rss": base["rss_mb"], "load_rss": load["rss_mb"], "base_thr": base["threads"], "load_thr": load["threads"],
            "agents": len(conns), "fps_min": min(fps, default=0), "fps_mean": statistics.mean(fps) if fps else 0,
            "gap_p50": gaps[len(gaps) // 2] if gaps else 0, "gap_max": gaps[-1] if gaps else 0,
            "late_pct": 100 * late / max(frames, 1), "play_drops": load["play_drops"], "queue_drops": load["queue_drops"],
            "reconnects": load["reconnects"], "finals": load["finals"],
            "heard_pct": min((100 * h / max(d, 1) for h, d in load["heard"]), default=0), "agent_cpu": agent_cpu, "up_base": base["up"], "up_load": load["up"],
        }
        rows.append(row)
        print(f"{n:4d} calls: FreeSWITCH {row['base_cpu']:.0f}% -> {row['load_cpu']:.0f}% of one core, "
              f"{row['base_rss']:.0f} -> {row['load_rss']:.0f} MB, {row['base_thr']} -> {row['load_thr']} threads; "
              f"agents saw {row['fps_min']:.1f}-{row['fps_mean']:.1f} frames/s, worst gap {row['gap_max']:.0f} ms, "
              f"{row['late_pct']:.2f}% of frames over 60 ms apart; drops {row['play_drops']}+{row['queue_drops']}, "
              f"reconnects {row['reconnects']}; on the recorded calls the agent is heard for {row['heard_pct']:.0f}% of the call or more; "
              f"agents used {agent_cpu:.0f}% CPU",
              flush=True)
        problems = []
        if row["up_base"] != 2 * n or row["up_load"] != 2 * n:
            problems.append(f"calls up: {row['up_base'] // 2} without, {row['up_load'] // 2} with")
        if row["agents"] != n or row["finals"] != n:
            problems.append(f"{row['agents']} agents connected, {row['finals']} streams reported")
        if row["fps_min"] < 49.0:
            problems.append(f"a call sent only {row['fps_min']:.1f} frames/s")
        if row["queue_drops"] or row["reconnects"]:
            problems.append(f"{row['queue_drops']} messages dropped from send queues, {row['reconnects']} reconnects")
        if row["heard_pct"] < 95:      # the first moments of a recording precede the agent's first audio
            problems.append(f"on a recorded call the agent was heard for only {row['heard_pct']:.0f}% of the call")
        if problems:
            failed.append((n, problems))

    # No "CPU added per call" column: in a virtual machine the CPU of two identical runs differs by
    # more than the module adds at the lower levels (the plain run has read higher than the
    # streaming one). The two totals are printed as measured; the memory difference is steadier.
    print("\n| Calls | FreeSWITCH CPU without / with (one core = 100%) | Memory without / with | Added per call | "
          "Threads | Frames/s per call (min) | Worst gap | Agent heard | Drops |")
    print("|---|---|---|---|---|---|---|---|---|")
    for r in rows:
        print(f"| {r['calls']} | {r['base_cpu']:.0f}% / {r['load_cpu']:.0f}% | "
              f"{r['base_rss']:.0f} / {r['load_rss']:.0f} MB | {1024 * (r['load_rss'] - r['base_rss']) / r['calls']:.0f} KB | "
              f"{r['base_thr']} / {r['load_thr']} | {r['fps_min']:.1f} | {r['gap_max']:.0f} ms | {r['heard_pct']:.0f}% | {r['play_drops'] + r['queue_drops']} |")
    json.dump(rows, open("/tmp/load.json", "w"), indent=1)
    if failed:
        print("\nFAILED:")
        for n, problems in failed:
            print(f"  {n} calls: " + "; ".join(problems))
        return 1
    print("\nok: every call's audio arrived whole at every level")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
