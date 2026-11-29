/*
 * mod_earshot — stream FreeSWITCH channel audio to an AI agent over WebSocket.
 *
 * Copyright (c) 2026 Varun Pratap Singh. MIT License (see ../LICENSE, ../NOTICE).
 *
 * Full-duplex bridge: caller audio -> agent over a WebSocket, and the agent's audio
 * -> caller via WRITE_REPLACE. Seven protocol adapters (native/twilio/openai/deepgram/
 * elevenlabs/gemini/pipecat), module-side VAD + turn events, an agent control channel,
 * PCI masking, multi-stream fan-out, latency metrics, G.711/L16 + resampling, and a
 * uuid_audio_stream compat shim. Layout: ../docs/ARCHITECTURE.md; roadmap: ../ROADMAP.md.
 *
 * RENAME: the module identity is the token "earshot" / "mod_earshot". To rebrand,
 * change: this filename, the SWITCH_MODULE_* names below, the SWITCH_ADD_API/APP
 * command string, the EARSHOT_EVENT_* subclasses, and the EARSHOT_ var prefix.
 */

#include <switch.h>
#include "es_codec.h"   /* es_codec_t + G.711/L16 (unit-tested) */
#include "es_opus.h"    /* codec=opus, when built with libopus */
#include "es_turn.h"    /* the caller's wait for the agent, turn by turn (unit-tested) */
#include "es_ws.h"      /* WebSocket transport (bounded outbound queue lives here) */
#include "es_proto.h"
#include "es_util.h"    /* URL limit + redaction, option-key split (pure C, unit-tested) */   /* protocol adapters: native / twilio / ... */

#define EARSHOT_EVENT_CONNECTED    "earshot::connected"
#define EARSHOT_EVENT_RECONNECTED  "earshot::reconnected"
#define EARSHOT_EVENT_DISCONNECTED "earshot::disconnected"
#define EARSHOT_EVENT_ERROR        "earshot::error"
#define EARSHOT_EVENT_METRICS      "earshot::metrics"
#define EARSHOT_EVENT_READY        "earshot::ready"
#define EARSHOT_EVENT_COMMAND      "earshot::command"
#define EARSHOT_EVENT_SPEECH_START "earshot::speech_started"
#define EARSHOT_EVENT_SPEECH_STOP  "earshot::speech_stopped"
#define EARSHOT_EVENT_TURN         "earshot::turn"
#define EARSHOT_EVENT_DTMF         "earshot::dtmf"
#define EARSHOT_EVENT_TRANSCRIPT   "earshot::transcript"
/* mod_audio_stream dialect: fired IN ADDITION to the earshot::* events when a stream was
 * started through the uuid_audio_stream compat API, so controllers written for
 * amigniter/mod_audio_stream keep working unchanged. */
#define MAS_EVENT_JSON        "mod_audio_stream::json"
#define MAS_EVENT_DISCONNECT  "mod_audio_stream::disconnect"
#define MAS_EVENT_ERROR       "mod_audio_stream::error"
#define MAS_EVENT_PLAY        "mod_audio_stream::play"
#define MAS_EVENT_CONNECT     "mod_audio_stream::connect"

/* turn notifications sent to the agent (vad_notify=on) */
#define ES_TURN_START "{\"type\":\"speech_started\"}"
#define ES_TURN_STOP  "{\"type\":\"speech_stopped\"}"
#define ES_PLAY_BUF_MAX (2 * 1024 * 1024)  /* play-buffer cap: must fit a full burst-delivered
                                            * agent response (see es_sink_audio) */
#define ES_GREETING_MAX_MS 15000           /* welcome-greeting file is loaded up to this length */
#define ES_MARKS_MAX 64                    /* pending Twilio marks per stream */
#define ES_PLAY_HANGOVER_US 300000         /* after agent audio, keep the line silent this long before
                                            * handing FreeSWITCH's own audio back (hides inter-chunk gaps) */

/* Control flags written on one thread (API / ws service) and read on another (media / DTMF).
 * Plain int access would be a data race in C11 terms; these keep it defined and cheap. */
#define ES_LOAD(x)     __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define ES_STORE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define ES_META_MAX 1024                   /* max EARSHOT_META bytes put on the handshake header */

#define EARSHOT_BUG_NAME           "earshot"

#define EARSHOT_SYNTAX \
    "<uuid> start <url> [id=<name>] [codec=l16|pcmu|pcma|opus] [rate=8000|16000|24000] [dir=in|out|both]\n" \
    "\t  codec=opus (proto=native): rate=8000|12000|16000|24000|48000 [opus_bitrate=<bits/s>] [opus_frame=20|40|60]\n" \
    "\t  fan-out: many streams per channel via id=; dir=in is a read-only fork (transcription/monitor)\n" \
    "\t\t[proto=native|twilio|openai|deepgram|elevenlabs|gemini|pipecat|vapi|assemblyai|cartesia]\n" \
    "\t\t[ready=firstframe|connect|manual]\n" \
    "\t\t[vad=on [vad_barge=on] [vad_notify=on] [vad_mode=-1..3] [vad_voice_ms=200] [vad_silence_ms=500]]\n" \
    "\t\t[interruptible=none|dtmf|speech|any] [ignore_backchannel=on] [sensitivity=low|medium|high]\n" \
    "\t\t[barge_min_ms=<n>] [barge_fade_ms=<n>]\n" \
    "\t\t[dtmf=on] [mask=on] [commands=true|<action,...>] [setvars=<name,...>] [metrics=<seconds>] [corr=auto|<id>]\n" \
    "\t\t[auth=<token> | EARSHOT_AUTH var] [greeting=<file> | EARSHOT_GREETING var]  (caller context: EARSHOT_META header)\n" \
    "\t\t[connect_timeout=<seconds>] [liveness=<seconds>|off] [ping=<seconds>]  (defaults 20, 20, 5)\n" \
    "\t\t[reconnect_max=<attempts>] [reconnect_deadline=<seconds>]  (default: keep trying; on giving up: earshot_failed=true)\n" \
    "\t\t[dialplans=<name,...>] [record_dir=<dir,...>] [media_schemes=<scheme,...>]  (what agent commands may name)\n" \
    "\t  control channel: agent sends {\"type\":\"command\",\"action\":...}; commands=true grants all actions,\n" \
    "\t  commands=play,hangup grants only those. Arguments are validated (app-exec/path/exec-var rejected).\n" \
    "\t  setvar is fail-closed: only variable names listed in setvars=<name,...> may be set.\n" \
    "\t  transfer may name only the XML dialplan unless dialplans=<name,...> lists another;\n" \
    "\t  record takes a relative path, or an absolute one under record_dir=<dir,...>;\n" \
    "\t  play/record refuse http://, shout:// and other streams unless media_schemes=<scheme,...> lists the scheme.\n" \
    "\t  actions: transfer|hangup|send_dtmf|play|stop_play|record|setvar|hold|bridge|park\n" \
    "<uuid> stop\n" \
    "<uuid> pause | resume | flush\n" \
    "<uuid> send <text|json>\n" \
    "<uuid> mask on|off       (PCI: mute caller audio + suppress DTMF to the agent)\n" \
    "<uuid> status | metrics"

SWITCH_MODULE_LOAD_FUNCTION(mod_earshot_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_earshot_shutdown);
SWITCH_MODULE_DEFINITION(mod_earshot, mod_earshot_load, mod_earshot_shutdown, NULL);

/* --------------------------------------------------------------------------
 * Per-stream state (hangs off the session's private data + the media bug).
 * -------------------------------------------------------------------------- */
/* es_codec_t comes from es_codec.h; es_proto_kind_t from es_proto.h */
typedef enum { ES_DIR_IN, ES_DIR_OUT, ES_DIR_BOTH } es_dir_t;
/* ready-gate: when playback to the caller is allowed to start */
typedef enum {
    ES_READY_FIRSTFRAME = 0,   /* default: on the first audio frame from the agent */
    ES_READY_CONNECT,          /* as soon as the WebSocket connects */
    ES_READY_MANUAL            /* only after an explicit `resume` */
} es_ready_mode_t;

/* barge-in policy: what (if anything) interrupts the agent while it's speaking. */
typedef enum {
    ES_BARGE_NONE = 0,   /* agent finishes; the caller can't cut in */
    ES_BARGE_DTMF,       /* caller DTMF interrupts */
    ES_BARGE_SPEECH,     /* caller speech interrupts (module-side VAD) */
    ES_BARGE_ANY         /* speech OR DTMF */
} es_barge_t;

/* Fade-out scratch cap (samples). Clamps barge_fade_ms so the ramp uses a small stack buffer;
 * covers ~256 ms at 16 kHz / ~85 ms at 48 kHz — telephony channels are 8/16 kHz. */
#define ES_FADE_MAX_SAMPLES 4096

/* A Twilio mark pinned to its position in the agent's audio: echoed once playback has consumed
 * every byte queued before it (or at once when a flush discards that audio). */
typedef struct es_mark {
    struct es_mark *next;
    uint64_t        at;        /* play_in when the mark arrived */
    char            name[];
} es_mark_t;

/* All streams on one channel, so channel-wide controls (mask) reach every fan-out stream. */
typedef struct es_chan {
    switch_mutex_t   *mu;
    struct es_stream *head;
} es_chan_t;
#define EARSHOT_CHAN_KEY "earshot:chan"

typedef struct es_stream {
    switch_core_session_t *session;    /* owning session (WS thread is joined before it is torn down) */
    char             url[ES_URL_MAX + 1];
    es_codec_t       codec;
    int              rate;          /* negotiated wire rate */
    int              opus_bitrate;  /* codec=opus: bits per second, 0 = libopus' choice for the rate */
    int              opus_frame;    /* codec=opus: ms of audio per packet (20, 40, 60), 0 = 20 */
    es_dir_t         dir;
    es_proto_kind_t  proto;
    char             corr[256];    /* correlation id (auto -> Call-ID + UUID) */
    char             uuid[64];     /* channel uuid (for control-channel events) */
    char             id[64];       /* stream id for fan-out (empty = the default stream) */
    switch_bool_t    owns_dtmf_hook; /* this stream registered the session recv_dtmf hook */
    char             auth[512];
    switch_bool_t    allow_commands; /* control channel opt-in (commands=true|<action,...>) */
    switch_bool_t    cmd_allow_all;  /* commands=true: every action allowed */
    char             cmd_allow[256]; /* commands=<csv>: only these actions allowed */
    char             setvar_allow[256]; /* setvars=<csv>: variable names the setvar action may set */
    char             dialplan_allow[128];  /* dialplans=<csv>: transfer dialplans beyond XML */
    char             record_dirs[512];     /* record_dir=<csv>: directories an absolute record path may lie under */
    char             media_schemes[128];   /* media_schemes=<csv>: stream schemes play/record may use */
    switch_bool_t    dtmf_on;       /* capture caller DTMF -> events + agent */
    switch_bool_t    masking;       /* PCI window: mute caller audio + suppress DTMF to the agent (ES_LOAD/STORE) */
    switch_bool_t    paused;        /* `pause`: caller audio not sent, agent audio held (ES_LOAD/STORE) */
    uint64_t         dtmf_count;    /* caller DTMF digits seen (metric) */

    switch_media_bug_t *bug;
    switch_media_bug_flag_t bug_flags; /* READ_STREAM and/or WRITE_REPLACE, from dir */

    /* module-side VAD / turn detection (works with any agent) */
    switch_vad_t    *vad;
    switch_bool_t    vad_on, vad_barge, vad_notify;
    int              vad_mode, vad_voice_ms, vad_silence_ms, vad_thresh;
    switch_bool_t    talking;       /* current VAD talk state */
    uint64_t         speech_starts; /* number of caller talk-spurts (metric) */

    /* barge-in policy (interruptible= / ignore_backchannel / sensitivity / barge_min_ms / barge_fade_ms) */
    es_barge_t       barge;         /* what interrupts the agent */
    switch_bool_t    barge_explicit;/* interruptible= was given (so vad_barge shouldn't override it) */
    int              barge_min_ms;  /* sustained caller speech before a speech barge (0 = immediate) */
    int              barge_fade_ms; /* fade playback out over this long instead of a hard cut (0 = hard) */
    switch_bool_t    barge_pending; /* a speech barge is deferred, waiting for barge_min_ms of speech */
    switch_time_t    barge_at;      /* fire the deferred barge at/after this time (µs) */
    int              chan_rate;     /* channel sample rate (for the fade ramp) */
    uint64_t         barges;        /* barge-ins performed (metric) */

    es_ready_mode_t  ready_mode;    /* when to open the ready-gate */
    switch_bool_t    ready;         /* ready-gate: playback allowed? (set off media path) */
    switch_bool_t    ready_announced; /* earshot::ready fired? (media thread only) */

    es_ws_t         *ws;            /* WebSocket transport (owns its own thread) */
    es_proto_ctx_t  *proto_ctx;     /* wire-protocol adapter (native/twilio/...) */
    es_proto_sink_t  sink;          /* inbound-message sink -> play_buf/flush/marks */
    switch_buffer_t *play_buf;      /* agent audio (decoded L16) awaiting playback */
    switch_mutex_t  *play_mutex;    /* guards play_buf: es_ws thread writes, media thread reads */
    switch_mutex_t  *cmd_ws_mutex;  /* the stream's life lock: CLOSE holds it while it tears down ws, proto_ctx,
                                     * vad and play_buf; everything that can run beside CLOSE and touches one
                                     * of them (API verbs, the DTMF hook, a command worker's echo) takes it and
                                     * checks `closed` first. Order: cmd_ws_mutex, then play_mutex. */
    switch_bool_t    closed;        /* teardown has begun; nothing below may be used [cmd_ws_mutex] */
    switch_bool_t    stopping;      /* a `stop` is removing the media bug [cmd_ws_mutex] */
    struct es_mark  *marks_head, *marks_tail;  /* pending Twilio marks, guarded by play_mutex */
    int              marks_n;                  /* pending marks (play_mutex) */
    uint64_t         play_in, play_out;        /* bytes queued to / consumed from play_buf (play_mutex) */
    switch_time_t    play_last;                /* last tick that substituted agent audio (ES_LOAD/STORE) */
    struct es_stream *chan_next;    /* next stream on this channel (es_chan_t list) */
    struct es_stream *live_next;    /* next live stream in the module (g_live, under g_live_mu) */

    /* welcome greeting: a file preloaded at channel rate, dropped into the playout the moment
     * the ready-gate opens so it leads the agent's first words (see the ready-announce block) */
    /* transport timers, in milliseconds as es_ws_opts_t takes them (0 = default, <0 = off) */
    int              connect_timeout_ms;    /* connect_timeout= / EARSHOT_CONNECT_TIMEOUT */
    int              liveness_ms;           /* liveness=       / EARSHOT_LIVENESS */
    int              ping_ms;               /* ping=           / EARSHOT_PING */
    int              reconnect_max;         /* reconnect_max=      / EARSHOT_RECONNECT_MAX (attempts, 0 = no limit) */
    int              reconnect_deadline_ms; /* reconnect_deadline= / EARSHOT_RECONNECT_DEADLINE (seconds) */
    unsigned         connects;              /* connections established so far (ws service thread) */

    char             greeting_path[256];    /* greeting audio file (greeting= / EARSHOT_GREETING) */
    int16_t         *greeting_pcm;          /* preloaded greeting, L16 mono @ chan_rate (pool-owned) */
    size_t           greeting_samples;      /* samples in greeting_pcm (0 = no greeting) */
    switch_bool_t    greeting_done;         /* already injected into play_buf */

    /* uuid_audio_stream compat (mod_audio_stream dialect): mirror lifecycle events under the
     * mod_audio_stream::* names and send the controller's metadata as the first text frame */
    switch_bool_t    compat_mas;
    switch_bool_t    compat_files;          /* compat: write agent audio to files and announce them, play nothing */
    char             compat_metadata[2048];

    /* metrics counters (tx = media thread; rx/drops = ws thread; racy reads are fine for stats) */
    uint64_t         tx_frames, tx_bytes;   /* caller -> agent */
    uint64_t         rx_frames, rx_bytes;   /* agent -> caller */
    uint64_t         play_drops;            /* agent frames dropped when the play buffer was full */
    uint64_t         commands;              /* control-channel commands executed */
    switch_time_t    start_time;            /* stream start (µs) for duration */
    switch_time_t    last_metrics;          /* last periodic metrics emit (µs) */
    int              metrics_interval;      /* seconds between earshot::metrics events (0 = off) */

    /* latency KPIs */
    switch_bool_t    first_audio_seen;
    uint64_t         first_audio_ms;        /* start -> first agent audio frame */
    es_turn_t        turn;          /* the caller's wait per turn (needs VAD); guarded by play_mutex */
} es_stream_t;

