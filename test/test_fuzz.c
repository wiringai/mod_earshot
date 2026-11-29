/* What an agent can send, sent wrong: every adapter is fed a few hundred thousand damaged
 * messages and must neither crash nor read or write outside its buffers.
 *
 * The messages are the ones each vendor really sends (the seeds below), then damaged the
 * ways a broken or hostile agent would: cut short, bytes flipped, numbers pushed to their
 * limits, pieces repeated or swapped, random bytes spliced in, and pure noise. Binary
 * frames get the same treatment, and the protobuf reader is also fed directly.
 *
 * The sequence is fixed (same seed every run), so a failure is reproducible. It only means
 * something when built with -fsanitize=address,undefined, which the `sanitize` CI job does;
 * built plain it still catches a crash. EARSHOT_FUZZ_ITERS sets the messages per adapter
 * (default 20000).
 *
 * Runs on the test-only <switch.h> stub: the adapters' own code is the real code; JSON
 * parsing, base64 and resampling are the stub's, and FreeSWITCH's are exercised by the live
 * rig's `hostile` scenario instead. */
#include <switch.h>
#include "es_proto.h"
#include "es_codec.h"
#include "es_pb.h"
#include "es_cmdguard.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return (uint32_t) (rng_state >> 16);
}
static size_t below(size_t n) { return n ? rnd() % n : 0; }

static unsigned long n_audio, n_clear, n_cmd, n_other;
static void on_audio(void *u, const int16_t *pcm, size_t n)
{
    volatile int16_t touch = 0; size_t i;
    (void) u;
    for (i = 0; i < n; i++) touch ^= pcm[i];   /* read all of it: an overstated length is an error */
    (void) touch; n_audio++;
}
static void on_clear(void *u) { (void) u; n_clear++; }
static void on_str(void *u, const char *s) { (void) u; if (s) (void) strlen(s); n_other++; }
static void on_command(void *u, const char *action, const char *api, const char *arg, const char *id)
{
    (void) u;
    if (action) (void) strlen(action);
    if (api) (void) strlen(api);
    if (arg) (void) strlen(arg);
    if (id) (void) strlen(id);
    n_cmd++;
}
static void on_transcript(void *u, const char *t, int fin) { (void) u; (void) fin; if (t) (void) strlen(t); n_other++; }

static const char *B64 = "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8gISIjJCUmJygpKissLS4vMDEyMzQ1Njc4OTo7PD0+P0BB";

