/*
 * es_opus: what the module sends as Opus decodes to the same sound, whatever the rate and
 * however the caller's audio is cut into calls; damaged packets are refused, never played.
 * Built without libopus, it checks that everything fails cleanly instead.
 */
#include "../src/es_opus.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define MAXPK 4000
static struct { uint8_t d[ES_OPUS_MAX_PACKET]; size_t n; } pk[MAXPK];
static size_t npk, nbytes;
static void emit(void *u, const uint8_t *p, size_t n)
{
    (void) u;
    if (npk < MAXPK && n <= ES_OPUS_MAX_PACKET) { memcpy(pk[npk].d, p, n); pk[npk].n = n; npk++; }
    nbytes += n;
}

/* strength of one frequency in a block of samples (Goertzel), as an amplitude */
static double tone_amp(const int16_t *x, size_t n, double hz, int rate)
{
    double w = 2.0 * M_PI * hz / rate, c = 2.0 * cos(w), s0, s1 = 0, s2 = 0;
    size_t i;
    for (i = 0; i < n; i++) { s0 = x[i] + c * s1 - s2; s2 = s1; s1 = s0; }
    return 2.0 * sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double) n;
}

static void tone(int16_t *x, size_t n, double hz, int rate, double amp)
{
    size_t i;
    for (i = 0; i < n; i++) x[i] = (int16_t) (amp * sin(2.0 * M_PI * hz * (double) i / rate));
}

static uint32_t rs = 0x9e3779b9u;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }

/* two seconds of a 440 Hz tone through encode and decode, fed in pieces of `chunk` samples
 * (0 = random sizes) */
static void round_trip(int rate, int bitrate, size_t chunk)
{
    size_t total = (size_t) rate * 2, i = 0, out_n = 0, k;
    int16_t *in = malloc(total * sizeof(int16_t)), *out = malloc((total + ES_OPUS_MAX_SAMPLES) * sizeof(int16_t));
    es_opus_t *o = es_opus_create(rate, bitrate, 0);
    CHECK(o != NULL, "create at %d Hz", rate);
    if (!o) { free(in); free(out); return; }
    tone(in, total, 440.0, rate, 8000.0);
    npk = 0; nbytes = 0;
    while (i < total) {
        size_t n = chunk ? chunk : 1 + rnd() % 700;
        if (n > total - i) n = total - i;
        es_opus_encode(o, in + i, n, emit, NULL);
        i += n;
    }
    CHECK(npk == 100, "%d Hz, chunk %zu: %zu packets for 2 s, expected 100", rate, chunk, npk);
    for (k = 0; k < npk; k++) {
        int n = es_opus_decode(o, pk[k].d, pk[k].n, out + out_n);
        CHECK(n == rate / 50, "%d Hz: packet %zu decoded to %d samples, expected %d", rate, k, n, rate / 50);
        if (n > 0) out_n += (size_t) n;
    }
    if (out_n > (size_t) rate) {            /* judge the second half: the codec has settled */
        const int16_t *tail = out + out_n - (size_t) rate / 2;
        double a440 = tone_amp(tail, (size_t) rate / 2, 440.0, rate);
        double a1k  = tone_amp(tail, (size_t) rate / 2, 1000.0, rate);
        CHECK(a440 > 5000.0 && a440 < 11000.0, "%d Hz at %d bit/s: tone came back at amplitude %.0f, sent 8000", rate, bitrate, a440);
        CHECK(a1k < 400.0, "%d Hz: %.0f of a frequency that was never sent", rate, a1k);
    }
    if (bitrate > 0) {
        double bps = (double) nbytes * 8.0 / 2.0;
        if (bitrate < ES_OPUS_BITRATE_MIN) bitrate = ES_OPUS_BITRATE_MIN;   /* what the codec was given */
        if (bitrate > ES_OPUS_BITRATE_MAX) bitrate = ES_OPUS_BITRATE_MAX;
        CHECK(bps < bitrate * 1.25, "%d Hz: asked for %d bit/s, got %.0f", rate, bitrate, bps);
    }
    es_opus_destroy(o);
    free(in); free(out);
}