/* --------------------------------------------------------------------------
 * Helpers
 * -------------------------------------------------------------------------- */

/* Every stream that has a media bug attached, across all channels. The module cannot be
 * unloaded from under them: the bug callbacks are this module's code and each stream holds
 * a transport handle that the unload frees. Shutdown walks this list and stops each stream
 * first (es_stop_all_streams). A stream is on the list from the moment its bug is attached
 * until its CLOSE callback has finished with the transport. */
static switch_mutex_t *g_live_mu;
static es_stream_t    *g_live;

static void es_live_add(es_stream_t *st)
{
    switch_mutex_lock(g_live_mu);
    st->live_next = g_live; g_live = st;
    switch_mutex_unlock(g_live_mu);
}

static void es_live_remove(es_stream_t *st)
{
    es_stream_t **pp;
    switch_mutex_lock(g_live_mu);
    for (pp = &g_live; *pp; pp = &(*pp)->live_next)
        if (*pp == st) { *pp = st->live_next; st->live_next = NULL; break; }
    switch_mutex_unlock(g_live_mu);
}

/* The stream's URL in a form that can go into an event, a log line or an API reply: the
 * query string and any user:password are removed, and for vapi, whose per-call URL is the
 * credential, the path as well. Events are copied to every ESL listener and into logs. */
static const char *es_url_for_display(es_stream_t *st, char *out, size_t olen)
{
    es_url_redact(st->url, st->proto == ES_PROTO_VAPI, out, olen);
    return out;
}

/* Fire an earshot:: custom event carrying the channel uuid (+ optional body). */
static void es_fire_event(switch_core_session_t *session, const char *subclass,
                          const char *key, const char *val)
{
    switch_event_t *event = NULL;
    switch_channel_t *channel = switch_core_session_get_channel(session);

    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, subclass) != SWITCH_STATUS_SUCCESS) {
        return;
    }
    switch_channel_event_set_data(channel, event);           /* adds Unique-ID, etc. */
    if (key && val) {
        switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, key, val);
    }
    switch_event_fire(&event);
}

/* A connection event of one stream. On top of the channel data it names the stream and its
 * protocol, so a listener can keep count per stream on a call that runs several. */
static void es_fire_stream_event(switch_core_session_t *session, const char *subclass, const char *stream_id,
                                 const char *proto, const char *key, const char *val)
{
    switch_event_t *event = NULL;
    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, subclass) != SWITCH_STATUS_SUCCESS) return;
    switch_channel_event_set_data(switch_core_session_get_channel(session), event);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "stream-id", stream_id);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "proto", proto);
    if (key && val) switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, key, val);
    switch_event_fire(&event);
}

/* A moment (µs, as switch_micro_time_now gives it) as milliseconds from the stream's start. */
static uint64_t es_stream_ms(const es_stream_t *st, int64_t at_us)
{
    return (at_us > 0 && st->start_time && at_us > (int64_t) st->start_time)
         ? (uint64_t) (at_us - (int64_t) st->start_time) / 1000 : 0;
}

/* earshot::turn: the agent answered; how long the caller waited for it. */
static void es_fire_turn(switch_core_session_t *session, es_stream_t *st, const es_turn_result_t *r)
{
    switch_event_t *event = NULL;
    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, EARSHOT_EVENT_TURN) != SWITCH_STATUS_SUCCESS) return;
    switch_channel_event_set_data(switch_core_session_get_channel(session), event);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "corr", st->corr);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "stream-id", st->id[0] ? st->id : "default");
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "turn",        "%" SWITCH_UINT64_T_FMT, (uint64_t) r->n);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "response-ms", "%" SWITCH_UINT64_T_FMT, (uint64_t) r->response_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "speech-ms",   "%" SWITCH_UINT64_T_FMT, (uint64_t) r->speech_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "at-ms",       "%" SWITCH_UINT64_T_FMT, es_stream_ms(st, r->caller_end));
    switch_event_fire(&event);
}

/* Fire an earshot::metrics event with the current counters (frames/bytes/drops/ws). */
/* `final` marks the snapshot taken as the stream closes: the one a collector should count a
 * finished stream by (the periodic and on-demand ones carry the same running totals). */
static void es_fire_metrics(switch_core_session_t *session, es_stream_t *st, int final)
{
    switch_event_t *event = NULL;
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_ws_stats_t ws;
    uint64_t dur_ms;

    es_ws_get_stats(st->ws, &ws);
    dur_ms = st->start_time ? (uint64_t)(switch_micro_time_now() - st->start_time) / 1000 : 0;

    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, EARSHOT_EVENT_METRICS) != SWITCH_STATUS_SUCCESS)
        return;
    switch_channel_event_set_data(channel, event);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "corr", st->corr);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "stream-id", st->id[0] ? st->id : "default");
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "proto", es_proto_name(st->proto));
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "tx-frames",      "%" SWITCH_UINT64_T_FMT, st->tx_frames);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "tx-bytes",       "%" SWITCH_UINT64_T_FMT, st->tx_bytes);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "rx-frames",      "%" SWITCH_UINT64_T_FMT, st->rx_frames);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "rx-bytes",       "%" SWITCH_UINT64_T_FMT, st->rx_bytes);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "play-drops",     "%" SWITCH_UINT64_T_FMT, st->play_drops);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "commands",       "%" SWITCH_UINT64_T_FMT, st->commands);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "speech-starts",   "%" SWITCH_UINT64_T_FMT, st->speech_starts);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "barges",          "%" SWITCH_UINT64_T_FMT, st->barges);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "talking",         "%d", st->talking);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "dtmf",            "%" SWITCH_UINT64_T_FMT, st->dtmf_count);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "masking",         "%d", ES_LOAD(st->masking));
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "play-buffered",  "%u",
                            st->play_buf ? (unsigned) switch_buffer_inuse(st->play_buf) : 0);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "ws-connected",   "%d", ws.connected);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "ws-reconnects",  "%u", ws.reconnects);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "ws-queue-drops", "%" SWITCH_UINT64_T_FMT, ws.queue_drops);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "ws-rtt-ms",      "%ld", ws.rtt_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "first-audio-ms", "%" SWITCH_UINT64_T_FMT, st->first_audio_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "response-ms",    "%" SWITCH_UINT64_T_FMT, st->turn.last_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "response-ms-max","%" SWITCH_UINT64_T_FMT, st->turn.max_ms);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "turns",          "%" SWITCH_UINT64_T_FMT, st->turn.turns);
    /* where in the stream the slowest turn was (ms from its start to the caller's last sound),
     * how often the caller stopped with the agent still talking, and how long a caller who
     * has had no answer has been waiting: on the final event, the wait they gave up on */
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "response-max-at-ms", "%" SWITCH_UINT64_T_FMT,
                            es_stream_ms(st, st->turn.max_end));
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "overlaps",       "%" SWITCH_UINT64_T_FMT, st->turn.overlaps);
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "waiting-ms",     "%" SWITCH_UINT64_T_FMT,
                            es_turn_waiting_ms(&st->turn, switch_micro_time_now()));
    switch_event_add_header(event, SWITCH_STACK_BOTTOM, "duration-ms",    "%" SWITCH_UINT64_T_FMT, dur_ms);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "final", final ? "true" : "false");
    switch_event_fire(&event);
}

/* Fade the queued playback out over ~fade_ms instead of a hard cut, so barge-in doesn't click.
 * Keeps the immediate next fade_ms of audio, ramps it 1->0, drops everything after. Caller holds
 * play_mutex. */
static void es_fade_out(switch_buffer_t *buf, int fade_ms, int rate)
{
    int16_t tmp[ES_FADE_MAX_SAMPLES];
    size_t have = switch_buffer_inuse(buf);
    size_t n = (size_t) fade_ms * (rate > 0 ? rate : 8000) / 1000;
    if (n > ES_FADE_MAX_SAMPLES) n = ES_FADE_MAX_SAMPLES;
    if (n * 2 > have) n = have / 2;
    if (n == 0) { switch_buffer_zero(buf); return; }
    switch_buffer_read(buf, tmp, n * 2);   /* pull the immediate next audio out */
    switch_buffer_zero(buf);               /* drop everything queued after the fade tail */
    for (size_t i = 0; i < n; i++)         /* linear ramp 1.0 -> 0.0 across the tail */
        tmp[i] = (int16_t) ((int32_t) tmp[i] * (int32_t) (n - i) / (int32_t) n);
    switch_buffer_write(buf, tmp, n * 2);  /* the caller now hears a fade to silence, not a cut */
}

/* Discard queued agent audio (play_mutex held), keeping the fade tail if one was written.
 * The marks pinned to the discarded audio become due at once: Twilio reports cleared marks
 * too, and an agent waiting on one must not wait forever. */
static void es_play_discard_locked(es_stream_t *st, int fade)
{
    if (!st->play_buf) return;             /* read-only fork, or already torn down */
    if (fade) es_fade_out(st->play_buf, st->barge_fade_ms, st->chan_rate);
    else      switch_buffer_zero(st->play_buf);
    st->play_out = st->play_in - switch_buffer_inuse(st->play_buf);
    ES_STORE(st->play_last, 0);            /* the caller interrupted: no silence hangover */
}

/* Interrupt the agent: fade or hard-cut the queued playback per barge_fade_ms. */
static void es_barge_now(es_stream_t *st)
{
    int had;
    if (!st->play_mutex) return;
    switch_mutex_lock(st->play_mutex);     /* play_buf is looked at under the lock CLOSE destroys it under */
    had = st->play_buf != NULL;
    es_play_discard_locked(st, st->barge_fade_ms > 0);
    switch_mutex_unlock(st->play_mutex);
    if (had) st->barges++;
}

/* Remove a stream from its channel's list (no-op if there is no list or it is not on it). */
static void es_chan_unlink(switch_channel_t *channel, es_stream_t *st)
{
    es_chan_t *ch = (es_chan_t *) switch_channel_get_private(channel, EARSHOT_CHAN_KEY);
    es_stream_t **pp;
    if (!ch) return;
    switch_mutex_lock(ch->mu);
    for (pp = &ch->head; *pp; pp = &(*pp)->chan_next)
        if (*pp == st) { *pp = st->chan_next; break; }
    switch_mutex_unlock(ch->mu);
}

/* PCI masking is a property of the call, not of one stream: a fan-out transcription or
 * supervisor stream must go quiet too, or the card number leaks through the side door. */
static void es_mask_channel(switch_core_session_t *session, switch_bool_t on, const char *who)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_chan_t *ch = (es_chan_t *) switch_channel_get_private(channel, EARSHOT_CHAN_KEY);
    int n = 0;
    if (ch) {
        es_stream_t *s;
        switch_mutex_lock(ch->mu);
        for (s = ch->head; s; s = s->chan_next) { ES_STORE(s->masking, on); n++; }
        switch_channel_set_variable(channel, "earshot_masking", on ? "true" : "false");   /* under ch->mu: a
                                                 stream starting now sees either the sweep or the variable */
        switch_mutex_unlock(ch->mu);
    } else {
        switch_channel_set_variable(channel, "earshot_masking", on ? "true" : "false");
    }
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "earshot: masking %s (%s, %d stream%s)\n",
                      on ? "ON" : "OFF", who, n, n == 1 ? "" : "s");
}

/* Caller DTMF hook: capture digits -> earshot::dtmf + forward to the agent. During a
 * masking window the digit is suppressed from the agent (audit event carries no digit).
 * Always returns SUCCESS so the digit still reaches FreeSWITCH (a secure collector/dialplan). */
static switch_status_t es_dtmf_hook(switch_core_session_t *session, const switch_dtmf_t *dtmf,
                                    switch_dtmf_direction_t direction)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_stream_t *st = (es_stream_t *) switch_channel_get_private(channel, EARSHOT_BUG_NAME);
    char d[2];
    if (!st || direction != SWITCH_DTMF_RECV) return SWITCH_STATUS_SUCCESS;
    /* The hook runs on the session thread, CLOSE on whichever thread removed the media
     * bug: hold the life lock so the stream cannot be torn down under this digit. */
    switch_mutex_lock(st->cmd_ws_mutex);
    if (st->closed) { switch_mutex_unlock(st->cmd_ws_mutex); return SWITCH_STATUS_SUCCESS; }
    st->dtmf_count++;
    if (ES_LOAD(st->masking)) {
        es_fire_event(session, EARSHOT_EVENT_DTMF, "masked", "true");   /* audit only, digit redacted */
    } else if (st->dtmf_on) {
        d[0] = dtmf->digit; d[1] = 0;
        es_fire_event(session, EARSHOT_EVENT_DTMF, "digit", d);
        if (st->ws && !ES_LOAD(st->paused)) es_proto_send_dtmf(st->proto_ctx, st->ws, d);   /* paused: nothing to the agent */
    }
    /* barge on caller DTMF (interruptible=dtmf|any), but not during a card-entry masking window
     * and not while paused (the held agent audio must survive the pause) */
    if (!ES_LOAD(st->masking) && !ES_LOAD(st->paused) && (st->barge == ES_BARGE_DTMF || st->barge == ES_BARGE_ANY))
        es_barge_now(st);
    switch_mutex_unlock(st->cmd_ws_mutex);
    return SWITCH_STATUS_SUCCESS;
}

/* Per-stream channel-private key: the default (unnamed) stream keeps EARSHOT_BUG_NAME for
 * back-compat; named fan-out streams use "earshot_<id>". */
static const char *es_privkey(switch_core_session_t *session, const char *id)
{
    if (!id || !id[0]) return EARSHOT_BUG_NAME;
    return switch_core_session_sprintf(session, EARSHOT_BUG_NAME "_%s", id);
}