static const char *SEEDS[] = {
    /* the control channel, honoured in every protocol */
    "{\"type\":\"command\",\"action\":\"transfer\",\"extension\":\"1000\",\"dialplan\":\"XML\",\"context\":\"default\",\"id\":\"c1\"}",
    "{\"type\":\"command\",\"action\":\"hangup\",\"cause\":\"NORMAL_CLEARING\",\"id\":\"c2\"}",
    "{\"type\":\"command\",\"action\":\"send_dtmf\",\"digits\":\"12#\",\"id\":\"c3\"}",
    "{\"type\":\"command\",\"action\":\"setvar\",\"name\":\"lead_id\",\"value\":\"42\",\"id\":\"c4\"}",
    "{\"type\":\"command\",\"action\":\"play\",\"file\":\"tone_stream://%(200,0,440)\",\"id\":\"c5\"}",
    "{\"type\":\"command\",\"action\":\"record\",\"file\":\"calls/a.wav\",\"id\":\"c6\"}",
    "{\"type\":\"command\",\"action\":\"record\",\"file\":\"../../etc/passwd\",\"stop\":\"true\",\"id\":\"c7\"}",
    "{\"type\":\"command\",\"action\":\"bridge\",\"to\":\"sofia/gateway/x/1000\",\"id\":\"c8\"}",
    /* native / mod_audio_stream dialect */
    "{\"type\":\"streamAudio\",\"data\":{\"audioDataType\":\"raw\",\"sampleRate\":8000,\"audioData\":\"%B\"}}",
    "{\"type\":\"streamAudio\",\"data\":{\"audioDataType\":\"wav\",\"sampleRate\":48000,\"audioData\":\"%B\"}}",
    "{\"type\":\"playAudio\",\"data\":{\"audio\":\"%B\",\"codec\":\"pcmu\"}}",
    "{\"event\":\"media\",\"media\":{\"payload\":\"%B\"}}",
    "{\"control\":{\"command\":\"clear\"}}",
    "{\"type\":\"clear\"}",
    "{\"type\":\"mark\",\"mark\":{\"name\":\"m1\"}}",
    "{\"type\":\"dtmf\",\"digit\":\"5\"}",
    /* Twilio */
    "{\"event\":\"media\",\"streamSid\":\"MZ1\",\"media\":{\"payload\":\"%B\"}}",
    "{\"event\":\"mark\",\"streamSid\":\"MZ1\",\"mark\":{\"name\":\"utt\"}}",
    "{\"event\":\"clear\",\"streamSid\":\"MZ1\"}",
    "{\"event\":\"dtmf\",\"dtmf\":{\"digit\":\"9\"}}",
    /* OpenAI Realtime */
    "{\"type\":\"response.output_audio.delta\",\"delta\":\"%B\"}",
    "{\"type\":\"response.audio.delta\",\"delta\":\"%B\"}",
    "{\"type\":\"input_audio_buffer.speech_started\",\"audio_start_ms\":120}",
    "{\"type\":\"session.created\",\"session\":{\"id\":\"s1\"}}",
    "{\"type\":\"error\",\"error\":{\"message\":\"bad\"}}",
    /* Deepgram Voice Agent, Vapi */
    "{\"type\":\"UserStartedSpeaking\"}",
    "{\"type\":\"AgentAudioDone\"}",
    "{\"type\":\"user-interrupted\"}",
    "{\"type\":\"speech-update\",\"role\":\"user\",\"status\":\"started\"}",
    /* AssemblyAI, Cartesia */
    "{\"type\":\"Turn\",\"transcript\":\"hello there\",\"end_of_turn\":true}",
    "{\"type\":\"transcript\",\"text\":\"hello\",\"is_final\":false}",
    /* ElevenLabs */
    "{\"type\":\"audio\",\"audio_event\":{\"audio_base_64\":\"%B\",\"event_id\":1}}",
    "{\"type\":\"conversation_initiation_metadata\",\"conversation_initiation_metadata_event\":"
        "{\"agent_output_audio_format\":\"pcm_16000\",\"user_input_audio_format\":\"ulaw_8000\"}}",
    "{\"type\":\"ping\",\"ping_event\":{\"event_id\":7,\"ping_ms\":20}}",
    "{\"type\":\"interruption\",\"interruption_event\":{\"event_id\":3}}",
    /* Gemini Live */
    "{\"setupComplete\":{}}",
    "{\"serverContent\":{\"interrupted\":true}}",
    "{\"serverContent\":{\"modelTurn\":{\"parts\":[{\"inlineData\":{\"mimeType\":\"audio/pcm;rate=24000\",\"data\":\"%B\"}}]}}}",
    "{\"goAway\":{\"timeLeft\":\"10s\"}}",
};
#define NSEEDS (sizeof SEEDS / sizeof SEEDS[0])

static const char *EXTREMES[] = {
    "0", "-1", "1", "2147483647", "-2147483648", "4294967296", "99999999999999999999", "1e308", "-0.0",
    "null", "true", "{}", "[]", "\"\"", "8000", "7", "384000", "3", "NaN",
};
#define NEXTREMES (sizeof EXTREMES / sizeof EXTREMES[0])

/* One message: a seed with %B replaced by base64 of a random length, then damaged. Returns a
 * buffer of exactly len+1 bytes (NUL at len, as the transport hands it over), so one byte
 * read past the end is caught. */
