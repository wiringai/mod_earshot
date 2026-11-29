/*
 * es_proto — protocol adapters for Earshot.
 *
 * Translates between Earshot's internal model (L16 frames + simple control) and
 * a specific agent wire protocol:
 *
 *   native    — raw binary audio frames (codec-coded) + small JSON control
 *   twilio    — Twilio Media Streams: connected/start/media/mark/stop JSON, base64 mu-law,
 *               `clear` = barge-in
 *   openai    — OpenAI Realtime: session.update handshake, input_audio_buffer.append (base64) out,
 *               response.output_audio.delta (base64) in, speech_started = barge-in
 *   deepgram  — Deepgram Voice Agent: Settings handshake, raw binary audio both ways,
 *               UserStartedSpeaking = barge-in
 *   elevenlabs— Conversational AI: user_audio_chunk out / audio events in, ping->pong keepalive
 *   gemini    — Gemini Live: setup handshake, realtimeInput out / serverContent in, 16k-in/24k-out
 *   pipecat   — Pipecat protobuf Frame{ audio: AudioRawFrame } both ways, InterruptionFrame = barge-in
 *   vapi      — Vapi WebSocket transport: raw binary audio both ways (pcm_s16le/mulaw, set at REST
 *               create-call), JSON control; user-interrupted / speech-update(user,started) = barge-in
 *   assemblyai— AssemblyAI Universal-Streaming STT: raw binary PCM16 out, `Turn` transcript JSON in
 *               (audio in only — no playback); transcripts surface via the on_transcript sink
 *   cartesia  — Cartesia ink-whisper STT: raw binary PCM16 out, {type:transcript} JSON in (audio in
 *               only — no playback); access_token + config in the URL query, transcripts via on_transcript
 *
 * An agent written for any of these works against Earshot unmodified.
 *
 * For openai/deepgram the session handshake (voice, model, provider keys, prompt)
 * is agent-specific: the adapter sends a minimal audio-format default, or, if the
 * caller supplies a full config JSON (channel var EARSHOT_SESSION_CONFIG), sends
 * that verbatim as the first message.
 *
 * Unlike es_codec/es_pb this unit is module-side: it uses FreeSWITCH's cJSON
 * and base64 helpers (switch.h), so it is not part of the off-box unit tests.
 *
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#ifndef ES_PROTO_H
#define ES_PROTO_H

#include <switch.h>
#include "es_codec.h"
#include "es_ws.h"

typedef enum {
    ES_PROTO_NATIVE = 0,
    ES_PROTO_TWILIO,
    ES_PROTO_OPENAI,
    ES_PROTO_DEEPGRAM,
    ES_PROTO_ELEVENLABS,   /* ElevenLabs Conversational AI */
    ES_PROTO_GEMINI,       /* Google Gemini Live (BidiGenerateContent) */
    ES_PROTO_PIPECAT,      /* Pipecat protobuf frames */
    ES_PROTO_VAPI,         /* Vapi WebSocket transport (raw binary audio + JSON control) */
    ES_PROTO_ASSEMBLYAI,   /* AssemblyAI Universal-Streaming STT (audio in, transcripts out; no playback) */
    ES_PROTO_CARTESIA      /* Cartesia ink-whisper STT (audio in, transcripts out; no playback) */
} es_proto_kind_t;

es_proto_kind_t es_proto_from_name(const char *name);   /* defaults to native */
const char     *es_proto_name(es_proto_kind_t k);

/* Some protocols pin the wire codec (Twilio = mu-law 8k; OpenAI = g711 8k). Returns
 * the codec the proto will actually use given the requested one. */
es_codec_t      es_proto_force_codec(es_proto_kind_t k, es_codec_t requested);

/* Optional protocol-specific handshake header, or NULL (currently none — the name,
 * when present, includes the trailing ':'). Kept as an extension point. */
const char     *es_proto_extra_header_name(es_proto_kind_t k);
const char     *es_proto_extra_header_value(es_proto_kind_t k);
const char     *es_proto_subprotocol(es_proto_kind_t k);   /* ws subprotocol to advertise, or NULL */

/*
 * Sink: how a parsed inbound message is delivered up to the module. All of these
 * run on the es_ws service thread — keep them fast and non-blocking.
 */