/* Parse one key=value option into the stream config. Returns SWITCH_TRUE if consumed. */
/* A timer option in seconds ("30", "2.5") as the milliseconds es_ws_opts_t takes; "off",
 * "false", "no" or "0" switch the timer off (-1) where it can be (liveness only: the
 * transport falls back to its default for the others); anything unreadable keeps the
 * default (0). Capped so the multiplication cannot overflow. */
static int es_timer_ms(const char *val)
{
    double secs;
    char *end = NULL;
    if (zstr(val)) return 0;
    if (!strcasecmp(val, "off") || !strcasecmp(val, "false") || !strcasecmp(val, "no")) return -1;
    secs = strtod(val, &end);
    if (end == val || secs < 0) return 0;
    if (secs == 0) return -1;
    if (secs > 86400) secs = 86400;
    return (int) (secs * 1000.0 + 0.5);
}

static switch_bool_t es_apply_option(es_stream_t *st, const char *kv)
{
    char key[64];
    const char *val = es_opt_split(kv, key, sizeof key);   /* a key longer than the buffer is cut, never overruns it */
    if (!val) return SWITCH_FALSE;

    if (!strcasecmp(key, "codec")) {
        st->codec = es_codec_from_name(val);   /* es_codec.h */
    } else if (!strcasecmp(key, "rate")) {
        st->rate = atoi(val);
    } else if (!strcasecmp(key, "opus_bitrate")) {
        st->opus_bitrate = atoi(val);
    } else if (!strcasecmp(key, "opus_frame")) {
        st->opus_frame = atoi(val);
    } else if (!strcasecmp(key, "dir")) {
        st->dir = !strcasecmp(val, "in") ? ES_DIR_IN :
                  !strcasecmp(val, "out") ? ES_DIR_OUT : ES_DIR_BOTH;
    } else if (!strcasecmp(key, "proto")) {
        st->proto = es_proto_from_name(val);
    } else if (!strcasecmp(key, "ready")) {
        st->ready_mode = !strcasecmp(val, "connect") ? ES_READY_CONNECT :
                         !strcasecmp(val, "manual")  ? ES_READY_MANUAL : ES_READY_FIRSTFRAME;
    } else if (!strcasecmp(key, "vad")) {
        st->vad_on = (switch_bool_t) switch_true(val);
    } else if (!strcasecmp(key, "vad_mode")) {
        st->vad_mode = atoi(val);                /* -1 native, 0..3 fvad aggressiveness */
    } else if (!strcasecmp(key, "vad_voice_ms")) {
        st->vad_voice_ms = atoi(val);            /* speech duration before speech_started */
    } else if (!strcasecmp(key, "vad_silence_ms")) {
        st->vad_silence_ms = atoi(val);          /* silence (endpoint) before speech_stopped */
    } else if (!strcasecmp(key, "vad_thresh")) {
        st->vad_thresh = atoi(val);              /* energy threshold */
    } else if (!strcasecmp(key, "vad_barge")) {
        st->vad_barge = (switch_bool_t) switch_true(val);   /* back-compat alias for interruptible=speech */
        if (st->vad_barge && !st->barge_explicit) st->barge = ES_BARGE_SPEECH;
    } else if (!strcasecmp(key, "interruptible")) {         /* what interrupts the agent */
        st->barge = !strcasecmp(val, "any")    ? ES_BARGE_ANY    :
                    !strcasecmp(val, "dtmf")   ? ES_BARGE_DTMF   :
                    !strcasecmp(val, "speech") ? ES_BARGE_SPEECH : ES_BARGE_NONE;
        st->barge_explicit = SWITCH_TRUE;
    } else if (!strcasecmp(key, "ignore_backchannel")) {   /* drop short "yeah/okay" — require sustained speech */
        if (switch_true(val) && st->barge_min_ms <= 0) st->barge_min_ms = 300;
    } else if (!strcasecmp(key, "sensitivity")) {          /* preset for the sustained-speech gate */
        st->barge_min_ms = !strcasecmp(val, "high") ? 150 : !strcasecmp(val, "low") ? 600 : 300;
    } else if (!strcasecmp(key, "barge_min_ms")) {
        st->barge_min_ms = atoi(val);                      /* sustained speech before a barge (0 = immediate) */
    } else if (!strcasecmp(key, "barge_fade_ms")) {
        st->barge_fade_ms = atoi(val);                     /* fade playback out this long vs a hard cut */
    } else if (!strcasecmp(key, "vad_notify")) {
        st->vad_notify = (switch_bool_t) switch_true(val);  /* send turn JSON to the agent */
    } else if (!strcasecmp(key, "dtmf")) {
        st->dtmf_on = (switch_bool_t) switch_true(val);         /* capture + forward caller DTMF */
    } else if (!strcasecmp(key, "mask")) {
        st->masking = (switch_bool_t) switch_true(val);         /* start in a masking window */
    } else if (!strcasecmp(key, "commands")) {
        if (switch_true(val)) {                                 /* commands=true: all actions (back-compat) */
            st->allow_commands = SWITCH_TRUE;
            st->cmd_allow_all  = SWITCH_TRUE;
        } else if (val && *val && strcasecmp(val, "false") && strcasecmp(val, "off") &&
                   strcasecmp(val, "no") && strcasecmp(val, "0")) {   /* commands=play,hangup: only these */
            st->allow_commands = SWITCH_TRUE;
            st->cmd_allow_all  = SWITCH_FALSE;
            switch_copy_string(st->cmd_allow, val, sizeof st->cmd_allow);
        } else {
            st->allow_commands = SWITCH_FALSE;                  /* commands=false / off / absent */
        }
    } else if (!strcasecmp(key, "setvars")) {
        switch_copy_string(st->setvar_allow, val, sizeof st->setvar_allow); /* setvar name allowlist */
    } else if (!strcasecmp(key, "dialplans")) {
        switch_copy_string(st->dialplan_allow, val, sizeof st->dialplan_allow);
    } else if (!strcasecmp(key, "record_dir")) {
        switch_copy_string(st->record_dirs, val, sizeof st->record_dirs);
    } else if (!strcasecmp(key, "media_schemes")) {
        switch_copy_string(st->media_schemes, val, sizeof st->media_schemes);
    } else if (!strcasecmp(key, "metrics")) {
        st->metrics_interval = atoi(val);       /* seconds between earshot::metrics events */
    } else if (!strcasecmp(key, "id")) {
        if (strcasecmp(val, "default")) switch_copy_string(st->id, val, sizeof st->id);  /* fan-out stream id */
    } else if (!strcasecmp(key, "corr")) {
        switch_copy_string(st->corr, val, sizeof st->corr);
    } else if (!strcasecmp(key, "auth")) {
        switch_copy_string(st->auth, val, sizeof st->auth);
    } else if (!strcasecmp(key, "connect_timeout")) {
        st->connect_timeout_ms = es_timer_ms(val);
    } else if (!strcasecmp(key, "liveness")) {
        st->liveness_ms = es_timer_ms(val);
    } else if (!strcasecmp(key, "ping")) {
        st->ping_ms = es_timer_ms(val);
    } else if (!strcasecmp(key, "reconnect_max")) {
        st->reconnect_max = atoi(val) > 0 ? atoi(val) : 0;
    } else if (!strcasecmp(key, "reconnect_deadline")) {
        st->reconnect_deadline_ms = es_timer_ms(val) > 0 ? es_timer_ms(val) : 0;
    } else if (!strcasecmp(key, "greeting")) {
        switch_copy_string(st->greeting_path, val, sizeof st->greeting_path);  /* path w/o spaces; else EARSHOT_GREETING */
    } else {
        return SWITCH_FALSE;
    }
    return SWITCH_TRUE;
}

/* Preload the welcome-greeting file into a channel-rate L16 mono buffer (pool-owned), so the
 * ready-announce block can drop it into the playout without any file I/O on the media thread.
 * The core file layer resamples to chan_rate for us. Bounded by ES_GREETING_MAX_MS; any error
 * just leaves greeting_samples == 0 and the greeting is skipped. */
static void es_greeting_load(es_stream_t *st, switch_memory_pool_t *pool, const char *path, int rate)
{
    switch_file_handle_t fh = { 0 };
    size_t cap, n = 0;
    int16_t *buf;
    if (!path || !path[0] || rate <= 0) return;
    if (switch_core_file_open(&fh, path, 1, (uint32_t) rate,
            SWITCH_FILE_FLAG_READ | SWITCH_FILE_DATA_SHORT, pool) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
            "earshot: greeting '%s' could not be opened; continuing without it\n", path);
        return;
    }
    cap = (size_t) rate * ES_GREETING_MAX_MS / 1000;          /* sample cap (mono) */
    buf = switch_core_alloc(pool, cap * sizeof(int16_t));
    while (buf && n < cap) {
        switch_size_t got = cap - n;                          /* samples to read this pass */
        if (switch_core_file_read(&fh, buf + n, &got) != SWITCH_STATUS_SUCCESS || got == 0) break;
        n += got;
    }
    switch_core_file_close(&fh);
    if (buf && n) { st->greeting_pcm = buf; st->greeting_samples = n; }
}

/* Drop the welcome greeting into the playout exactly once, ahead of any agent audio. Called from
 * whichever thread opens the ready-gate — the WS thread on the first agent frame (before that
 * frame is written) or the media thread at ready-announce (if the agent is still silent) — so the
 * greeting always leads regardless of ready= mode. play_mutex + greeting_done keep it once. */
static void es_greeting_emit(es_stream_t *st)
{
    if (!st->greeting_pcm || !st->play_buf) return;
    switch_mutex_lock(st->play_mutex);
    if (!st->greeting_done) {
        /* counted in play_in like agent audio, so marks and discards stay in step
         * (switch_buffer_write returns the bytes IN USE, not the bytes written) */
        if (switch_buffer_write(st->play_buf, st->greeting_pcm, st->greeting_samples * 2))
            st->play_in += st->greeting_samples * 2;
        st->greeting_done = SWITCH_TRUE;
    }
    switch_mutex_unlock(st->play_mutex);
}

/* ---- protocol sink: decoded inbound messages land here (es_ws thread) --- */
/* agent audio -> playback buffer, gated by the ready-gate + a ~2 s backlog cap. */
static void es_sink_audio(void *user, const int16_t *pcm, size_t nsamples)
{
    es_stream_t *st = (es_stream_t *) user;
    st->rx_frames++;
    st->rx_bytes += nsamples * 2;
    if (!st->first_audio_seen) {                 /* time-to-first-audio */
        st->first_audio_seen = SWITCH_TRUE;
        if (st->start_time) st->first_audio_ms = (uint64_t)(switch_micro_time_now() - st->start_time) / 1000;
        if (!st->first_audio_ms) st->first_audio_ms = 1;   /* 0 means "no audio yet"; under 1 ms is still audio */
    }
    if (!ES_LOAD(st->ready)) {
        /* first-frame gate opens here; connect/manual gates are opened elsewhere */
        if (st->ready_mode == ES_READY_FIRSTFRAME) ES_STORE(st->ready, SWITCH_TRUE);
        else return;                       /* manual/connect not yet ready -> drop */
    }
    if (!st->play_buf) return;
    es_greeting_emit(st);                  /* greeting leads: emitted before this first agent audio */
    switch_mutex_lock(st->play_mutex);
    /* The cap must hold an ENTIRE agent response, not just a jitter cushion: realtime
     * vendors (OpenAI GA especially) deliver a full answer several times faster than
     * realtime, so a small cap chops every long reply ~2s in — heard as mingled /
     * overlapped fragments (drops counted, audibly confirmed on a live phone test).
     * 2MB = ~130s @8k L16 / ~65s @16k. Barge-in flush still empties it instantly,
     * and the cap still bounds a stuck playback. */
    if (switch_buffer_inuse(st->play_buf) < ES_PLAY_BUF_MAX) {
        if (switch_buffer_write(st->play_buf, pcm, nsamples * 2)) st->play_in += nsamples * 2;  /* returns bytes in use */
    }
    else
        st->play_drops++;                  /* playback isn't draining: drop new agent audio */
    switch_mutex_unlock(st->play_mutex);
}

/* barge-in: drop any queued agent audio immediately (native clear / twilio clear). */
/* A non-audio JSON message from the agent (control: pickCall / clear / transfer ...).
 * Surfaced as mod_audio_stream::json with the text in both a JSON header and the body,
 * which is how amigniter/mod_audio_stream delivers it and what controllers parse. */
static void es_sink_json(void *user, const char *text)
{
    es_stream_t *st = (es_stream_t *) user;
    switch_event_t *event = NULL;
    if (!st || !st->compat_mas || !st->session || !text) return;
    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, MAS_EVENT_JSON) != SWITCH_STATUS_SUCCESS) return;
    switch_channel_event_set_data(switch_core_session_get_channel(st->session), event);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "JSON", text);
    switch_event_add_body(event, "%s", text);
    switch_event_fire(&event);
}

/* mod_audio_stream dialect, file playback: a block of agent audio is in a file and something
 * else is to play it. The event is the community module's, body and all. */
static void es_sink_play_file(void *user, const char *json)
{
    es_stream_t *st = (es_stream_t *) user;
    switch_event_t *event = NULL;
    if (!st || !st->session || !json) return;
    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, MAS_EVENT_PLAY) != SWITCH_STATUS_SUCCESS) return;
    switch_channel_event_set_data(switch_core_session_get_channel(st->session), event);
    switch_event_add_body(event, "%s", json);
    switch_event_fire(&event);
}

static void es_sink_clear(void *user)
{
    es_stream_t *st = (es_stream_t *) user;
    if (st->play_buf) {
        switch_mutex_lock(st->play_mutex);
        es_play_discard_locked(st, 0);
        switch_mutex_unlock(st->play_mutex);
    }
}

/* twilio mark from the agent: remember it; echo back once the audio before it drains. */
static void es_sink_mark(void *user, const char *name)
{
    es_stream_t *st = (es_stream_t *) user;
    es_mark_t *m;
    size_t n;
    uint64_t at;
    if (!name || !st->play_mutex || !st->play_buf) return;   /* a read-only fork plays nothing: no marks */
    n = strlen(name);
    m = malloc(sizeof(*m) + n + 1);        /* freed when echoed (WRITE_REPLACE) or at CLOSE */
    if (!m) return;
    memcpy(m->name, name, n + 1);
    m->next = NULL;
    switch_mutex_lock(st->play_mutex);
    if (st->marks_n >= ES_MARKS_MAX) {     /* agent is flooding marks: keep the list bounded */
        switch_mutex_unlock(st->play_mutex);
        free(m);
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "earshot: mark '%s' dropped (%d pending)\n", name, ES_MARKS_MAX);
        return;
    }
    at = m->at = st->play_in;              /* due once everything queued so far has played */
    if (st->marks_tail) st->marks_tail->next = m; else st->marks_head = m;
    st->marks_tail = m;
    st->marks_n++;
    switch_mutex_unlock(st->play_mutex);   /* m may be echoed and freed from here on: use the copy */
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "earshot: queued mark '%s' at byte %" SWITCH_UINT64_T_FMT "\n", name, at);
}