int main(void)
{
    static const int rates[] = { 8000, 12000, 16000, 24000, 48000 };
    int16_t out[ES_OPUS_MAX_SAMPLES];
    size_t r, i;

    CHECK(es_opus_rate_ok(16000) && !es_opus_rate_ok(11025) && !es_opus_rate_ok(0) && !es_opus_rate_ok(-1),
          "rate check");
    CHECK(es_opus_create(11025, 0, 0) == NULL, "a rate Opus does not have is refused");
    es_opus_destroy(NULL);
    es_opus_decoder_reset(NULL);
    es_opus_encode(NULL, out, 10, emit, NULL);
    CHECK(es_opus_decode(NULL, (const uint8_t *) "x", 1, out) == -1, "decode without a codec");

    if (!es_opus_available()) {
        CHECK(es_opus_create(16000, 0, 0) == NULL, "no libopus: create must fail");
        printf(fails ? "opus: %d FAILED\n" : "opus: built without libopus; refusals ok\n", fails);
        return fails ? 1 : 0;
    }

    for (r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        round_trip(rates[r], 0, (size_t) rates[r] / 50);     /* exactly one frame per call */
        round_trip(rates[r], 0, 160);                        /* an 8 kHz channel's frames */
        round_trip(rates[r], 0, 0);                          /* ragged, as a resampler gives */
    }
    round_trip(8000, 8000, 160);
    round_trip(16000, 16000, 320);
    round_trip(16000, 32000, 320);
    round_trip(16000, 1, 320);                               /* below the floor: raised to it */
    round_trip(16000, 100000000, 320);                       /* above the ceiling */

    {   /* longer packets: 40 and 60 ms of audio each, nothing lost between them */
        static const int ms[] = { 40, 60 };
        int16_t in[16000]; size_t m, k, got;
        tone(in, 16000, 440.0, 16000, 8000.0);
        CHECK(es_opus_create(16000, 0, 30) == NULL && es_opus_create(16000, 0, 120) == NULL, "odd packet lengths are refused");
        for (m = 0; m < 2; m++) {
            es_opus_t *o = es_opus_create(16000, 0, ms[m]);
            CHECK(o != NULL, "create with %d ms packets", ms[m]);
            if (!o) continue;
            npk = 0; got = 0;
            for (k = 0; k < 16000; k += 160) es_opus_encode(o, in + k, 160, emit, NULL);
            CHECK(npk == (size_t) (1000 / ms[m]), "%d ms packets: %zu in 1 s", ms[m], npk);
            for (k = 0; k < npk; k++) { int n = es_opus_decode(o, pk[k].d, pk[k].n, out); if (n > 0) got += (size_t) n; }
            CHECK(got == npk * 16 * (size_t) ms[m], "%d ms packets decoded to %zu samples", ms[m], got);
            es_opus_destroy(o);
        }
    }

    {   /* a packet encoded at one rate and frame length decodes at another */
        es_opus_t *a = es_opus_create(48000, 0, 0), *b = es_opus_create(8000, 0, 0);
        int16_t in[960]; int n;
        tone(in, 960, 440.0, 48000, 8000.0);
        npk = 0; es_opus_encode(a, in, 960, emit, NULL);
        CHECK(npk == 1, "one 20 ms packet at 48 kHz");
        n = es_opus_decode(b, pk[0].d, pk[0].n, out);
        CHECK(n == 160, "a 48 kHz packet decoded at 8 kHz gives %d samples, expected 160", n);
        es_opus_destroy(a); es_opus_destroy(b);
    }

    {   /* damaged and random packets: refused or decoded, never out of bounds (run this
         * under the sanitizers), and the decoder still works afterwards */
        es_opus_t *o = es_opus_create(16000, 0, 0);
        int16_t in[320]; uint8_t junk[2000]; long iters = 200000, it; int n;
        const char *e = getenv("EARSHOT_FUZZ_ITERS");
        if (e && atol(e) > 0) iters = atol(e);
        tone(in, 320, 440.0, 16000, 8000.0);
        npk = 0; es_opus_encode(o, in, 320, emit, NULL);
        for (it = 0; it < iters; it++) {
            size_t len = 1 + rnd() % (it % 50 == 0 ? sizeof junk : 80);
            if (it % 3 == 0) {                               /* a real packet with damage */
                len = pk[0].n; memcpy(junk, pk[0].d, len);
                junk[rnd() % len] ^= (uint8_t) (1u << (rnd() % 8));
                if (it % 6 == 0) len = 1 + rnd() % len;
            } else {
                for (i = 0; i < len; i++) junk[i] = (uint8_t) rnd();
            }
            n = es_opus_decode(o, junk, len, out);
            CHECK(n == -1 || (n > 0 && n <= ES_OPUS_MAX_SAMPLES), "decode returned %d", n);
            if (it % 1000 == 0) es_opus_decoder_reset(o);
        }
        CHECK(es_opus_decode(o, junk, 0, out) == -1, "empty packet");
        CHECK(es_opus_decode(o, junk, 70000, out) == -1, "a packet longer than Opus allows");
        n = es_opus_decode(o, pk[0].d, pk[0].n, out);
        CHECK(n == 320, "a good packet after the bad ones: %d samples", n);
        es_opus_destroy(o);
    }

    {   /* cost: one minute of speech-band audio encoded and decoded, as a share of real time */
        es_opus_t *o = es_opus_create(16000, 0, 0);
        int16_t in[320]; clock_t t0; double enc_s, dec_s; size_t k, f;
        t0 = clock(); nbytes = 0;
        for (f = 0; f < 3000; f++) {
            for (k = 0; k < 320; k++) in[k] = (int16_t) (3000.0 * sin(2 * M_PI * (200 + f % 37 * 40) * k / 16000.0) + (int) (rnd() % 600) - 300);
            npk = 0; es_opus_encode(o, in, 320, emit, NULL);
        }
        enc_s = (double) (clock() - t0) / CLOCKS_PER_SEC;
        t0 = clock();
        for (f = 0; f < 3000; f++) es_opus_decode(o, pk[0].d, pk[0].n, out);
        dec_s = (double) (clock() - t0) / CLOCKS_PER_SEC;
        printf("opus: 60 s at 16 kHz: encode %.3f s (%.2f%% of one core per call), decode %.3f s (%.2f%%), %.1f kbit/s\n",
               enc_s, enc_s / 60 * 100, dec_s, dec_s / 60 * 100, (double) nbytes * 8 / 60 / 1000);
        es_opus_destroy(o);
    }

    printf(fails ? "opus: %d FAILED\n" : "opus: ok\n", fails);
    return fails ? 1 : 0;
}