typedef struct {
    void *user;
    void (*on_audio)(void *user, const int16_t *pcm, size_t nsamples); /* agent -> caller */
    void (*on_clear)(void *user);                                      /* barge-in */
    void (*on_mark) (void *user, const char *name);                    /* twilio mark from agent */
    void (*on_dtmf) (void *user, const char *digit);                   /* agent-signalled dtmf */
    /* control channel: agent -> call action, pre-translated to a whitelisted uuid_* API.
     * api==NULL means the action was not recognized. id echoes back in the result. */
    void (*on_command)(void *user, const char *action, const char *api, const char *arg, const char *id);
    /* mod_audio_stream dialect: a non-audio JSON message from the agent, verbatim
     * (e.g. {"control":{"command":"pickCall"}}), handed up so the module can surface
     * it as the mod_audio_stream::json event that existing controllers consume. */
    void (*on_json)(void *user, const char *text);
    /* mod_audio_stream dialect, file playback mode: one block of agent audio was written to
     * a file instead of being played. `json` is the body of the mod_audio_stream::play event
     * the community module raises for it ({"audioDataType":..,"sampleRate":..,"file":..}). */
    void (*on_play_file)(void *user, const char *json);
    /* STT transcript (assemblyai): recognized text; is_final marks an end-of-turn result. May be NULL. */
    void (*on_transcript)(void *user, const char *text, int is_final);
} es_proto_sink_t;

typedef struct es_proto_ctx es_proto_ctx_t;

/* wire_rate  = the agent's sample rate (g711=8k, pcm16=24k, linear16=8/16/24k).
 * chan_rate  = the FreeSWITCH channel's L16 rate (media-bug frames); if it differs
 *              from wire_rate the adapter resamples transparently in both directions.
 * call_id / channel_uuid populate the Twilio `start` metadata (and correlation).
 * cfg (may be NULL) is a verbatim session-config JSON sent as the first message for
 * openai/deepgram (overrides the built-in audio-format default). */
es_proto_ctx_t *es_proto_create(es_proto_kind_t kind, es_codec_t codec,
                                int wire_rate, int chan_rate,
                                const char *call_id, const char *channel_uuid, const char *cfg);
void            es_proto_destroy(es_proto_ctx_t *p);

/* Give the adapter the transport handle so it can auto-respond on the receive path
 * (e.g. ElevenLabs ping->pong). Call once after es_ws_create, before es_ws_start. */
void            es_proto_set_ws(es_proto_ctx_t *p, es_ws_t *ws);

/* codec=opus (native only): the encoder's bitrate in bits per second (0 or less keeps
 * libopus' own choice for the rate) and the audio per packet in ms (20, 40 or 60; 0 = 20).
 * Call before any audio is sent. */
void            es_proto_set_opus(es_proto_ctx_t *p, int bps, int frame_ms);

/* Borrowed allowlist (must outlive the ctx) of variable names the `setvar` command may set;
 * NULL or empty means no variable is settable (fail closed). */
void            es_proto_set_setvar_allow(es_proto_ctx_t *p, const char *csv);
/* Borrowed operator allowlists (must outlive the ctx; NULL = none) for the arguments an agent
 * supplies on the control channel: extra transfer dialplans (`dialplans=`), directories an
 * absolute record path may lie under (`record_dir=`), and stream schemes play and record may
 * use beyond the harmless built-ins (`media_schemes=`). See es_cmdguard.h. */
void            es_proto_set_cmd_policy(es_proto_ctx_t *p, const char *dialplans_csv,
                                        const char *record_dirs_csv, const char *media_schemes_csv);
/* mod_audio_stream dialect: write each `streamAudio` block to a file under `dir` and report
 * it (sink->on_play_file) instead of playing it, as the community mod_audio_stream does.
 * The files are removed when the ctx is destroyed. `dir` is borrowed; NULL = play in the module. */
void            es_proto_set_file_playback(es_proto_ctx_t *p, const char *dir);
/* Directory a relative `record` path is written under (borrowed; must outlive the ctx). */
void            es_proto_set_record_base(es_proto_ctx_t *p, const char *dir);

/* Lifecycle preamble/postamble (Twilio connected+start / stop; no-op for native). */
void es_proto_send_start(es_proto_ctx_t *p, es_ws_t *ws);
/* Call once per frame of caller audio, sent (audio_sent=1) or withheld by pause or a masking
 * window (0), with a monotonic clock in ms: lets an adapter keep an idle session alive. */
void es_proto_tick(es_proto_ctx_t *p, es_ws_t *ws, long now_ms, int audio_sent);
void es_proto_send_stop (es_proto_ctx_t *p, es_ws_t *ws);

/* Outbound caller audio (L16) -> wire (native binary / Twilio media JSON). */
void es_proto_send_audio(es_proto_ctx_t *p, es_ws_t *ws, const int16_t *pcm, size_t nsamples);

/* Echo a Twilio mark back to the agent (playback of preceding audio finished). */
void es_proto_send_mark(es_proto_ctx_t *p, es_ws_t *ws, const char *name);

/* Forward a caller DTMF digit to the agent (Twilio dtmf event / native {"type":"dtmf"}). */
void es_proto_send_dtmf(es_proto_ctx_t *p, es_ws_t *ws, const char *digit);

/* Inbound: parse one wire message and drive the sink. */
void es_proto_on_text  (es_proto_ctx_t *p, const char *data, size_t len, const es_proto_sink_t *sink);
void es_proto_on_binary(es_proto_ctx_t *p, const void *data, size_t len, const es_proto_sink_t *sink);

#endif /* ES_PROTO_H */