/* Detach the marks whose audio has played or was discarded. play_mutex held. A remnant
 * smaller than one frame never plays on its own (WRITE_REPLACE only pulls whole frames),
 * so for marks it counts as drained, as 0.4.0 did; otherwise a mark after an utterance
 * that is not a multiple of the frame size would wait for the next utterance. */
static es_mark_t *es_marks_due_locked(es_stream_t *st, switch_size_t frame_bytes)
{
    es_mark_t *due = NULL, **tail = &due;
    switch_size_t left = switch_buffer_inuse(st->play_buf);
    uint64_t drained = st->play_out + (left < frame_bytes ? left : 0);
    while (st->marks_head && st->marks_head->at <= drained) {
        es_mark_t *m = st->marks_head;
        st->marks_head = m->next;
        if (!st->marks_head) st->marks_tail = NULL;
        st->marks_n--;
        m->next = NULL; *tail = m; tail = &m->next;
    }
    return due;
}

/* agent-signalled DTMF (e.g. Deepgram): the caller's own DTMF is audited via earshot::dtmf on
 * the read path; DTMF the agent wants to *send* is a telephony action — use the control channel's
 * send_dtmf action rather than this inbound sink, which is intentionally a no-op. */
static void es_sink_dtmf(void *user, const char *digit) { (void) user; (void) digit; }

/* STT transcript (assemblyai) -> earshot::transcript {text, final, corr, stream-id}. Runs on the ws
 * thread; st->session is valid here (the service thread is muted + joined before st is freed, same
 * as es_on_ws_event). is_final marks an end-of-turn result; partials arrive with final=false. */
static void es_sink_transcript(void *user, const char *text, int is_final)
{
    es_stream_t *st = (es_stream_t *) user;
    switch_event_t *event = NULL;
    if (!st->session || !text || !*text) return;
    if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, EARSHOT_EVENT_TRANSCRIPT) != SWITCH_STATUS_SUCCESS)
        return;
    /* Correlate by uuid + corr only. Transcripts are high-frequency (partials fire many times a
     * second), so we deliberately skip switch_channel_event_set_data()'s full channel-variable copy
     * per event — that keeps the event bus cheap under load. */
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Unique-ID", switch_core_session_get_uuid(st->session));
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "corr", st->corr);
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "stream-id", st->id[0] ? st->id : "default");
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "final", is_final ? "true" : "false");
    switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "text", text);
    switch_event_fire(&event);
}

/* Comma-list membership (case-insensitive, whitespace-tolerant) for commands=<csv>. */
static int es_csv_has(const char *csv, const char *item)
{
    size_t il = item ? strlen(item) : 0;
    const char *p = csv;
    if (!il) return 0;
    while (p && *p) {
        size_t seg, t;
        while (*p == ',' || *p == ' ') p++;
        seg = strcspn(p, ",");
        t = seg;
        while (t && p[t - 1] == ' ') t--;                 /* trim trailing spaces in the segment */
        if (t == il && !strncasecmp(p, item, il)) return 1;
        p += seg;
        if (*p == ',') p++;
    }
    return 0;
}

/* Whether this stream's commands= grant permits a given action. Note this is authorization
 * (which action), NOT argument safety — the argument validation lives in es_dispatch_command
 * (es_cmdguard), because the uuid_* whitelist is not a security boundary on its own. */
static int es_action_permitted(es_stream_t *st, const char *action)
{
    if (!st->allow_commands) return 0;
    if (st->cmd_allow_all)   return 1;
    return action && es_csv_has(st->cmd_allow, action);
}

/* ---- control-channel command worker pool ------------------------------------
 * switch_api_execute (uuid_transfer/bridge/record/broadcast, ...) can block, and
 * es_sink_command runs on the SHARED es_ws pool service thread that drives many
 * streams. Running a blocking API there stalls audio for every co-located call.
 * So blocking APIs are handed to a small worker pool; the service thread only
 * copies the job and enqueues. Fast/stateful cases (permission errors, __mask__)
 * stay inline since they never block.
 *
 * Each worker owns its own queue and a job is routed by channel-uuid hash, so all
 * commands for one call land on the same worker and keep their submission order
 * (the old synchronous path was ordered) while different calls run in parallel. */
#define ES_CMD_WORKERS   4
#define ES_CMD_QUEUE_MAX 1024

typedef struct es_cmd_job {
    char uuid[64];        /* channel uuid: runs the API and re-locates the stream for the echo */
    char corr[256];       /* correlation id (audit) */
    char stream_id[64];   /* st->id, to rebuild the channel-private key for the echo */
    char action[64];
    char api[32];
    char cmd_id[256];     /* command id echoed back to the agent */
    char arg[1024];
} es_cmd_job_t;

typedef struct es_cmd_worker { switch_queue_t *q; switch_thread_t *thread; } es_cmd_worker_t;
static es_cmd_worker_t g_cmd_workers[ES_CMD_WORKERS];
static int             g_cmd_worker_n = 0;
static volatile int    g_cmd_shutdown = 0;   /* set at shutdown: workers drain-and-free without executing */
static es_cmd_job_t    g_cmd_stop;           /* sentinel pushed per queue to terminate its worker */

/* Route a call's commands to a stable worker so they stay ordered per call (djb2 over uuid). */
static int es_cmd_slot(const char *uuid)
{
    unsigned h = 5381;
    const unsigned char *p = (const unsigned char *) uuid;
    while (p && *p) h = ((h << 5) + h) + *p++;
    return (int) (h % (unsigned) g_cmd_worker_n);
}

/* Fire the earshot::command audit event. Not stream-bound (copied strings), so it is safe
 * to call from the worker after the owning stream may already have torn down. */
static void es_cmd_audit(const char *uuid, const char *corr, const char *action, const char *api,
                         const char *err, switch_status_t rc, const char *result)
{
    switch_event_t *ev = NULL;
    if (switch_event_create_subclass(&ev, SWITCH_EVENT_CUSTOM, EARSHOT_EVENT_COMMAND) != SWITCH_STATUS_SUCCESS)
        return;
    switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "Unique-ID", uuid ? uuid : "");
    switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "corr", corr ? corr : "");
    switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "action", action ? action : "");
    if (api) switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "api", api);
    switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "ok",
                                   (!err && rc == SWITCH_STATUS_SUCCESS) ? "true" : "false");
    if (err) switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "error", err);
    else if (result) switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "result", result);
    switch_event_fire(&ev);
}

/* Echo a command_result to the agent over the ws (es_ws_send_text only enqueues, so this is
 * thread-safe). Caller must hold a live reference to ws (inline: st alive; worker: session lock). */
static void es_cmd_echo(es_ws_t *ws, const char *id, const char *action, const char *err, switch_status_t rc)
{
    char resp[512];
    if (!ws) return;
    if (err)
        snprintf(resp, sizeof resp, "{\"type\":\"command_result\",\"id\":\"%s\",\"action\":\"%s\",\"ok\":false,\"error\":\"%s\"}",
                 id ? id : "", action ? action : "", err);
    else
        snprintf(resp, sizeof resp, "{\"type\":\"command_result\",\"id\":\"%s\",\"action\":\"%s\",\"ok\":%s}",
                 id ? id : "", action ? action : "", rc == SWITCH_STATUS_SUCCESS ? "true" : "false");
    es_ws_send_text(ws, resp, strlen(resp));
}

/* Worker side: run the (possibly blocking) API, then audit + echo. The owning stream may have
 * torn down while the API ran, so:
 *  - the audit event carries only copied strings (safe from any thread);
 *  - the echo re-locates the stream fresh: switch_core_session_locate pins the session pool (so
 *    st, which lives there, can't vanish), then st->cmd_ws_mutex fences the send against CLOSE's
 *    es_ws_destroy -- the ws is a heap object CLOSE frees independently of the session lock, so
 *    the read-lock alone does NOT make st->ws safe. If CLOSE already ran, st->ws is NULL -> skip.
 * A self-terminating command (hangup/transfer) tears its own call down, so by the time we relocate
 * the session is gone (or private cleared) and no command_result is echoed -- expected. */
/* The reason from an API's "-ERR <reason>" output, made safe to put inside a JSON string
 * (quotes, backslashes and control characters become spaces), or NULL when the API did not
 * report an error. */
static const char *es_api_error(const char *out, char *buf, size_t blen)
{
    size_t n = 0;
    if (!out || strncmp(out, "-ERR", 4)) return NULL;
    out += 4;
    while (*out == ' ') out++;
    for (; *out && *out != '\n' && *out != '\r' && n + 1 < blen; out++)
        buf[n++] = (*out == '"' || *out == '\\' || (unsigned char) *out < 0x20) ? ' ' : *out;
    while (n && buf[n - 1] == ' ') n--;
    buf[n] = '\0';
    return n ? buf : "failed";
}

static void es_cmd_run(es_cmd_job_t *j)
{
    switch_stream_handle_t stream = { 0 };
    switch_core_session_t *sess;
    switch_status_t rc;
    char errbuf[160];
    const char *err;
    SWITCH_STANDARD_STREAM(stream);
    rc = switch_api_execute(j->api, j->arg, NULL, &stream);
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "earshot command: %s %s -> %s\n",
                      j->api, j->arg, stream.data ? (char *) stream.data : "");
    /* Most uuid_* APIs return success from switch_api_execute and put the failure in their
     * output ("-ERR No such channel!"). The agent and the audit must see that as a failure. */
    err = es_api_error((const char *) stream.data, errbuf, sizeof errbuf);
    es_cmd_audit(j->uuid, j->corr, j->action, j->api, err, rc, (char *) stream.data);
    if ((sess = switch_core_session_locate(j->uuid))) {
        es_stream_t *st = (es_stream_t *) switch_channel_get_private(
                              switch_core_session_get_channel(sess), es_privkey(sess, j->stream_id));
        if (st) {
            switch_mutex_lock(st->cmd_ws_mutex);
            if (st->ws) es_cmd_echo(st->ws, j->cmd_id, j->action, err, rc);
            switch_mutex_unlock(st->cmd_ws_mutex);
        }
        switch_core_session_rwunlock(sess);
    }
    switch_safe_free(stream.data);
}

static void *SWITCH_THREAD_FUNC es_cmd_worker_thread(switch_thread_t *thread, void *obj)
{
    switch_queue_t *q = (switch_queue_t *) obj;
    void *popped;
    (void) thread;
    while (switch_queue_pop(q, &popped) == SWITCH_STATUS_SUCCESS) {
        es_cmd_job_t *j = (es_cmd_job_t *) popped;
        if (j == &g_cmd_stop) break;              /* shutdown sentinel */
        if (!j) continue;
        if (g_cmd_shutdown) { free(j); continue; } /* draining: free the rest without running APIs */
        es_cmd_run(j);
        free(j);
    }
    return NULL;
}

/* control channel: validate + dispatch a whitelisted uuid_* API. Runs on the SHARED es_ws pool
 * service thread, so the blocking part (switch_api_execute) is handed to the command worker pool
 * -- the service thread must never block, it drives many streams. Fast cases (permission errors,
 * blocked args, __mask__) are handled inline since they never block. Gated by commands=, per
 * action, with every argument already validated (es_cmdguard) before it can reach the API.
 * Note __mask__ applies inline and immediately -- deliberately, so the PCI mute takes effect with
 * lowest latency rather than queuing behind a slow uuid_bridge; it is therefore not ordered
 * against queued APIs the agent sent around it (queued APIs keep their order among themselves). */
static void es_sink_command(void *user, const char *action, const char *api, const char *arg, const char *id)
{
    es_stream_t *st = (es_stream_t *) user;
    es_cmd_job_t *j;

    if (!es_action_permitted(st, action)) {
        es_cmd_audit(st->uuid, st->corr, action, api, "disabled", SWITCH_STATUS_FALSE, NULL);
        es_cmd_echo(st->ws, id, action, "disabled", SWITCH_STATUS_FALSE);
        return;
    }
    if (!api) {   /* unrecognized action, or blocked by es_cmdguard (reason carried in arg) */
        const char *err = (arg && *arg) ? arg : "unsupported";
        es_cmd_audit(st->uuid, st->corr, action, NULL, err, SWITCH_STATUS_FALSE, NULL);
        es_cmd_echo(st->ws, id, action, err, SWITCH_STATUS_FALSE);
        return;
    }
    if (!strcasecmp(api, "__mask__")) {   /* earshot-internal, non-blocking: handle inline */
        st->commands++;
        es_mask_channel(st->session, (switch_bool_t) switch_true(arg), "agent");
        es_cmd_audit(st->uuid, st->corr, action, "__mask__", NULL, SWITCH_STATUS_SUCCESS, NULL);
        es_cmd_echo(st->ws, id, action, NULL, SWITCH_STATUS_SUCCESS);
        return;
    }

    /* a real uuid_* API may block -> hand it to the worker pool, keep this (service) thread free */
    if (g_cmd_worker_n <= 0 || !(j = (es_cmd_job_t *) malloc(sizeof *j))) {
        es_cmd_audit(st->uuid, st->corr, action, api, "unavailable", SWITCH_STATUS_FALSE, NULL);
        es_cmd_echo(st->ws, id, action, "unavailable", SWITCH_STATUS_FALSE);
        return;
    }
    switch_copy_string(j->uuid, st->uuid, sizeof j->uuid);
    switch_copy_string(j->corr, st->corr, sizeof j->corr);
    switch_copy_string(j->stream_id, st->id, sizeof j->stream_id);
    switch_copy_string(j->action, action ? action : "", sizeof j->action);
    switch_copy_string(j->api, api, sizeof j->api);
    switch_copy_string(j->arg, arg ? arg : "", sizeof j->arg);
    switch_copy_string(j->cmd_id, id ? id : "", sizeof j->cmd_id);
    if (switch_queue_trypush(g_cmd_workers[es_cmd_slot(st->uuid)].q, j) == SWITCH_STATUS_SUCCESS) {
        st->commands++;
    } else {                                   /* bounded queue: reject on overload rather than block */
        free(j);
        es_cmd_audit(st->uuid, st->corr, action, api, "busy", SWITCH_STATUS_FALSE, NULL);
        es_cmd_echo(st->ws, id, action, "busy", SWITCH_STATUS_FALSE);
    }
}

