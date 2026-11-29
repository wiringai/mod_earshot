#!/usr/bin/env python3
"""Prometheus exporter for mod_earshot.

    EARSHOT_ESL_PASSWORD=... tools/earshot_exporter.py --listen 127.0.0.1:9755

It connects to FreeSWITCH's event socket, listens to the events mod_earshot raises
(earshot::connected, ::reconnected, ::disconnected, ::error, ::metrics) and serves what
they add up to at /metrics. Nothing is asked of FreeSWITCH: no API command is sent, so
the exporter cannot slow a call down, and if it stops, calls are not affected.

Every stream reports its totals in a final earshot::metrics event when it closes, so the
counters and histograms are complete with no option set. Add `metrics=<seconds>` to a
stream's start options and its counters also move while it is up.

Labels: `proto` only (the adapter: native, twilio, openai, ...), plus `reason` on the
error counter. No call, caller, URL or customer ever becomes a label, so the number of
series is fixed (about 700) whatever the traffic.

Standard library only; Python 3.8 or later. Counters start again from zero when the
exporter restarts, which Prometheus' rate() and increase() handle.
"""
import argparse
import os
import socket
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PROTOS = ("native", "twilio", "openai", "deepgram", "elevenlabs", "gemini", "pipecat", "vapi",
          "assemblyai", "cartesia")
ERROR_REASONS = ("connect_timeout", "gave_up", "other")

# counter name -> (header in earshot::metrics, help)
STREAM_COUNTERS = {
    "earshot_caller_audio_frames_total": ("tx-frames", "Frames of caller audio sent to agents."),
    "earshot_caller_audio_bytes_total": ("tx-bytes", "Bytes of caller audio sent to agents."),
    "earshot_agent_audio_frames_total": ("rx-frames", "Audio messages received from agents."),
    "earshot_agent_audio_bytes_total": ("rx-bytes", "Bytes of audio received from agents."),
    "earshot_playback_dropped_total": ("play-drops", "Agent audio dropped because the playback buffer was full."),
    "earshot_send_queue_dropped_total": ("ws-queue-drops", "Messages to agents dropped because the send queue was full (the agent or the network was too slow)."),
    "earshot_commands_total": ("commands", "Control-channel commands received from agents."),
    "earshot_barge_ins_total": ("barges", "Times the caller interrupted the agent's speech."),
    "earshot_turns_total": ("turns", "Caller turns the agent answered (response time was measured)."),
    "earshot_dtmf_total": ("dtmf", "DTMF digits pressed by callers."),
    "earshot_stream_reconnects_total": ("ws-reconnects", "Reconnect attempts made by streams."),
}
EVENT_COUNTERS = {
    "earshot_connections_total": "Streams whose agent connection was established for the first time.",
    "earshot_reconnections_total": "Agent connections re-established after being lost.",
    "earshot_disconnections_total": "Agent connections that ended (closed by either side).",
    "earshot_streams_closed_total": "Streams that ended.",
}
HISTOGRAMS = {
    "earshot_stream_duration_seconds": ("duration-ms", "How long streams lasted.",
                                        (1, 5, 15, 30, 60, 120, 300, 600, 1800, 3600)),
    "earshot_first_audio_seconds": ("first-audio-ms", "From stream start to the agent's first audio, per stream.",
                                    (0.1, 0.25, 0.5, 0.75, 1, 1.5, 2, 3, 5, 10)),
    "earshot_response_seconds_max": ("response-ms-max", "The slowest agent response in each stream (end of the caller's speech to the agent's audio).",
                                     (0.25, 0.5, 0.75, 1, 1.5, 2, 3, 5, 10)),
    "earshot_agent_rtt_seconds": ("ws-rtt-ms", "WebSocket ping round trip to the agent, last measured in each stream.",
                                  (0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1)),
}