static char *make_text(size_t *out_len)
{
    static char work[8192];
    const char *seed = SEEDS[below(NSEEDS)];
    size_t len = 0, i;
    char *out;
    int damage;

    for (i = 0; seed[i] && len < sizeof work - 600; i++) {
        if (seed[i] == '%' && seed[i + 1] == 'B') {
            size_t reps = below(5), cut = below(strlen(B64) + 1), r;
            for (r = 0; r < reps && len < sizeof work - 300; r++) { memcpy(work + len, B64, strlen(B64)); len += strlen(B64); }
            memcpy(work + len, B64, cut); len += cut;
            i++;
        } else {
            work[len++] = seed[i];
        }
    }

    for (damage = (int) below(4); damage > 0 && len > 0; damage--) {
        switch (below(8)) {
        case 0: len = below(len + 1); break;                                    /* cut short */
        case 1: work[below(len)] ^= (char) (1u << below(8)); break;             /* one bit */
        case 2: work[below(len)] = (char) rnd(); break;                         /* one byte */
        case 3: {                                                               /* a number pushed to a limit */
            size_t at = below(len), end;
            while (at < len && (work[at] < '0' || work[at] > '9')) at++;
            end = at;
            while (end < len && work[end] >= '0' && work[end] <= '9') end++;
            if (at < len) {
                const char *x = EXTREMES[below(NEXTREMES)];
                size_t xl = strlen(x);
                if (len - (end - at) + xl < sizeof work) {
                    memmove(work + at + xl, work + end, len - end);
                    memcpy(work + at, x, xl);
                    len = len - (end - at) + xl;
                }
            }
            break;
        }
        case 4: {                                                               /* a piece repeated */
            size_t at = below(len), n = below(len - at) + 1;
            if (n > 400) n = 400;
            if (len + n < sizeof work) { memmove(work + at + n, work + at, len - at); len += n; }
            break;
        }
        case 5: {                                                               /* noise spliced in */
            size_t at = below(len), n = below(24) + 1, k;
            if (len + n < sizeof work) {
                memmove(work + at + n, work + at, len - at);
                for (k = 0; k < n; k++) work[at + k] = (char) rnd();
                len += n;
            }
            break;
        }
        case 6: {                                                               /* quotes and braces dropped */
            size_t at = below(len);
            if (work[at] == '"' || work[at] == '{' || work[at] == '}' || work[at] == ':')
                { memmove(work + at, work + at + 1, len - at - 1); len--; }
            break;
        }
        default: {                                                              /* a control character or a NUL */
            static const char bad[] = { '\0', '\n', '\r', '\t', 0x1b, 0x7f, ';', '|', '`', '$' };
            work[below(len)] = bad[below(sizeof bad)];
            break;
        }
        }
    }
    if (below(40) == 0) { for (i = 0, len = below(300); i < len; i++) work[i] = (char) rnd(); }   /* pure noise */
    if (below(60) == 0) {                                                                         /* deep nesting */
        size_t depth = 40 + below(60);
        for (len = 0, i = 0; i < depth; i++) { memcpy(work + len, "{\"a\":", 5); len += 5; }
    }

    out = malloc(len + 1);
    memcpy(out, work, len);
    out[len] = 0;
    *out_len = len;
    return out;
}

static uint8_t *make_binary(size_t *out_len)
{
    size_t len = below(8) == 0 ? below(9000) : below(700), i;
    uint8_t *out = malloc(len + 1);          /* the transport ends every message with a NUL, binary too */
    for (i = 0; i < len; i++) out[i] = (uint8_t) rnd();
    out[len] = 0;
    if (len > 12 && below(2)) {              /* a real Pipecat audio frame, then damaged */
        uint8_t pcm[320] = { 0 };
        uint8_t frame[512];
        size_t n = es_pb_encode_audio(frame, sizeof frame, pcm, below(321), (uint32_t) (8000 << below(3)));
        if (n && n <= len) {
            memcpy(out, frame, n);
            len = n;
            for (i = below(3); i > 0; i--) out[below(len)] ^= (uint8_t) (1u << below(8));
            if (below(3) == 0) len = below(len + 1);
            out[len] = 0;
        }
    }
    *out_len = len;
    return out;
}