/* ---- WebSocket callbacks (run on the es_ws service thread) ------------- */
static void es_on_ws_event(void *user, int connected, int code, const char *reason)
{
    es_stream_t *st = (es_stream_t *) user;
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
                      "earshot ws %s: %s\n", connected ? "connected" : "closed", reason ? reason : "");
    if (connected) {
        /* (Re)send the proto preamble on EVERY (re)connect: a fresh WebSocket needs the
         * session handshake again (e.g. OpenAI session.update / Twilio start), otherwise a
         * reconnected agent is left unconfigured. */
        es_proto_send_start(st->proto_ctx, st->ws);
        /* mod_audio_stream sends the caller's metadata as the first text frame; agents
         * written for it (and their call records) expect call_id / caller / callee there. */
        if (st->compat_mas && st->compat_metadata[0])
            es_ws_send_text(st->ws, st->compat_metadata, strlen(st->compat_metadata));
        if (st->compat_mas && st->session) es_fire_event(st->session, MAS_EVENT_CONNECT, "status", "connected");
        if (st->ready_mode == ES_READY_CONNECT) ES_STORE(st->ready, SWITCH_TRUE);
        /* `connected` means what it says: the first time the handshake completes, not the
         * moment the stream was started. Later connections are `reconnected`, so an
         * application can tell "the agent is there" from "the agent came back". */
        if (st->session) {
            char shown[256];
            if (st->connects++ == 0)
                es_fire_stream_event(st->session, EARSHOT_EVENT_CONNECTED, st->id[0] ? st->id : "default", es_proto_name(st->proto), "url", es_url_for_display(st, shown, sizeof shown));
            else
                es_fire_stream_event(st->session, EARSHOT_EVENT_RECONNECTED, st->id[0] ? st->id : "default", es_proto_name(st->proto), "url", es_url_for_display(st, shown, sizeof shown));
        }
    } else if (st->session && code == ES_WS_GAVE_UP) {
        /* Reconnecting was abandoned (reconnect_max= / reconnect_deadline=). One terminal
         * error, and a channel variable the dialplan can branch on to fall back. */
        switch_channel_set_variable(switch_core_session_get_channel(st->session), "earshot_failed", "true");
        es_fire_stream_event(st->session, EARSHOT_EVENT_ERROR, st->id[0] ? st->id : "default", es_proto_name(st->proto), "reason", "gave_up");
        if (st->compat_mas) es_fire_event(st->session, MAS_EVENT_ERROR, "reason", "gave_up");
    } else if (st->session) {
        /* code < 0 = connect/handshake failure, otherwise a normal close (incl. reconnect churn).
         * Safe to fire from the ws service thread: es_ws_stop mutes further callbacks and
         * es_ws_destroy waits for the service thread to go quiescent before we free st. */
        es_fire_stream_event(st->session, code < 0 ? EARSHOT_EVENT_ERROR : EARSHOT_EVENT_DISCONNECTED, st->id[0] ? st->id : "default", es_proto_name(st->proto),
                      "reason", reason ? reason : "");
        if (st->compat_mas)
            es_fire_event(st->session, code < 0 ? MAS_EVENT_ERROR : MAS_EVENT_DISCONNECT,
                          "reason", reason ? reason : "");
    }
}

static void es_on_ws_binary(void *user, const void *data, size_t len)
{
    es_stream_t *st = (es_stream_t *) user;
    es_proto_on_binary(st->proto_ctx, data, len, &st->sink);
}

static void es_on_ws_text(void *user, const char *data, size_t len)
{
    es_stream_t *st = (es_stream_t *) user;
    es_proto_on_text(st->proto_ctx, data, len, &st->sink);
}

static switch_bool_t es_media_bug_cb(switch_media_bug_t *bug, void *user_data, switch_abc_type_t type)
{
    es_stream_t *st = (es_stream_t *) user_data;

    switch (type) {
    case SWITCH_ABC_TYPE_INIT:
        break;

    case SWITCH_ABC_TYPE_READ: {         /* caller audio -> agent (single read per cb) */
        uint8_t rbuf[SWITCH_RECOMMENDED_BUFFER_SIZE];
        switch_frame_t frame = { 0 };
        frame.data = rbuf;
        frame.buflen = sizeof(rbuf);
        if (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS && frame.datalen) {
            /* masking window (PCI): don't leak caller audio to the agent; `pause`: nothing
             * leaves the box until `resume` (mod_audio_stream semantics) */
            if (st->ws && es_ws_connected(st->ws)) {
                int sending = !ES_LOAD(st->masking) && !ES_LOAD(st->paused);
                if (sending) {
                    /* the proto adapter frames it (native binary / twilio media JSON) */
                    es_proto_send_audio(st->proto_ctx, st->ws, (const int16_t *) frame.data, frame.datalen / 2);
                    st->tx_frames++;
                    st->tx_bytes += frame.datalen;
                }
                /* a vendor that drops a silent connection is kept alive through a pause or mask */
                es_proto_tick(st->proto_ctx, st->ws, (long) (switch_micro_time_now() / 1000), sending);
            }
            /* module-side turn detection on the caller audio (independent of the agent) */
            if (st->vad) {
                switch_vad_state_t vs = switch_vad_process(st->vad, (int16_t *) frame.data, frame.datalen / 2);
                if (vs == SWITCH_VAD_STATE_START_TALKING && !st->talking) {
                    switch_core_session_t *s = switch_core_media_bug_get_session(bug);
                    st->talking = SWITCH_TRUE; st->speech_starts++;
                    if (st->play_mutex) {        /* the detector reports a start vad_voice_ms after it happened */
                        switch_mutex_lock(st->play_mutex);
                        es_turn_caller_started(&st->turn, (int64_t) switch_micro_time_now() - (int64_t) st->vad_voice_ms * 1000);
                        switch_mutex_unlock(st->play_mutex);
                    }
                    if (s) {
                        switch_channel_set_variable(switch_core_session_get_channel(s), "earshot_talking", "true");
                        es_fire_event(s, EARSHOT_EVENT_SPEECH_START, "corr", st->corr);
                    }
                    if ((st->barge == ES_BARGE_SPEECH || st->barge == ES_BARGE_ANY) && !ES_LOAD(st->paused)) {
                        if (st->barge_min_ms <= 0) {
                            es_barge_now(st);                    /* interrupt immediately */
                        } else {                                 /* defer: needs sustained speech (backchannel filter) */
                            st->barge_pending = SWITCH_TRUE;
                            /* Wait out the VAD's silence hangover on top of barge_min_ms: `talking` stays
                             * latched until vad_silence_ms of trailing silence, so a short backchannel's
                             * STOP_TALKING (which cancels barge_pending) must land first. Effective filter:
                             * a caller who keeps voicing past ~vad_voice_ms + barge_min_ms. */
                            st->barge_at = switch_micro_time_now()
                                         + (switch_time_t) (st->barge_min_ms + st->vad_silence_ms) * 1000;
                        }
                    }
                    if (st->vad_notify && st->ws) es_ws_send_text(st->ws, ES_TURN_START, strlen(ES_TURN_START));
                } else if (vs == SWITCH_VAD_STATE_STOP_TALKING && st->talking) {
                    switch_core_session_t *s = switch_core_media_bug_get_session(bug);
                    st->talking = SWITCH_FALSE;
                    st->barge_pending = SWITCH_FALSE;            /* speech ended before the gate -> it was a backchannel */
                    if (st->play_mutex) {        /* and a stop vad_silence_ms after the caller's last sound:
                                                  * the wait for the agent is counted from that sound */
                        switch_mutex_lock(st->play_mutex);
                        es_turn_caller_stopped(&st->turn, (int64_t) switch_micro_time_now() - (int64_t) st->vad_silence_ms * 1000);
                        switch_mutex_unlock(st->play_mutex);
                    }
                    if (s) {
                        switch_channel_set_variable(switch_core_session_get_channel(s), "earshot_talking", "false");
                        es_fire_event(s, EARSHOT_EVENT_SPEECH_STOP, "corr", st->corr);
                    }
                    if (st->vad_notify && st->ws) es_ws_send_text(st->ws, ES_TURN_STOP, strlen(ES_TURN_STOP));
                }
                /* deferred speech barge: fire once the caller sustains speech past barge_min_ms
                 * (short backchannels like "yeah/okay" stop first and never trip it) */
                if (st->barge_pending && st->talking && switch_micro_time_now() >= st->barge_at) {
                    es_barge_now(st);
                    st->barge_pending = SWITCH_FALSE;
                }
            }
        }
        /* announce the ready-gate exactly once, here on the media thread (valid session) */
        if (ES_LOAD(st->ready) && !st->ready_announced) {
            switch_core_session_t *s = switch_core_media_bug_get_session(bug);
            st->ready_announced = SWITCH_TRUE;
            es_greeting_emit(st);   /* covers the agent-still-silent case; no-op if already emitted */
            if (s) {
                switch_channel_set_variable(switch_core_session_get_channel(s), "earshot_ready", "true");
                es_fire_event(s, EARSHOT_EVENT_READY, "corr", st->corr);
            }
        }
        /* periodic metrics (metrics=<seconds> option) */
        if (st->metrics_interval > 0) {
            switch_time_t now = switch_micro_time_now();
            if (now - st->last_metrics >= (switch_time_t) st->metrics_interval * 1000000) {
                switch_core_session_t *s = switch_core_media_bug_get_session(bug);
                st->last_metrics = now;
                if (s) es_fire_metrics(s, st, 0);
            }
        }
        break;
    }

    case SWITCH_ABC_TYPE_WRITE_REPLACE: {   /* agent audio -> caller */
        /* MUST set a replace frame every time this fires (else FS derefs an unset
         * frame -> crash). Replace outbound audio with buffered agent audio when a
         * full frame is queued; otherwise hand FreeSWITCH's own frame back untouched. */
        switch_frame_t *frame = switch_core_media_bug_get_write_replace_frame(bug);
        if (frame && frame->data && frame->datalen && st->play_buf) {
            switch_size_t need = frame->datalen, got = 0;
            es_mark_t *due = NULL;
            switch_time_t now = switch_micro_time_now();
            es_turn_result_t turn;
            int turn_done = 0;
            switch_mutex_lock(st->play_mutex);
            if (!ES_LOAD(st->paused) && switch_buffer_inuse(st->play_buf) >= need) {
                got = switch_buffer_read(st->play_buf, frame->data, need);
                st->play_out += got;
            }
            /* the caller's wait is measured here, where the agent's audio enters the call:
             * received but not yet played, silence, or a background sound is not an answer */
            if (st->vad)
                turn_done = es_turn_agent_pcm(&st->turn, (int64_t) now, got ? (const int16_t *) frame->data : NULL,
                                              got / 2, frame->rate ? (int) frame->rate : st->chan_rate, &turn);
            due = es_marks_due_locked(st, need);
            switch_mutex_unlock(st->play_mutex);
            if (got == need) {
                ES_STORE(st->play_last, now);              /* agent audio replaces the frame */
            } else if (got) {                              /* cannot happen for a dynamic buffer; be safe */
                memset((uint8_t *) frame->data + got, 0, need - got);
                ES_STORE(st->play_last, now);
            } else if (ES_LOAD(st->play_last) && now - ES_LOAD(st->play_last) < ES_PLAY_HANGOVER_US) {
                /* between two chunks of one utterance: silence, not a blip of what is underneath */
                memset(frame->data, 0, need);
            }
            /* else: agent silent (or paused): leave the frame as FreeSWITCH built it, so ringback,
             * hold music or the far party keep flowing. Replacing it with zeros here muted the
             * controller's ringback until the agent's first word. */
            switch_core_media_bug_set_write_replace_frame(bug, frame);
            if (turn_done) {
                switch_core_session_t *s = switch_core_media_bug_get_session(bug);
                if (s) es_fire_turn(s, st, &turn);
            }
            /* Twilio marks: echo each one once the audio queued before it has played (or was
             * discarded by a flush), in order. */
            while (due) {
                es_mark_t *m = due; due = m->next;
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "earshot: echoing mark '%s'\n", m->name);
                if (st->ws) es_proto_send_mark(st->proto_ctx, st->ws, m->name);
                free(m);
            }
        }
        break;
    }

    case SWITCH_ABC_TYPE_CLOSE: {        /* single teardown path */
        switch_core_session_t *s = switch_core_media_bug_get_session(bug);
        if (s) {
            if (st->owns_dtmf_hook) switch_core_event_hook_remove_recv_dtmf(s, es_dtmf_hook);
            switch_channel_set_private(switch_core_session_get_channel(s), es_privkey(s, st->id), NULL);
            es_chan_unlink(switch_core_session_get_channel(s), st);
            es_fire_metrics(s, st, 1);   /* final snapshot while ws stats are still available */
        }
        /* From here to the end the life lock is held: an API verb, the DTMF hook or a
         * command worker that got hold of st before the private was cleared either
         * finished already or finds `closed` set and backs off. st itself is session
         * memory and outlives all of them. */
        switch_mutex_lock(st->cmd_ws_mutex);
        st->closed = SWITCH_TRUE;
        if (st->ws) {
            es_proto_send_stop(st->proto_ctx, st->ws);         /* closing message; the transport delivers it, then closes with 1000 */
            es_ws_destroy(st->ws); st->ws = NULL;              /* returns once the service thread has let go */
        }
        if (st->proto_ctx) { es_proto_destroy(st->proto_ctx); st->proto_ctx = NULL; }
        if (st->vad) switch_vad_destroy(&st->vad);
        if (st->play_mutex) {
            es_mark_t *m;
            switch_mutex_lock(st->play_mutex);
            while ((m = st->marks_head)) { st->marks_head = m->next; free(m); }
            st->marks_tail = NULL; st->marks_n = 0;
            if (st->play_buf) switch_buffer_destroy(&st->play_buf);
            switch_mutex_unlock(st->play_mutex);
        }
        switch_mutex_unlock(st->cmd_ws_mutex);
        es_live_remove(st);   /* last: until here an unload must wait for this stream */
        break;
    }

    default:
        break;
    }
    return SWITCH_TRUE;
}

/* --------------------------------------------------------------------------
 * Subcommand handlers (stubs)
 * -------------------------------------------------------------------------- */
static switch_status_t es_start_stream(switch_core_session_t *session, int argc, char **argv, switch_stream_handle_t *stream);

/* Take the credentials a stream was started with off the channel.
 *
 * EARSHOT_AUTH holds an Authorization value ("Bearer sk-...") and EARSHOT_SESSION_CONFIG
 * the vendor session JSON, which often carries keys and the whole prompt. Left on the
 * channel they are copied into every event the call fires from then on (FreeSWITCH adds
 * all channel variables to channel events, and so do earshot's own events), into the XML
 * and JSON CDRs, and into uuid_dump: every ESL listener and every CDR store would hold the
 * keys. The stream keeps its own copies, so they are removed as soon as those are made:
 * before the media bug is attached, because attaching it fires the first such event.
 *
 * A dialplan that starts several streams from one `set` can keep them with
 * EARSHOT_KEEP_CREDENTIAL_VARS=true, and then owns keeping its events and CDRs private. */
static void es_scrub_credentials(switch_channel_t *channel)
{
    if (switch_true(switch_channel_get_variable(channel, "EARSHOT_KEEP_CREDENTIAL_VARS"))) return;
    switch_channel_set_variable(channel, "EARSHOT_AUTH", NULL);
    switch_channel_set_variable(channel, "EARSHOT_SESSION_CONFIG", NULL);
}

/* What a uuid_audio_stream caller configures through mod_audio_stream's own channel
 * variables, mapped onto this module's settings so the same dialplan keeps working:
 *   STREAM_EXTRA_HEADERS  JSON object of handshake headers; `Authorization` is sent, the
 *                         others are not (the transport sends a fixed set of headers)
 *   STREAM_HEART_BEAT     seconds between WebSocket pings; the connection is dropped after
 *                         three intervals with no answer
 *   EARSHOT_COMPAT_PLAYBACK=file  write each streamAudio block to a file and raise
 *                         mod_audio_stream::play, as the community module does, instead of
 *                         playing it here (what pipecat-freeswitch expects). The global
 *                         variable of the same name sets it for the whole box. A lost
 *                         connection is then not reopened, as with that module. */
