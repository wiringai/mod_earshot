/*
 * es_opus — Opus on the WebSocket, for links where 64 kbit/s per call is too much.
 * A thin layer over libopus: mono, 20/40/60 ms packets out, any legal packet in. No FreeSWITCH
 * dependency, so it is unit-tested off-box (../test/test_opus.c).
 *
 * Built against libopus when it is installed (ES_HAVE_OPUS); without it every call here
 * fails cleanly and es_opus_available() says so, and the module refuses codec=opus.
 *
 * One es_opus_t holds an encoder and a decoder with separate state: the encoder is used
 * from the media thread only, the decoder from the receive thread only.
 *
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#ifndef ES_OPUS_H
#define ES_OPUS_H

#include <stdint.h>
#include <stddef.h>

#define ES_OPUS_MAX_PACKET   1500        /* bytes; one 20 ms mono packet never comes near it */
#define ES_OPUS_MAX_SAMPLES  5760        /* 120 ms at 48 kHz: the longest packet Opus allows */
#define ES_OPUS_BITRATE_MIN  6000
#define ES_OPUS_BITRATE_MAX  128000

typedef struct es_opus es_opus_t;

int  es_opus_available(void);            /* 1 when built with libopus */
int  es_opus_rate_ok(int hz);            /* 8000, 12000, 16000, 24000 or 48000 */

int  es_opus_frame_ok(int ms);           /* 20, 40 or 60 */

/* rate: one of the above. bitrate: bits per second, or 0 for libopus' own choice for the
 * rate (about 11 kbit/s at 8 kHz, 19 at 16 kHz). frame_ms: how much audio one packet
 * carries, 20, 40 or 60 (0 = 20); longer packets mean fewer headers on the wire and that
 * much more delay. NULL if Opus is not built in, the rate or frame length is not one of
 * these, or libopus refuses. */
es_opus_t *es_opus_create(int rate, int bitrate, int frame_ms);
void       es_opus_destroy(es_opus_t *o);

/* Encode caller audio. Takes any number of samples, keeps what does not fill a
 * packet for the next call, and calls `emit` once per finished packet. */
typedef void (*es_opus_emit_fn)(void *user, const uint8_t *pkt, size_t len);
void es_opus_encode(es_opus_t *o, const int16_t *pcm, size_t nsamples, es_opus_emit_fn emit, void *user);

/* Decode one packet from the agent into `out` (room for ES_OPUS_MAX_SAMPLES). The packet
 * may have been encoded at any rate and frame length; the result is at this object's
 * rate. Returns the number of samples, or -1 for a packet libopus rejects. */
int  es_opus_decode(es_opus_t *o, const uint8_t *pkt, size_t len, int16_t *out);

/* A new connection: the agent's stream starts again, so forget the old one's decoder state. */
void es_opus_decoder_reset(es_opus_t *o);

#endif /* ES_OPUS_H */