int main(void)
{
    static const struct { es_proto_kind_t kind; es_codec_t codec; int wire, chan; const char *name; } P[] = {
        { ES_PROTO_NATIVE,     ES_CODEC_L16,  8000,  8000,  "native" },
        { ES_PROTO_NATIVE,     ES_CODEC_PCMU, 8000,  16000, "native, mu-law, resampled" },
        { ES_PROTO_NATIVE,     ES_CODEC_OPUS, 16000, 16000, "native, opus" },   /* skipped without libopus */
        { ES_PROTO_TWILIO,     ES_CODEC_PCMU, 8000,  8000,  "twilio" },
        { ES_PROTO_OPENAI,     ES_CODEC_PCMU, 8000,  8000,  "openai" },
        { ES_PROTO_DEEPGRAM,   ES_CODEC_L16,  16000, 8000,  "deepgram" },
        { ES_PROTO_ELEVENLABS, ES_CODEC_L16,  16000, 8000,  "elevenlabs" },
        { ES_PROTO_GEMINI,     ES_CODEC_L16,  16000, 8000,  "gemini" },
        { ES_PROTO_PIPECAT,    ES_CODEC_L16,  16000, 8000,  "pipecat" },
        { ES_PROTO_VAPI,       ES_CODEC_L16,  16000, 8000,  "vapi" },
        { ES_PROTO_ASSEMBLYAI, ES_CODEC_L16,  16000, 8000,  "assemblyai" },
        { ES_PROTO_CARTESIA,   ES_CODEC_L16,  16000, 8000,  "cartesia" },
    };
    const char *env = getenv("EARSHOT_FUZZ_ITERS");
    long iters = env && atol(env) > 0 ? atol(env) : 20000, i;
    es_proto_sink_t sink;
    size_t k;

    memset(&sink, 0, sizeof sink);
    sink.on_audio = on_audio; sink.on_clear = on_clear; sink.on_mark = on_str; sink.on_dtmf = on_str;
    sink.on_command = on_command; sink.on_json = on_str; sink.on_play_file = on_str; sink.on_transcript = on_transcript;

    for (k = 0; k < sizeof P / sizeof P[0]; k++) {
        es_proto_ctx_t *p = es_proto_create(P[k].kind, P[k].codec, P[k].wire, P[k].chan, "call", "uuid", NULL);
        if (!p && P[k].codec == ES_CODEC_OPUS) { printf("  %-28s skipped: built without libopus\n", P[k].name); continue; }
        es_proto_set_setvar_allow(p, "lead_id,disposition");
        es_proto_set_cmd_policy(p, "XML", "/var/recordings", "tone_stream");
        es_proto_set_record_base(p, "/var/recordings");
        n_audio = n_clear = n_cmd = n_other = 0;
        for (i = 0; i < iters; i++) {
            size_t len;
            if (below(4)) {
                char *t = make_text(&len);
                es_proto_on_text(p, t, len, &sink);
                free(t);
            } else {
                uint8_t *b = make_binary(&len);
                es_proto_on_binary(p, b, len, &sink);
                free(b);
            }
            if (below(500) == 0) es_proto_send_start(p, (es_ws_t *) 0x1);   /* a reconnect in the middle */
        }
        es_proto_destroy(p);
        if ((P[k].kind == ES_PROTO_ASSEMBLYAI || P[k].kind == ES_PROTO_CARTESIA) && n_audio) {
            printf("  !! FAIL %s is a transcriber, yet %lu of its messages were played into the call\n", P[k].name, n_audio);
            return 1;
        }
        printf("  %-28s %ld messages: %lu played, %lu clears, %lu commands, %lu other\n",
               P[k].name, iters, n_audio, n_clear, n_cmd, n_other);
    }

    /* the protobuf reader and the argument guards, directly */
    for (i = 0; i < iters * 5; i++) {
        size_t len; uint8_t *b = make_binary(&len);
        es_pb_frame_t f;
        (void) es_pb_decode_frame(b, len, &f);
        free(b);
    }
    for (i = 0; i < iters; i++) {
        size_t len; char *t = make_text(&len);
        (void) es_cmd_text_ok(t); (void) es_cmd_token_ok(t); (void) es_cmd_recpath_ok(t); (void) es_cmd_leg_ok(t);
        (void) es_cmd_dialplan_ok(t); (void) es_cmd_varname_ok(t); (void) es_cmd_name_in_list("a,b,lead_id", t);
        (void) es_cmd_dialplan_allowed("XML,custom", t); (void) es_cmd_media_ok("tone_stream,http", t);
        (void) es_cmd_record_ok("/var/recordings,/tmp", "http", t);
        free(t);
    }
    printf("fuzz: no crash\n");
    return 0;
}