static void es_compat_stream_vars(es_stream_t *st, switch_channel_t *channel)
{
    const char *hdrs = switch_channel_get_variable(channel, "STREAM_EXTRA_HEADERS");
    const char *beat = switch_channel_get_variable(channel, "STREAM_HEART_BEAT");
    const char *play = switch_channel_get_variable(channel, "EARSHOT_COMPAT_PLAYBACK");
    if (hdrs && *hdrs && !st->auth[0]) {
        cJSON *root = cJSON_Parse(hdrs), *it;
        int others = 0;
        cJSON_ArrayForEach(it, root) {
            if (it->string && !strcasecmp(it->string, "Authorization") && it->valuestring)
                switch_copy_string(st->auth, it->valuestring, sizeof st->auth);
            else
                others++;
        }
        if (others)
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                "earshot: STREAM_EXTRA_HEADERS: only Authorization is sent; %d other header(s) ignored "
                "(use EARSHOT_META for caller context)\n", others);
        if (root) cJSON_Delete(root);
    }
    if (beat && atoi(beat) > 0 && !st->ping_ms && !st->liveness_ms) {
        st->ping_ms = atoi(beat) * 1000;
        st->liveness_ms = st->ping_ms * 3;
    }
    if (play && !strcasecmp(play, "file")) st->compat_files = SWITCH_TRUE;
}

static switch_status_t es_start(switch_core_session_t *session, int argc, char **argv, switch_stream_handle_t *stream)
{
    switch_status_t status = es_start_stream(session, argc, argv, stream);
    /* again here for a start that was refused before it read them: the credentials go
     * whether or not the stream came up, and a caller that retries sets them again */
    es_scrub_credentials(switch_core_session_get_channel(session));
    return status;
}

static switch_status_t es_start_stream(switch_core_session_t *session, int argc, char **argv, switch_stream_handle_t *stream)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    switch_memory_pool_t *pool = switch_core_session_get_pool(session);
    es_stream_t *st;
    const char *cid;
    char shown[256];
    int i;

    if (argc < 3) { stream->write_function(stream, "-ERR usage: %s\n", EARSHOT_SYNTAX); return SWITCH_STATUS_FALSE; }
    /* A URL is used whole or not at all: cut short it would reach a different resource, or
     * lose the token at its end, and the call would fail somewhere far from the cause. */
    if (strlen(argv[2]) > ES_URL_MAX) {
        stream->write_function(stream, "-ERR url is %d bytes; the limit is %d\n", (int) strlen(argv[2]), ES_URL_MAX);
        return SWITCH_STATUS_FALSE;
    }

    st = switch_core_alloc(pool, sizeof(*st));   /* pool alloc zeroes */
    st->session = session;
    switch_copy_string(st->url, argv[2], sizeof(st->url));
    st->codec = ES_CODEC_PCMU; st->rate = 8000; st->dir = ES_DIR_BOTH;   /* g711 8k telephony default */
    st->proto = ES_PROTO_NATIVE;
    st->ready = SWITCH_FALSE;
    st->vad_mode = 2; st->vad_voice_ms = 200; st->vad_silence_ms = 500;   /* telephony defaults */
    st->start_time = st->last_metrics = switch_micro_time_now();

    for (i = 3; i < argc; i++) {
        const char *eq;
        if (zstr(argv[i]) || es_apply_option(st, argv[i])) continue;   /* empty or consumed */
        if (!(eq = strchr(argv[i], '='))) continue;   /* no '=': a split value fragment (e.g. the tail of
                                                       * auth=Bearer <token>) or junk — don't warn or log it */
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,   /* log only the key, never the value */
                          "earshot: ignoring unrecognized start option '%.*s' (typo? see `earshot` usage)\n",
                          (int) (eq - argv[i]), argv[i]);
    }

    /* The option list is split on spaces, so an `auth=Bearer <token>` value would be
     * truncated to just "Bearer". EARSHOT_AUTH carries the full Authorization value
     * verbatim (spaces intact) — the reliable way to pass "Bearer <key>"/"Token <key>". */
    {
        const char *a = switch_channel_get_variable(channel, "EARSHOT_AUTH");
        if (a && *a) switch_copy_string(st->auth, a, sizeof st->auth);
    }
    /* set by the uuid_audio_stream compat shim for this start (then cleared) */
    {
        const char *m = switch_channel_get_variable(channel, "EARSHOT_COMPAT_MAS");
        if (m && switch_true(m)) {
            const char *md = switch_channel_get_variable(channel, "EARSHOT_COMPAT_METADATA");
            st->compat_mas = SWITCH_TRUE;
            if (md && *md) switch_copy_string(st->compat_metadata, md, sizeof st->compat_metadata);
            switch_channel_set_variable(channel, "EARSHOT_COMPAT_MAS", NULL);
            switch_channel_set_variable(channel, "EARSHOT_COMPAT_METADATA", NULL);
            es_compat_stream_vars(st, channel);
        }
    }

    /* correlation-first: default corr = SIP Call-ID (the two-key model) */
    if (!st->corr[0] || !strcasecmp(st->corr, "auto")) {
        cid = switch_channel_get_variable(channel, "sip_call_id");
        switch_copy_string(st->corr, cid ? cid : switch_core_session_get_uuid(session), sizeof st->corr);
    }

    /* fan-out: this stream's private key, and reject a duplicate id on the same channel */
    {
        const char *key = es_privkey(session, st->id);
        if (switch_channel_get_private(channel, key)) {
            stream->write_function(stream, "-ERR earshot stream '%s' already active\n", st->id[0] ? st->id : "default");
            return SWITCH_STATUS_FALSE;
        }
    }
    /* media-bug flags follow dir: forks (dir=in) are read-only so only the agent owns WRITE_REPLACE */
    {
        switch_media_bug_flag_t flags = 0;
        if (st->dir == ES_DIR_IN  || st->dir == ES_DIR_BOTH) flags |= SMBF_READ_STREAM;
        if (st->dir == ES_DIR_OUT || st->dir == ES_DIR_BOTH) flags |= SMBF_WRITE_REPLACE;
        st->bug_flags = flags;
    }

    /* Opus is refused, not quietly replaced, where it cannot work: the agent would be
     * decoding one codec and receiving another. */
    if (st->codec == ES_CODEC_OPUS) {
        const char *why = NULL;
        if (st->proto != ES_PROTO_NATIVE)       why = "codec=opus works with proto=native only";
        else if (!es_opus_available())          why = "this build of mod_earshot has no Opus (libopus was not found when it was compiled)";
        else if (!es_opus_rate_ok(st->rate))    why = "codec=opus needs rate=8000, 12000, 16000, 24000 or 48000";
        else if (st->opus_frame && !es_opus_frame_ok(st->opus_frame)) why = "opus_frame= is 20, 40 or 60 (ms)";
        if (why) { stream->write_function(stream, "-ERR %s\n", why); return SWITCH_STATUS_FALSE; }
    }

    /* protocol adapter (native/twilio/openai/deepgram): some protos pin the wire codec.
     * openai/deepgram may take a full session config from a channel variable. The adapter
     * resamples between the channel rate and the wire rate when they differ. */
    st->codec = es_proto_force_codec(st->proto, st->codec);
    {
        switch_codec_implementation_t read_impl;
        int chan_rate = 8000;
        if (switch_core_session_get_read_impl(session, &read_impl) == SWITCH_STATUS_SUCCESS
            && read_impl.actual_samples_per_second)
            chan_rate = read_impl.actual_samples_per_second;
        st->chan_rate = chan_rate;                     /* for the barge fade-out ramp */
        /* preload the welcome greeting at the channel rate — playback-capable streams only
         * (read-only dir=in forks never play out). Option path first, else EARSHOT_GREETING. */
        if (st->bug_flags & SMBF_WRITE_REPLACE) {
            if (!st->greeting_path[0]) {
                const char *g = switch_channel_get_variable(channel, "EARSHOT_GREETING");
                if (g) switch_copy_string(st->greeting_path, g, sizeof st->greeting_path);
            }
            if (st->greeting_path[0]) es_greeting_load(st, pool, st->greeting_path, chan_rate);
        }
        st->proto_ctx = es_proto_create(st->proto, st->codec, st->rate, chan_rate, st->corr,
                                        switch_core_session_get_uuid(session),
                                        switch_channel_get_variable(channel, "EARSHOT_SESSION_CONFIG"));
        es_proto_set_opus(st->proto_ctx, st->opus_bitrate, st->opus_frame);
        es_proto_set_setvar_allow(st->proto_ctx, st->setvar_allow);  /* borrowed; st outlives the ctx */
        es_proto_set_cmd_policy(st->proto_ctx, st->dialplan_allow, st->record_dirs, st->media_schemes);
        es_proto_set_record_base(st->proto_ctx, SWITCH_GLOBAL_dirs.recordings_dir);
        if (st->compat_files) es_proto_set_file_playback(st->proto_ctx, SWITCH_GLOBAL_dirs.temp_dir);
        es_scrub_credentials(channel);   /* both are copied now (st->auth above, the config just here) */

        /* module-side VAD runs on the channel-rate read stream */
        if (st->vad_on && (st->vad = switch_vad_init(chan_rate, 1))) {
            switch_vad_set_mode(st->vad, st->vad_mode);
            if (st->vad_voice_ms)   switch_vad_set_param(st->vad, "voice_ms",   st->vad_voice_ms);
            if (st->vad_silence_ms) switch_vad_set_param(st->vad, "silence_ms", st->vad_silence_ms);
            if (st->vad_thresh)     switch_vad_set_param(st->vad, "thresh",     st->vad_thresh);
        }
        /* a speech barge needs the module VAD; warn if the operator asked for one without vad=on */
        if ((st->barge == ES_BARGE_SPEECH || st->barge == ES_BARGE_ANY) && !st->vad)
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                "earshot: interruptible=%s needs vad=on for the speech barge; "
                "without it only DTMF (if enabled) interrupts\n",
                st->barge == ES_BARGE_ANY ? "any" : "speech");
    }
    if (!st->proto_ctx) { stream->write_function(stream, "-ERR proto init failed\n"); return SWITCH_STATUS_FALSE; }
    st->sink.user     = st;
    st->sink.on_audio = es_sink_audio;
    st->sink.on_clear = es_sink_clear;
    st->sink.on_mark  = es_sink_mark;
    st->sink.on_json  = es_sink_json;
    st->sink.on_play_file = es_sink_play_file;
    st->sink.on_dtmf  = es_sink_dtmf;
    st->sink.on_command = es_sink_command;
    st->sink.on_transcript = es_sink_transcript;
    switch_copy_string(st->uuid, switch_core_session_get_uuid(session), sizeof st->uuid);

    /* playback buffer for agent audio (byte-granular so WRITE_REPLACE pulls exact frames);
     * read-only forks (dir=in) never play back, so they don't allocate one */
    switch_mutex_init(&st->play_mutex, SWITCH_MUTEX_NESTED, pool);
    switch_mutex_init(&st->cmd_ws_mutex, SWITCH_MUTEX_NESTED, pool);
    if (st->bug_flags & SMBF_WRITE_REPLACE)
        switch_buffer_create_dynamic(&st->play_buf, 1024, 8192, 0);

    /* open the WebSocket (correlation headers injected on the handshake) */
    {
        es_ws_opts_t o;
        memset(&o, 0, sizeof o);
        o.url              = st->url;
        o.auth             = st->auth[0] ? st->auth : NULL;
        {   /* Reconnect unless told not to. With file playback the default is the other way
             * round: an agent written for the community module takes every connection for a
             * new call (a second greeting, a second player on the same channel), and that
             * module never reconnects. EARSHOT_NO_RECONNECT=false asks for it all the same. */
            const char *nr = switch_channel_get_variable(channel, "EARSHOT_NO_RECONNECT");
            o.reconnect = (nr && *nr) ? !switch_true(nr) : !st->compat_files;
        }
        /* Timers: the start option wins, else the channel variable, else the default. */
        o.connect_timeout_ms = st->connect_timeout_ms ? st->connect_timeout_ms
                             : es_timer_ms(switch_channel_get_variable(channel, "EARSHOT_CONNECT_TIMEOUT"));
        o.liveness_ms        = st->liveness_ms ? st->liveness_ms
                             : es_timer_ms(switch_channel_get_variable(channel, "EARSHOT_LIVENESS"));
        o.ping_ms            = st->ping_ms ? st->ping_ms
                             : es_timer_ms(switch_channel_get_variable(channel, "EARSHOT_PING"));
        {   /* when to stop reconnecting: the start option wins, else the channel variable, else never */
            const char *rm = switch_channel_get_variable(channel, "EARSHOT_RECONNECT_MAX");
            int rd = es_timer_ms(switch_channel_get_variable(channel, "EARSHOT_RECONNECT_DEADLINE"));
            o.reconnect_max         = st->reconnect_max ? st->reconnect_max : (rm && atoi(rm) > 0 ? atoi(rm) : 0);
            o.reconnect_deadline_ms = st->reconnect_deadline_ms ? st->reconnect_deadline_ms : (rd > 0 ? rd : 0);
        }
        o.user             = st;
        o.on_event         = es_on_ws_event;
        o.on_binary        = es_on_ws_binary;
        o.on_text          = es_on_ws_text;
        o.hdr_call_id      = st->corr;
        o.hdr_channel_uuid = switch_core_session_get_uuid(session);
        o.hdr_correlation  = st->corr;
        {   /* opaque caller context -> X-Earshot-Meta. Truncate at any CR/LF (so a value sourced
             * from caller-influenced data can't inject extra handshake headers) and cap the length
             * (an oversized header would overflow the lws handshake buffer and abort the connect). */
            const char *m = switch_channel_get_variable(channel, "EARSHOT_META");
            if (m && *m) {
                char *ms = switch_core_session_strdup(session, m), *c;
                for (c = ms; *c; c++) if (*c == '\r' || *c == '\n') { *c = '\0'; break; }
                if (c - ms > ES_META_MAX) {
                    ms[ES_META_MAX] = '\0';
                    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                        "earshot: EARSHOT_META truncated to %d bytes for the handshake header\n", ES_META_MAX);
                }
                o.hdr_meta = ms;
            }
        }
        o.hdr_extra_name   = es_proto_extra_header_name(st->proto);   /* optional per-proto header (currently none) */
        o.hdr_extra_value  = es_proto_extra_header_value(st->proto);
        o.subprotocol      = es_proto_subprotocol(st->proto);         /* e.g. openai -> "realtime" */
        o.insecure         = switch_true(switch_channel_get_variable(channel, "EARSHOT_TLS_NO_HOSTNAME_CHECK"));
        st->ws = es_ws_create(&o);
        if (st->ws) es_proto_set_ws(st->proto_ctx, st->ws);   /* enable receive-path pong (elevenlabs) */
        if (!st->ws || es_ws_start(st->ws) != 0) {
            stream->write_function(stream, "-ERR could not open websocket to %s\n", es_url_for_display(st, shown, sizeof shown));
            if (st->ws) { es_ws_destroy(st->ws); st->ws = NULL; }
            es_proto_destroy(st->proto_ctx); st->proto_ctx = NULL;
            if (st->vad) switch_vad_destroy(&st->vad);
            if (st->play_buf) switch_buffer_destroy(&st->play_buf);
            return SWITCH_STATUS_FALSE;
        }
    }

    {   /* join the channel-wide stream list BEFORE the bug goes live, inheriting an open masking
         * window, so not one caller frame of a card number reaches a stream started mid-window */
        es_chan_t *ch = (es_chan_t *) switch_channel_get_private(channel, EARSHOT_CHAN_KEY);
        if (!ch) {
            ch = switch_core_session_alloc(session, sizeof(*ch));
            switch_mutex_init(&ch->mu, SWITCH_MUTEX_NESTED, pool);
            switch_channel_set_private(channel, EARSHOT_CHAN_KEY, ch);
        }
        switch_mutex_lock(ch->mu);
        if (switch_true(switch_channel_get_variable(channel, "earshot_masking"))) ES_STORE(st->masking, SWITCH_TRUE);
        st->chan_next = ch->head; ch->head = st;
        switch_mutex_unlock(ch->mu);
    }
    es_live_add(st);   /* before the bug exists, so an unload can never miss a stream whose callbacks may run */
    if (switch_core_media_bug_add(session, es_privkey(session, st->id), NULL, es_media_bug_cb, st, 0,
                                  st->bug_flags, &st->bug) != SWITCH_STATUS_SUCCESS) {
        es_live_remove(st);
        es_chan_unlink(channel, st);
        stream->write_function(stream, "-ERR could not attach media bug\n");
        es_ws_destroy(st->ws); st->ws = NULL;
        es_proto_destroy(st->proto_ctx); st->proto_ctx = NULL;
        if (st->vad) switch_vad_destroy(&st->vad);
        if (st->play_buf) switch_buffer_destroy(&st->play_buf);
        return SWITCH_STATUS_FALSE;
    }
    switch_channel_set_private(channel, es_privkey(session, st->id), st);
    /* register the caller-DTMF hook once per channel — on the default (unnamed) stream */
    if (!st->id[0]) { st->owns_dtmf_hook = SWITCH_TRUE; switch_core_event_hook_add_recv_dtmf(session, es_dtmf_hook); }
    /* earshot::connected is fired when the agent's handshake completes (es_on_ws_event). */
    stream->write_function(stream, "+OK stream '%s' started\n", st->id[0] ? st->id : "default");
    return SWITCH_STATUS_SUCCESS;
}

