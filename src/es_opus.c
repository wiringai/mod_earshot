/*
 * es_opus — see es_opus.h.
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#include "es_opus.h"
#include <stdlib.h>
#include <string.h>

int es_opus_rate_ok(int hz)
{
    return hz == 8000 || hz == 12000 || hz == 16000 || hz == 24000 || hz == 48000;
}

int es_opus_frame_ok(int ms) { return ms == 20 || ms == 40 || ms == 60; }

#ifdef ES_HAVE_OPUS
#include <opus.h>

/* Encoder effort, 0 to 10. Speech at telephone bitrates gains little above the middle of
 * the range, and the cost is paid on every call's media thread. */
#ifndef ES_OPUS_COMPLEXITY
#define ES_OPUS_COMPLEXITY 5
#endif

struct es_opus {
    OpusEncoder *enc;
    OpusDecoder *dec;
    int          rate;
    size_t       frame;                      /* samples in one packet */
    size_t       held;                       /* samples waiting in pend[] */
    int16_t      pend[2880];                 /* up to one 60 ms frame at 48 kHz */
};

int es_opus_available(void) { return 1; }

es_opus_t *es_opus_create(int rate, int bitrate, int frame_ms)
{
    es_opus_t *o;
    int err = 0;
    if (!frame_ms) frame_ms = 20;
    if (!es_opus_rate_ok(rate) || !es_opus_frame_ok(frame_ms)) return NULL;
    if (!(o = calloc(1, sizeof(*o)))) return NULL;
    o->rate  = rate;
    o->frame = (size_t) rate / 1000 * (size_t) frame_ms;
    o->enc = opus_encoder_create(rate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!o->enc || err != OPUS_OK) { es_opus_destroy(o); return NULL; }
    o->dec = opus_decoder_create(rate, 1, &err);
    if (!o->dec || err != OPUS_OK) { es_opus_destroy(o); return NULL; }

    if (bitrate > 0) {
        if (bitrate < ES_OPUS_BITRATE_MIN) bitrate = ES_OPUS_BITRATE_MIN;
        if (bitrate > ES_OPUS_BITRATE_MAX) bitrate = ES_OPUS_BITRATE_MAX;
        opus_encoder_ctl(o->enc, OPUS_SET_BITRATE(bitrate));
    }
    opus_encoder_ctl(o->enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    /* A WebSocket is TCP: nothing is lost on the way, so loss protection would only spend
     * bits. Discontinuous transmission is off too: the agent's speech detection wants a
     * steady stream, silence included. */
    opus_encoder_ctl(o->enc, OPUS_SET_INBAND_FEC(0));
    opus_encoder_ctl(o->enc, OPUS_SET_PACKET_LOSS_PERC(0));
    opus_encoder_ctl(o->enc, OPUS_SET_DTX(0));
    opus_encoder_ctl(o->enc, OPUS_SET_COMPLEXITY(ES_OPUS_COMPLEXITY));
    return o;
}

void es_opus_destroy(es_opus_t *o)
{
    if (!o) return;
    if (o->enc) opus_encoder_destroy(o->enc);
    if (o->dec) opus_decoder_destroy(o->dec);
    free(o);
}

static void es_opus_one(es_opus_t *o, const int16_t *frame, es_opus_emit_fn emit, void *user)
{
    uint8_t pkt[ES_OPUS_MAX_PACKET];
    opus_int32 n = opus_encode(o->enc, frame, (int) o->frame, pkt, (opus_int32) sizeof pkt);
    if (n > 0 && emit) emit(user, pkt, (size_t) n);
}

void es_opus_encode(es_opus_t *o, const int16_t *pcm, size_t nsamples, es_opus_emit_fn emit, void *user)
{
    if (!o || !pcm) return;
    if (o->held) {                                       /* finish the frame left over from last time */
        size_t want = o->frame - o->held, take = nsamples < want ? nsamples : want;
        memcpy(o->pend + o->held, pcm, take * sizeof(int16_t));
        o->held += take; pcm += take; nsamples -= take;
        if (o->held < o->frame) return;
        es_opus_one(o, o->pend, emit, user);
        o->held = 0;
    }
    while (nsamples >= o->frame) {
        es_opus_one(o, pcm, emit, user);
        pcm += o->frame; nsamples -= o->frame;
    }
    if (nsamples) {
        memcpy(o->pend, pcm, nsamples * sizeof(int16_t));
        o->held = nsamples;
    }
}

int es_opus_decode(es_opus_t *o, const uint8_t *pkt, size_t len, int16_t *out)
{
    int n;
    if (!o || !pkt || !len || !out || len > 65535) return -1;
    n = opus_decode(o->dec, pkt, (opus_int32) len, out, ES_OPUS_MAX_SAMPLES, 0);
    return n > 0 ? n : -1;
}

void es_opus_decoder_reset(es_opus_t *o)
{
    if (o && o->dec) opus_decoder_ctl(o->dec, OPUS_RESET_STATE);
}

#else  /* built without libopus */

int        es_opus_available(void) { return 0; }
es_opus_t *es_opus_create(int rate, int bitrate, int frame_ms) { (void) rate; (void) bitrate; (void) frame_ms; return NULL; }
void       es_opus_destroy(es_opus_t *o) { (void) o; }
void       es_opus_encode(es_opus_t *o, const int16_t *pcm, size_t nsamples, es_opus_emit_fn emit, void *user)
{ (void) o; (void) pcm; (void) nsamples; (void) emit; (void) user; }
int        es_opus_decode(es_opus_t *o, const uint8_t *pkt, size_t len, int16_t *out)
{ (void) o; (void) pkt; (void) len; (void) out; return -1; }
void       es_opus_decoder_reset(es_opus_t *o) { (void) o; }

#endif