class Metrics:
    def __init__(self):
        self.lock = threading.Lock()
        self.counters = {name: {p: 0 for p in PROTOS} for name in list(STREAM_COUNTERS) + list(EVENT_COUNTERS)}
        self.errors = {(p, r): 0 for p in PROTOS for r in ERROR_REASONS}
        self.hist = {name: {p: [[0] * (len(spec[2]) + 1), 0.0, 0] for p in PROTOS} for name, spec in HISTOGRAMS.items()}
        self.open = {}        # (channel uuid, stream id) -> proto: connected and not yet closed
        self.last = {}        # (channel uuid, stream id) -> {header: last reported running total}
        self.esl_connected = 0
        self.events = 0
        self.started = time.time()

    @staticmethod
    def _proto(ev):
        p = ev.get("proto", "")
        return p if p in PROTOS else "native"

    @staticmethod
    def _num(ev, header):
        try:
            return max(0.0, float(ev.get(header, "0")))
        except ValueError:
            return 0.0

    def on_event(self, ev):
        name = ev.get("Event-Subclass") or ev.get("Event-Name")
        key = (ev.get("Unique-ID", ""), ev.get("stream-id", "default"))
        proto = self._proto(ev)
        with self.lock:
            self.events += 1
            if name == "earshot::connected":
                self.counters["earshot_connections_total"][proto] += 1
                self.open[key] = proto
            elif name == "earshot::reconnected":
                self.counters["earshot_reconnections_total"][proto] += 1
                self.open[key] = proto
            elif name == "earshot::disconnected":
                self.counters["earshot_disconnections_total"][proto] += 1
            elif name == "earshot::error":
                reason = ev.get("reason", "")
                reason = "gave_up" if reason == "gave_up" else "connect_timeout" if "timeout" in reason else "other"
                self.errors[(proto, reason)] += 1
            elif name == "earshot::metrics":
                last = self.last.setdefault(key, {})
                for counter, (header, _) in STREAM_COUNTERS.items():
                    now = self._num(ev, header)
                    # running totals per stream: add what is new since this stream's last report
                    self.counters[counter][proto] += max(0.0, now - last.get(header, 0.0))
                    last[header] = now
                if ev.get("final") == "true":
                    self.counters["earshot_streams_closed_total"][proto] += 1
                    for hname, (header, _, buckets) in HISTOGRAMS.items():
                        ms = self._num(ev, header)
                        if ms <= 0 and header != "duration-ms":
                            continue          # never measured in this stream (no audio, no turn, no pong)
                        secs = ms / 1000.0
                        h = self.hist[hname][proto]
                        for i, le in enumerate(buckets):
                            if secs <= le:
                                h[0][i] += 1
                        h[0][-1] += 1
                        h[1] += secs
                        h[2] += 1
                    self.last.pop(key, None)
                    self.open.pop(key, None)
            elif name == "CHANNEL_HANGUP_COMPLETE":
                # a safety net: nothing of a call outlives the call here
                uuid_ = key[0]
                for k in [k for k in self.open if k[0] == uuid_]:
                    self.open.pop(k, None)
                for k in [k for k in self.last if k[0] == uuid_]:
                    self.last.pop(k, None)

    def render(self):
        out = []

        def fmt(v):
            return str(int(v)) if float(v).is_integer() else repr(float(v))

        with self.lock:
            out += ["# HELP earshot_exporter_connected Whether the exporter is connected to FreeSWITCH's event socket.",
                    "# TYPE earshot_exporter_connected gauge", f"earshot_exporter_connected {self.esl_connected}",
                    "# HELP earshot_exporter_events_total Events the exporter has received.",
                    "# TYPE earshot_exporter_events_total counter", f"earshot_exporter_events_total {self.events}",
                    "# HELP earshot_streams_open Streams with an agent connection made and not yet closed.",
                    "# TYPE earshot_streams_open gauge"]
            open_by = {p: 0 for p in PROTOS}
            for p in self.open.values():
                open_by[p] += 1
            out += [f'earshot_streams_open{{proto="{p}"}} {open_by[p]}' for p in PROTOS]
            for name, help_ in list(EVENT_COUNTERS.items()) + [(n, s[1]) for n, s in STREAM_COUNTERS.items()]:
                out += [f"# HELP {name} {help_}", f"# TYPE {name} counter"]
                out += [f'{name}{{proto="{p}"}} {fmt(self.counters[name][p])}' for p in PROTOS]
            out += ["# HELP earshot_connection_errors_total Failed connection attempts, and streams that gave up reconnecting.",
                    "# TYPE earshot_connection_errors_total counter"]
            out += [f'earshot_connection_errors_total{{proto="{p}",reason="{r}"}} {v}' for (p, r), v in self.errors.items()]
            for name, (_, help_, buckets) in HISTOGRAMS.items():
                out += [f"# HELP {name} {help_}", f"# TYPE {name} histogram"]
                for p in PROTOS:
                    counts, total, n = self.hist[name][p]
                    for i, le in enumerate(buckets):
                        out.append(f'{name}_bucket{{proto="{p}",le="{le}"}} {counts[i]}')
                    out.append(f'{name}_bucket{{proto="{p}",le="+Inf"}} {counts[-1]}')
                    out.append(f'{name}_sum{{proto="{p}"}} {fmt(round(total, 6))}')
                    out.append(f'{name}_count{{proto="{p}"}} {n}')
        return "\n".join(out) + "\n"