static switch_status_t es_simple(switch_core_session_t *session, const char *verb, const char *id,
                                 switch_stream_handle_t *stream)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_stream_t *st = (es_stream_t *) switch_channel_get_private(channel, es_privkey(session, id));
    if (!st) { stream->write_function(stream, "-ERR no active earshot stream '%s'\n", id && id[0] ? id : "default"); return SWITCH_STATUS_FALSE; }

    /* A verb can arrive on any thread while another thread is tearing the stream down
     * (a `stop`, a hangup). The private is cleared first in CLOSE, but this thread may
     * have read it just before: so every verb runs under the life lock and gives up if
     * teardown has begun. st is session memory, valid while this thread holds the session. */
    switch_mutex_lock(st->cmd_ws_mutex);
    if (st->closed || st->stopping) {
        switch_mutex_unlock(st->cmd_ws_mutex);
        stream->write_function(stream, "-ERR earshot stream '%s' is closing\n", id && id[0] ? id : "default");
        return SWITCH_STATUS_FALSE;
    }
    if (!strcasecmp(verb, "stop")) {
        /* Removing the bug runs CLOSE on this thread, which takes the life lock itself;
         * `stopping` keeps a second `stop` and every other verb out in the meantime. */
        st->stopping = SWITCH_TRUE;
        switch_mutex_unlock(st->cmd_ws_mutex);
        switch_core_media_bug_remove(session, &st->bug);   /* triggers CLOSE -> teardown (clears private) */
        stream->write_function(stream, "+OK %s\n", verb);
        return SWITCH_STATUS_SUCCESS;
    } else if (!strcasecmp(verb, "pause")) {
        /* freeze both directions: caller audio stops going to the agent and queued agent audio is
         * held (not dropped). This is what mod_audio_stream's `pause` means and what controllers
         * rely on ("pause until pickCall"); earlier versions only closed the ready-gate, so the
         * agent kept hearing the caller while "paused". */
        ES_STORE(st->paused, SWITCH_TRUE);
    } else if (!strcasecmp(verb, "resume")) {
        ES_STORE(st->paused, SWITCH_FALSE);
        ES_STORE(st->ready, SWITCH_TRUE);   /* also opens a ready=manual gate */
    } else if (!strcasecmp(verb, "flush"))  {   /* barge-in: drop any queued agent audio now */
        if (st->play_buf) { switch_mutex_lock(st->play_mutex); es_play_discard_locked(st, 0); switch_mutex_unlock(st->play_mutex); }
    }
    else if (!strcasecmp(verb, "status")) {
        stream->write_function(stream,
            "{\"id\":\"%s\",\"proto\":\"%s\",\"corr\":\"%s\",\"ws_connected\":%d,\"ready\":%d,\"paused\":%d,"
            "\"rx_frames\":%llu,\"play_buffered\":%u}\n",
            st->id[0] ? st->id : "default", es_proto_name(st->proto), st->corr,
            st->ws ? es_ws_connected(st->ws) : 0, ES_LOAD(st->ready), ES_LOAD(st->paused),
            (unsigned long long) st->rx_frames,
            st->play_buf ? (unsigned) switch_buffer_inuse(st->play_buf) : 0);
        switch_mutex_unlock(st->cmd_ws_mutex);
        return SWITCH_STATUS_SUCCESS;
    }
    else if (!strcasecmp(verb, "metrics")) {
        es_ws_stats_t ws;
        es_ws_get_stats(st->ws, &ws);
        es_fire_metrics(session, st, 0);   /* also emit as an event */
        stream->write_function(stream,
            "{\"proto\":\"%s\",\"corr\":\"%s\",\"tx_frames\":%llu,\"tx_bytes\":%llu,"
            "\"rx_frames\":%llu,\"rx_bytes\":%llu,\"play_drops\":%llu,\"commands\":%llu,"
            "\"speech_starts\":%llu,\"barges\":%llu,\"talking\":%d,\"dtmf\":%llu,\"masking\":%d,\"play_buffered\":%u,"
            "\"first_audio_ms\":%llu,\"response_ms\":%llu,\"response_ms_max\":%llu,\"turns\":%llu,"
            "\"response_max_at_ms\":%llu,\"overlaps\":%llu,\"waiting_ms\":%llu,"
            "\"ws_connected\":%d,\"ws_reconnects\":%u,\"ws_queue_drops\":%llu,\"ws_rtt_ms\":%ld}\n",
            es_proto_name(st->proto), st->corr,
            (unsigned long long) st->tx_frames, (unsigned long long) st->tx_bytes,
            (unsigned long long) st->rx_frames, (unsigned long long) st->rx_bytes,
            (unsigned long long) st->play_drops, (unsigned long long) st->commands,
            (unsigned long long) st->speech_starts, (unsigned long long) st->barges, st->talking,
            (unsigned long long) st->dtmf_count, ES_LOAD(st->masking),
            st->play_buf ? (unsigned) switch_buffer_inuse(st->play_buf) : 0,
            (unsigned long long) st->first_audio_ms, (unsigned long long) st->turn.last_ms,
            (unsigned long long) st->turn.max_ms, (unsigned long long) st->turn.turns,
            (unsigned long long) es_stream_ms(st, st->turn.max_end), (unsigned long long) st->turn.overlaps,
            (unsigned long long) es_turn_waiting_ms(&st->turn, switch_micro_time_now()),
            ws.connected, ws.reconnects, (unsigned long long) ws.queue_drops, ws.rtt_ms);
        switch_mutex_unlock(st->cmd_ws_mutex);
        return SWITCH_STATUS_SUCCESS;
    }

    switch_mutex_unlock(st->cmd_ws_mutex);
    stream->write_function(stream, "+OK %s\n", verb);
    return SWITCH_STATUS_SUCCESS;
}

/* --------------------------------------------------------------------------
 * API + APP entry points
 * -------------------------------------------------------------------------- */
/* Room for `<uuid> start <url>` plus every documented start-time option (~25) with margin.
 * switch_separate_string dumps any tokens past the array bound into the LAST slot, so an
 * over-long option list would silently mis-parse (e.g. vad= swallowing "on vad_barge=on
 * metrics=10"); 48 keeps realistic invocations well clear of the bound. */
#define ES_MAX_ARGV 48

/* switch_separate_string wrapper that warns when the token list hits the array bound (so the
 * merged-remainder mis-parse above is diagnosable in the log instead of failing silently). */
static int es_split_argv(char *buf, char **argv)
{
    int argc = switch_separate_string(buf, ' ', argv, ES_MAX_ARGV);
    if (argc >= ES_MAX_ARGV)
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                          "earshot: command hit the %d-token parse limit; trailing tokens were merged into the "
                          "last field and may not apply -- split the command or raise ES_MAX_ARGV\n", ES_MAX_ARGV);
    return argc;
}

/* Return the substring of `s` after skipping `n` space-delimited tokens (for
 * verbs whose payload is free text, e.g. `send <json>`). Never returns NULL. */
static const char *es_after_tokens(const char *s, int n)
{
    while (n-- > 0 && s && *s) {
        while (*s == ' ') s++;
        while (*s && *s != ' ') s++;
    }
    while (s && *s == ' ') s++;
    return s ? s : "";
}

/* `send <text>`: write raw text to the agent socket. */
static switch_status_t es_send_text_cmd(switch_core_session_t *session, const char *id, const char *text,
                                        switch_stream_handle_t *stream)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_stream_t *st = (es_stream_t *) switch_channel_get_private(channel, es_privkey(session, id));
    if (!st)        { stream->write_function(stream, "-ERR no active earshot stream\n"); return SWITCH_STATUS_FALSE; }
    if (zstr(text)) { stream->write_function(stream, "-ERR send needs text\n"); return SWITCH_STATUS_FALSE; }
    switch_mutex_lock(st->cmd_ws_mutex);               /* see es_simple: the stream may be closing on another thread */
    if (st->closed || st->stopping || !st->ws) {
        switch_mutex_unlock(st->cmd_ws_mutex);
        stream->write_function(stream, "-ERR no active earshot stream\n");
        return SWITCH_STATUS_FALSE;
    }
    es_ws_send_text(st->ws, text, strlen(text));
    switch_mutex_unlock(st->cmd_ws_mutex);
    stream->write_function(stream, "+OK send\n");
    return SWITCH_STATUS_SUCCESS;
}

/* `mask on|off`: toggle the PCI masking window (operator control, always allowed). */
static switch_status_t es_set_mask(switch_core_session_t *session, const char *id, switch_bool_t on,
                                   switch_stream_handle_t *stream)
{
    switch_channel_t *channel = switch_core_session_get_channel(session);
    es_stream_t *st = (es_stream_t *) switch_channel_get_private(channel, es_privkey(session, id));
    if (!st) { stream->write_function(stream, "-ERR no active earshot stream\n"); return SWITCH_STATUS_FALSE; }
    es_mask_channel(session, on, "operator");
    stream->write_function(stream, "+OK mask %s\n", on ? "on" : "off");
    return SWITCH_STATUS_SUCCESS;
}

/*
 * Compatibility shim for amigniter/mod_audio_stream's positional syntax:
 *   uuid_audio_stream <uuid> start <wss-url> <mix-type> <rate> [metadata]
 *   uuid_audio_stream <uuid> stop|pause|resume|graceful-shutdown|clear_playback
 *   uuid_audio_stream <uuid> send_text <text>
 * Translated to Earshot's named form (native proto, L16 at the requested rate,
 * which the adapter resamples to the channel rate). `raw` is the untokenized
 * command line, used to recover free-text `send_text` payloads.
 */
static switch_status_t es_compat(switch_core_session_t *session, int argc, char **argv,
                                 const char *raw, switch_stream_handle_t *stream)
{
    const char *verb = argc > 1 ? argv[1] : "";

    if (!strcasecmp(verb, "start")) {
        char *nargv[ES_MAX_ARGV] = { 0 };
        const char *url  = argc > 2 ? argv[2] : "";
        const char *mix  = argc > 3 ? argv[3] : "";      /* mod_audio_stream <mix>: mono|mixed|stereo */
        const char *rate = argc > 4 ? argv[4] : "8k";
        int hz = atoi(rate);
        int n = 0;
        if (mix && (!strcasecmp(mix, "stereo") || !strcasecmp(mix, "mixed")))   /* earshot streams one mono track only */
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                              "earshot: audio_stream mix-type '%s' is not supported; streaming mono\n", mix);
        if (strchr(rate, 'k') || strchr(rate, 'K')) hz *= 1000;
        if (hz <= 0) hz = 8000;
        nargv[n++] = argv[0];
        nargv[n++] = (char *) "start";
        nargv[n++] = (char *) url;
        nargv[n++] = (char *) "proto=native";
        nargv[n++] = (char *) "codec=l16";
        nargv[n++] = switch_core_session_sprintf(session, "rate=%d", hz);
        /* The dialect's own syntax has no room for earshot's start options, so they come in a
         * channel variable: EARSHOT_COMPAT_OPTIONS="vad=on metrics=10". What the dialect itself
         * fixes (protocol, codec, rate, the stream's name) cannot be changed this way. */
        {
            const char *extra = switch_channel_get_variable(switch_core_session_get_channel(session), "EARSHOT_COMPAT_OPTIONS");
            char *dup = !zstr(extra) ? switch_core_session_strdup(session, extra) : NULL, *tok, *save = NULL;
            for (tok = dup ? strtok_r(dup, " ", &save) : NULL; tok && n < ES_MAX_ARGV - 1; tok = strtok_r(NULL, " ", &save)) {
                if (!strncasecmp(tok, "proto=", 6) || !strncasecmp(tok, "codec=", 6) ||
                    !strncasecmp(tok, "rate=", 5) || !strncasecmp(tok, "id=", 3)) {
                    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                        "earshot: EARSHOT_COMPAT_OPTIONS: '%.*s' is fixed by the audio_stream dialect; ignored\n",
                        (int) (strchr(tok, '=') - tok), tok);
                    continue;
                }
                nargv[n++] = tok;
            }
        }
        /* everything after <rate> is the metadata JSON (it contains spaces), sent to the
         * agent as the first text frame; the dialect's events are mirrored for the caller. */
        {
            switch_channel_t *channel = switch_core_session_get_channel(session);
            const char *metadata = es_after_tokens(raw, 5);
            switch_channel_set_variable(channel, "EARSHOT_COMPAT_MAS", "true");
            switch_channel_set_variable(channel, "EARSHOT_COMPAT_METADATA", (metadata && *metadata) ? metadata : NULL);
        }
        return es_start(session, n, nargv, stream);
    }
    if (!strcasecmp(verb, "clear_playback"))                    /* drop queued agent audio (barge-in) */
        return es_simple(session, "flush", "", stream);
    if (!strcasecmp(verb, "send_text"))
        return es_send_text_cmd(session, "", es_after_tokens(raw, 2), stream);
    if (!strcasecmp(verb, "graceful-shutdown"))
        return es_simple(session, "stop", "", stream);
    return es_simple(session, verb, "", stream);   /* stop | pause | resume */
}