def read_message(f):
    """One event-socket message: (headers, body)."""
    headers = {}
    while True:
        line = f.readline()
        if not line:
            raise ConnectionError("the event socket closed")
        line = line.rstrip(b"\n")
        if not line:
            if headers:
                break
            continue
        k, _, v = line.decode("utf-8", "replace").partition(": ")
        headers[k] = v
    n = int(headers.get("Content-Length", "0") or 0)
    body = f.read(n) if n else b""
    if n and len(body) < n:
        raise ConnectionError("the event socket closed")
    return headers, body


def parse_event(body):
    ev = {}
    head, _, _ = body.partition(b"\n\n")
    for line in head.split(b"\n"):
        k, sep, v = line.decode("utf-8", "replace").partition(": ")
        if sep:
            ev[k] = urllib.parse.unquote(v)
    return ev


def listen(metrics, host, port, password, log):
    """Follow the event socket for ever, reconnecting when it drops."""
    wait = 1
    while True:
        try:
            with socket.create_connection((host, port), timeout=10) as s:
                s.settimeout(None)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
                f = s.makefile("rb")
                read_message(f)                                   # auth/request
                s.sendall(f"auth {password}\n\n".encode())
                h, _ = read_message(f)
                if not h.get("Reply-Text", "").startswith("+OK"):
                    raise PermissionError("the event socket refused the password")
                s.sendall(b"event plain CHANNEL_HANGUP_COMPLETE CUSTOM earshot::connected earshot::reconnected "
                          b"earshot::disconnected earshot::error earshot::metrics\n\n")
                read_message(f)
                metrics.esl_connected = 1
                wait = 1
                log(f"following FreeSWITCH at {host}:{port}")
                while True:
                    h, body = read_message(f)
                    if h.get("Content-Type") == "text/event-plain":
                        metrics.on_event(parse_event(body))
                    elif h.get("Content-Type") == "text/disconnect-notice":
                        raise ConnectionError("FreeSWITCH closed the event socket")
        except (OSError, ConnectionError, ValueError) as e:
            metrics.esl_connected = 0
            log(f"event socket: {e}; again in {wait} s")
            time.sleep(wait)
            wait = min(wait * 2, 30)


def main():
    ap = argparse.ArgumentParser(description="Prometheus exporter for mod_earshot")
    ap.add_argument("--esl-host", default=os.environ.get("EARSHOT_ESL_HOST", "127.0.0.1"))
    ap.add_argument("--esl-port", type=int, default=int(os.environ.get("EARSHOT_ESL_PORT", "8021")))
    ap.add_argument("--esl-password-file", default=os.environ.get("EARSHOT_ESL_PASSWORD_FILE"),
                    help="file holding the event socket password (or set EARSHOT_ESL_PASSWORD); "
                         "there is no --password option, so the password never shows in the process list")
    ap.add_argument("--listen", default=os.environ.get("EARSHOT_EXPORTER_LISTEN", "127.0.0.1:9755"),
                    help="address:port to serve /metrics on (default 127.0.0.1:9755)")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args()

    if args.esl_password_file:
        password = open(args.esl_password_file).read().strip()
    else:
        password = os.environ.get("EARSHOT_ESL_PASSWORD", "")
    if not password:
        sys.exit("no event socket password: set EARSHOT_ESL_PASSWORD or --esl-password-file")

    def log(msg):
        if not args.quiet:
            print(time.strftime("%Y-%m-%d %H:%M:%S"), msg, file=sys.stderr, flush=True)

    metrics = Metrics()

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path.split("?")[0] not in ("/metrics", "/"):
                self.send_error(404)
                return
            body = metrics.render().encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_):
            pass

    host, _, port = args.listen.rpartition(":")
    server = ThreadingHTTPServer((host or "127.0.0.1", int(port)), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    log(f"serving /metrics on {host or '127.0.0.1'}:{port}")
    listen(metrics, args.esl_host, args.esl_port, password, log)


if __name__ == "__main__":
    main()