SWITCH_STANDARD_API(earshot_api_function)
{
    char *mycmd = NULL, *argv[ES_MAX_ARGV] = {0};
    int argc;
    switch_core_session_t *target = NULL;   /* the session named by argv[0] (macro owns `session`) */
    switch_status_t status = SWITCH_STATUS_FALSE;

    if (zstr(cmd) || !(mycmd = strdup(cmd))) { stream->write_function(stream, "-ERR usage: %s\n", EARSHOT_SYNTAX); return SWITCH_STATUS_SUCCESS; }
    argc = es_split_argv(mycmd, argv);
    if (argc < 2) { stream->write_function(stream, "-ERR usage: %s\n", EARSHOT_SYNTAX); goto done; }

    if (!(target = switch_core_session_locate(argv[0]))) {
        stream->write_function(stream, "-ERR no such session %s\n", argv[0]);
        goto done;
    }

    if (!strcasecmp(argv[1], "start")) {
        status = es_start(target, argc, argv, stream);          /* start reads id= from options */
    } else {                                                    /* other verbs: optional id= after the verb */
        const char *id = "";
        int t = 2;
        if (argc > 2 && !strncasecmp(argv[2], "id=", 3)) { id = argv[2] + 3; t = 3; }
        if (!strcasecmp(argv[1], "send"))      status = es_send_text_cmd(target, id, es_after_tokens(cmd, t), stream);
        else if (!strcasecmp(argv[1], "mask")) status = es_set_mask(target, id, (switch_bool_t)(argc > t && switch_true(argv[t])), stream);
        else                                   status = es_simple(target, argv[1], id, stream);
    }

    switch_core_session_rwunlock(target);
done:
    (void) status; (void) session;   /* macro's `session` param is unused here */
    switch_safe_free(mycmd);
    return SWITCH_STATUS_SUCCESS;
}

SWITCH_STANDARD_APP(earshot_app_function)
{
    /* Dialplan form: <action application="earshot" data="start ws://... codec=pcmu"/>
     * Operates on the current session: prepend its uuid and reuse the command path. */
    switch_stream_handle_t stream = { 0 };
    char *argv[ES_MAX_ARGV] = { 0 };
    char *full;
    int argc;

    SWITCH_STANDARD_STREAM(stream);
    full = switch_core_session_sprintf(session, "%s %s",
               switch_core_session_get_uuid(session), zstr(data) ? "" : data);
    argc = es_split_argv(full, argv);
    if (argc >= 2 && !strcasecmp(argv[1], "start")) {
        es_start(session, argc, argv, &stream);
    } else if (argc >= 2) {
        const char *id = "";
        int d = 1;                                              /* tokens in `data` before free text */
        if (argc > 2 && !strncasecmp(argv[2], "id=", 3)) { id = argv[2] + 3; d = 2; }
        if (!strcasecmp(argv[1], "send"))      es_send_text_cmd(session, id, es_after_tokens(data, d), &stream);
        else if (!strcasecmp(argv[1], "mask")) es_set_mask(session, id, (switch_bool_t)(argc > (d + 1) && switch_true(argv[d + 1])), &stream);
        else                                   es_simple(session, argv[1], id, &stream);
    }
    switch_safe_free(stream.data);
}

/* ---- mod_audio_stream compatibility entry points ----------------------- */
SWITCH_STANDARD_API(uas_api_function)   /* uuid_audio_stream <uuid> <verb> ... */
{
    char *mycmd = NULL, *argv[ES_MAX_ARGV] = { 0 };
    int argc;
    switch_core_session_t *target = NULL;

    if (zstr(cmd) || !(mycmd = strdup(cmd))) { stream->write_function(stream, "-ERR usage: uuid_audio_stream <uuid> start <url> <mix> <rate>\n"); return SWITCH_STATUS_SUCCESS; }
    argc = es_split_argv(mycmd, argv);
    if (argc < 2)                        { stream->write_function(stream, "-ERR usage: uuid_audio_stream <uuid> start <url> <mix> <rate>\n"); goto done; }
    if (!(target = switch_core_session_locate(argv[0]))) { stream->write_function(stream, "-ERR no such session %s\n", argv[0]); goto done; }
    es_compat(target, argc, argv, cmd, stream);
    switch_core_session_rwunlock(target);
done:
    (void) session;
    switch_safe_free(mycmd);
    return SWITCH_STATUS_SUCCESS;
}

SWITCH_STANDARD_APP(audio_stream_app_function)   /* <action application="audio_stream" data="start <url> <mix> <rate>"/> */
{
    switch_stream_handle_t stream = { 0 };
    char *argv[ES_MAX_ARGV] = { 0 };
    char *full;
    int argc;

    SWITCH_STANDARD_STREAM(stream);
    full = switch_core_session_sprintf(session, "%s %s",
               switch_core_session_get_uuid(session), zstr(data) ? "" : data);
    argc = es_split_argv(full, argv);
    if (argc >= 2) es_compat(session, argc, argv, full, &stream);
    switch_safe_free(stream.data);
}

/* --------------------------------------------------------------------------
 * Module lifecycle
 * -------------------------------------------------------------------------- */
SWITCH_MODULE_LOAD_FUNCTION(mod_earshot_load)
{
    switch_api_interface_t *api_interface;
    switch_application_interface_t *app_interface;

    *module_interface = switch_loadable_module_create_module_interface(pool, modname);

    switch_mutex_init(&g_live_mu, SWITCH_MUTEX_NESTED, pool);
    g_live = NULL;

    /* Build the shared WS service-thread pool NOW, not lazily on the first call:
     * lazy init ran inside that call's session thread and cost it ~1s of caller
     * audio while the pool contexts were created (measured: first call after load
     * had first_audio_ms ~1s late and ~50 tx frames short). */
    if (es_ws_global_init() != 0) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_earshot: ws pool init failed\n");
        return SWITCH_STATUS_FALSE;
    }

    /* reserve the custom event subclasses so subclass-filtered subscribers receive them */
    switch_event_reserve_subclass(EARSHOT_EVENT_CONNECTED);
    switch_event_reserve_subclass(EARSHOT_EVENT_RECONNECTED);
    switch_event_reserve_subclass(EARSHOT_EVENT_DISCONNECTED);
    switch_event_reserve_subclass(EARSHOT_EVENT_ERROR);
    switch_event_reserve_subclass(EARSHOT_EVENT_METRICS);
    switch_event_reserve_subclass(EARSHOT_EVENT_READY);
    switch_event_reserve_subclass(EARSHOT_EVENT_COMMAND);
    switch_event_reserve_subclass(EARSHOT_EVENT_SPEECH_START);
    switch_event_reserve_subclass(EARSHOT_EVENT_SPEECH_STOP);
    switch_event_reserve_subclass(EARSHOT_EVENT_TURN);
    switch_event_reserve_subclass(EARSHOT_EVENT_DTMF);
    switch_event_reserve_subclass(MAS_EVENT_JSON);
    switch_event_reserve_subclass(MAS_EVENT_DISCONNECT);
    switch_event_reserve_subclass(MAS_EVENT_ERROR);
    switch_event_reserve_subclass(MAS_EVENT_PLAY);
    switch_event_reserve_subclass(MAS_EVENT_CONNECT);
    switch_event_reserve_subclass(EARSHOT_EVENT_TRANSCRIPT);

    SWITCH_ADD_API(api_interface, "earshot", "Earshot audio-stream control", earshot_api_function, EARSHOT_SYNTAX);
    SWITCH_ADD_APP(app_interface, "earshot", "Earshot audio stream", "Stream channel audio to an AI agent over WebSocket",
                   earshot_app_function, EARSHOT_SYNTAX, SAF_NONE);

    /* drop-in compatibility with amigniter/mod_audio_stream's positional syntax.
     * Only register if those names are free — registering a duplicate collides with a
     * loaded mod_audio_stream and corrupts FreeSWITCH's interface tables (crash on unload). */
    {
        switch_application_interface_t *ex_app = switch_loadable_module_get_application_interface("audio_stream");
        switch_api_interface_t         *ex_api = switch_loadable_module_get_api_interface("uuid_audio_stream");
        if (ex_app || ex_api) {
            if (ex_app) UNPROTECT_INTERFACE(ex_app);
            if (ex_api) UNPROTECT_INTERFACE(ex_api);
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                "mod_earshot: audio_stream/uuid_audio_stream already registered (mod_audio_stream loaded?) "
                "- skipping the compat shim; unload mod_audio_stream first to enable it.\n");
        } else {
            SWITCH_ADD_API(api_interface, "uuid_audio_stream", "mod_audio_stream compat (uuid_audio_stream)",
                           uas_api_function, "<uuid> start <wss-url> <mix-type> <rate> [meta] | stop | pause | resume | send_text <text>");
            SWITCH_ADD_APP(app_interface, "audio_stream", "mod_audio_stream compat (audio_stream)",
                           "Stream channel audio to a WebSocket (mod_audio_stream-compatible)",
                           audio_stream_app_function, "start <wss-url> <mix-type> <rate> [meta]", SAF_NONE);
        }
    }

    switch_console_set_complete("add earshot ::console::list_uuid start");
    switch_console_set_complete("add earshot ::console::list_uuid stop");

    /* control-channel command worker pool: keeps the shared ws service thread non-blocking */
    {
        int i;
        for (i = 0; i < ES_CMD_WORKERS; i++) {
            switch_threadattr_t *ta = NULL;
            if (switch_queue_create(&g_cmd_workers[i].q, ES_CMD_QUEUE_MAX, pool) != SWITCH_STATUS_SUCCESS)
                break;
            switch_threadattr_create(&ta, pool);
            switch_threadattr_stacksize_set(ta, SWITCH_THREAD_STACKSIZE);
            if (switch_thread_create(&g_cmd_workers[i].thread, ta, es_cmd_worker_thread, g_cmd_workers[i].q, pool) != SWITCH_STATUS_SUCCESS)
                break;
            g_cmd_worker_n++;
        }
    }

    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "mod_earshot loaded\n");
    return SWITCH_STATUS_SUCCESS;
}

/* Stop every live stream, as `earshot <uuid> stop` would, and return once each one's CLOSE
 * callback has run. Called at unload, before anything the streams use is torn down.
 *
 * Removing the media bug is what makes this safe: FreeSWITCH takes the session's bug lock
 * for writing, so a callback in flight on the media thread finishes first and none starts
 * afterwards, and CLOSE runs on this thread, destroying the stream's transport handle while
 * the service pool is still up. By the time the module's code is unmapped no call has a
 * reason to enter it. The calls themselves stay up; they lose their agent audio.
 *
 * New streams cannot appear meanwhile: FreeSWITCH unregisters the module's API and
 * application before calling shutdown and waits for calls into them to return. A session
 * that cannot be located is already hanging up, and its own teardown removes the stream;
 * that is waited for, with a bound in case a session is stuck. */
static void es_stop_all_streams(void)
{
    int stopped = 0, waits = 0;
    for (;;) {
        char uuid[64] = "", id[64] = "";
        switch_core_session_t *session;
        es_stream_t *st;

        switch_mutex_lock(g_live_mu);
        if (g_live) {
            switch_copy_string(uuid, g_live->uuid, sizeof uuid);
            switch_copy_string(id, g_live->id, sizeof id);
        }
        switch_mutex_unlock(g_live_mu);
        if (!uuid[0]) break;

        if ((session = switch_core_session_locate(uuid))) {
            switch_channel_t *channel = switch_core_session_get_channel(session);
            int gone = 0;
            if ((st = (es_stream_t *) switch_channel_get_private(channel, es_privkey(session, id)))) {
                switch_core_media_bug_remove(session, &st->bug);   /* runs CLOSE here: unlinks st from g_live */
                switch_mutex_lock(g_live_mu);
                gone = g_live != st;   /* still listed: the call's own hangup is running its CLOSE */
                switch_mutex_unlock(g_live_mu);
            }
            switch_core_session_rwunlock(session);
            if (gone) { stopped++; waits = 0; continue; }
        }
        /* hanging up, or between attach and registration: its own thread finishes the job */
        if (++waits > 500) {   /* 5 s */
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
                "mod_earshot: a stream on %s did not stop within 5 s; unloading anyway\n", uuid);
            break;
        }
        switch_yield(10000);
    }
    if (stopped)
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
            "mod_earshot: stopped %d live stream%s for unload; those calls stay up without their agent\n",
            stopped, stopped == 1 ? "" : "s");
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_earshot_shutdown)
{
    es_stop_all_streams();   /* first: everything below is still in use by a live stream */
    {   /* stop the command workers before unmap: signal drain, push a sentinel per queue, join.
         * The worker frees every job it pops (including those it drains), so nothing leaks; a
         * worker busy in switch_api_execute finishes it, then pops the sentinel and exits. */
        int i;
        g_cmd_shutdown = 1;
        g_cmd_worker_n = 0;   /* close the enqueue guard first: late commands are rejected, not queued behind the sentinel */
        for (i = 0; i < ES_CMD_WORKERS; i++)
            if (g_cmd_workers[i].q) switch_queue_push(g_cmd_workers[i].q, &g_cmd_stop);
        for (i = 0; i < ES_CMD_WORKERS; i++)
            if (g_cmd_workers[i].thread) {
                switch_status_t tst;
                switch_thread_join(&tst, g_cmd_workers[i].thread);
            }
    }
    es_ws_global_shutdown();   /* join the shared WS service-thread pool before we're unmapped */
    switch_event_free_subclass(EARSHOT_EVENT_CONNECTED);
    switch_event_free_subclass(EARSHOT_EVENT_RECONNECTED);
    switch_event_free_subclass(EARSHOT_EVENT_DISCONNECTED);
    switch_event_free_subclass(EARSHOT_EVENT_ERROR);
    switch_event_free_subclass(EARSHOT_EVENT_METRICS);
    switch_event_free_subclass(EARSHOT_EVENT_TURN);
    switch_event_free_subclass(EARSHOT_EVENT_READY);
    switch_event_free_subclass(EARSHOT_EVENT_COMMAND);
    switch_event_free_subclass(EARSHOT_EVENT_SPEECH_START);
    switch_event_free_subclass(EARSHOT_EVENT_SPEECH_STOP);
    switch_event_free_subclass(EARSHOT_EVENT_DTMF);
    switch_event_free_subclass(MAS_EVENT_JSON);
    switch_event_free_subclass(MAS_EVENT_DISCONNECT);
    switch_event_free_subclass(MAS_EVENT_ERROR);
    switch_event_free_subclass(MAS_EVENT_PLAY);
    switch_event_free_subclass(MAS_EVENT_CONNECT);
    switch_event_free_subclass(EARSHOT_EVENT_TRANSCRIPT);
    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "mod_earshot shutdown\n");
    return SWITCH_STATUS_SUCCESS;
}
