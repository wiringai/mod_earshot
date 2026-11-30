/*
 * es_turn: the caller's wait for the agent, from a timeline of who was audible when.
 * Times are in milliseconds here and multiplied up; frames are 20 ms.
 */
#include "../src/es_turn.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
#define MS(x) ((int64_t) (x) * 1000)

static es_turn_t t;
static es_turn_result_t last;
static int measured;

/* play frames from `from` up to (not including) `to`; the agent is audible in [a0, a1) */
static void frames(int from, int to, int a0, int a1)
{
    int ms;
    for (ms = from; ms < to; ms += 20) {
        es_turn_result_t r;
        if (es_turn_agent_frame(&t, MS(ms), ms >= a0 && ms < a1, &r)) { last = r; measured++; }
    }
}

/* A block of noise at about the RMS level asked for (a fixed sequence: the same every run). */
static uint32_t seed = 12345;
static void fill(int16_t *pcm, size_t n, int rms)
{
    size_t i;
    for (i = 0; i < n; i++) {
        seed = seed * 1103515245u + 12345u;
        /* uniform in [-1, 1) has an RMS of 0.577 */
        pcm[i] = (int16_t) (((double) ((seed >> 8) & 0xffff) / 32768.0 - 1.0) * rms * 1.732);
    }
}

/* play 20 ms frames of 8 kHz audio from `from` up to `to`: a background at RMS `bg` (0 = true
 * silence) all the way, the agent speaking over it in [a0, a1) with a 60 ms gap between
 * words, and, when `noises`, a 60 ms burst eight times the background every 700 ms outside
 * the speech */
static void audio(int from, int to, int bg, int a0, int a1, int noises)
{
    int ms;
    for (ms = from; ms < to; ms += 20) {
        int16_t pcm[160];
        es_turn_result_t r;
        int speaking = ms >= a0 && ms < a1 && (ms - a0) % 400 < 340;
        int level = bg;
        if (speaking) level = 4000;
        else if (noises && ms % 700 < 60) level = bg * 8;
        if (level) fill(pcm, 160, level); else memset(pcm, 0, sizeof pcm);
        if (es_turn_agent_pcm(&t, MS(ms), pcm, 160, 8000, &r)) { last = r; measured++; }
    }
}

int main(void)
{
    /* The detector reports a stop 500 ms late; the module moves it back before calling. */

    /* 1. the plain case: caller speaks 1000..3000, agent answers at 3800 */
    es_turn_init(&t); measured = 0;
    frames(0, 1200, -1, -1);
    es_turn_caller_started(&t, MS(1000));
    frames(1200, 3500, -1, -1);
    es_turn_caller_stopped(&t, MS(3000));               /* known at 3500 */
    frames(3500, 5000, 3800, 5000);
    CHECK(measured == 1 && last.response_ms == 800, "plain turn: %d measured, %llu ms", measured, (unsigned long long) last.response_ms);
    CHECK(last.speech_ms == 2000 && last.n == 1 && last.caller_end == MS(3000), "plain turn: speech %llu ms", (unsigned long long) last.speech_ms);
    CHECK(t.turns == 1 && t.max_ms == 800 && t.last_ms == 800 && t.overlaps == 0, "plain turn totals");
    CHECK(es_turn_waiting_ms(&t, MS(5000)) == 0, "nobody is waiting after the answer");

    /* 2. a second, slower turn on the same call: the longest is kept, with where it was */
    es_turn_caller_started(&t, MS(6000));
    frames(5000, 8500, -1, -1);
    es_turn_caller_stopped(&t, MS(8000));
    frames(8500, 9000, -1, -1);
    CHECK(es_turn_waiting_ms(&t, MS(9000)) == 1000, "waiting 1000 ms so far, got %llu", (unsigned long long) es_turn_waiting_ms(&t, MS(9000)));
    frames(9000, 12000, 10200, 12000);
    CHECK(measured == 2 && last.response_ms == 2200 && last.n == 2, "second turn: %llu ms", (unsigned long long) last.response_ms);
    CHECK(t.max_ms == 2200 && t.max_end == MS(8000) && t.last_ms == 2200, "the longest turn and where it was");
    /* and a faster third does not replace it */
    es_turn_caller_started(&t, MS(13000));
    frames(12000, 14500, -1, -1);
    es_turn_caller_stopped(&t, MS(14000));
    frames(14500, 16000, 14600, 16000);
    CHECK(measured == 3 && last.response_ms == 600 && t.max_ms == 2200 && t.last_ms == 600, "third turn");

    /* 3. a fast agent answers before the detector has reported the stop */
    es_turn_init(&t); measured = 0;
    es_turn_caller_started(&t, MS(1000));
    frames(0, 2500, 2200, 2500);                        /* agent audible from 2200 */
    es_turn_caller_stopped(&t, MS(2000));               /* true end 2000, known only now */
    frames(2500, 3000, 2500, 3000);
    CHECK(measured == 1 && last.response_ms == 200, "answer inside the detector's delay: %d measured, %llu ms",
          measured, (unsigned long long) last.response_ms);

    /* 4. an agent that sends silence between answers: the silence is not an answer */
    es_turn_init(&t); measured = 0;
    es_turn_caller_started(&t, MS(1000));
    frames(0, 2500, -1, -1);
    es_turn_caller_stopped(&t, MS(2000));
    frames(2500, 4000, 3500, 4000);                     /* inaudible frames 2500..3500 change nothing */
    CHECK(measured == 1 && last.response_ms == 1500, "silence then speech: %llu ms", (unsigned long long) last.response_ms);

    /* 5. the agent talks over the caller and keeps going: an overlap, not a turn */
    es_turn_init(&t); measured = 0;
    frames(0, 1000, 500, 1000);
    es_turn_caller_started(&t, MS(1000));
    frames(1000, 2500, 1000, 2500);
    es_turn_caller_stopped(&t, MS(2000));
    frames(2500, 4000, 2500, 4000);
    CHECK(measured == 0 && t.turns == 0 && t.overlaps == 1, "talk-over: %d measured, %llu overlaps", measured, (unsigned long long) t.overlaps);
    CHECK(es_turn_waiting_ms(&t, MS(4000)) == 0, "nobody waits on an agent that is talking");

    /* 6. the caller interrupts, the agent stops, then answers: measured from the caller's end */
    es_turn_init(&t); measured = 0;
    frames(0, 1000, 0, 1000);
    es_turn_caller_started(&t, MS(1000));
    frames(1000, 2500, 1000, 1400);                     /* agent cut off at 1400 */
    es_turn_caller_stopped(&t, MS(2000));
    frames(2500, 4000, 3100, 4000);
    CHECK(measured == 1 && last.response_ms == 1100 && t.overlaps == 0, "after a barge-in: %d measured, %llu ms",
          measured, (unsigned long long) last.response_ms);

    /* 7. a pause in the caller's speech: the first stop is forgotten when they go on */
    es_turn_init(&t); measured = 0;
    es_turn_caller_started(&t, MS(1000));
    frames(0, 2500, -1, -1);
    es_turn_caller_stopped(&t, MS(2000));
    frames(2500, 2800, -1, -1);
    es_turn_caller_started(&t, MS(2700));
    frames(2800, 4500, -1, -1);
    es_turn_caller_stopped(&t, MS(4000));
    frames(4500, 6000, 4900, 6000);
    CHECK(measured == 1 && last.response_ms == 900, "pause then more speech: %d measured, %llu ms", measured, (unsigned long long) last.response_ms);

    /* 8. the agent's own pauses inside one answer do not make more turns; a caller the agent
     *    never answers is still waiting at the end */
    es_turn_init(&t); measured = 0;
    es_turn_caller_started(&t, MS(1000));
    frames(0, 2500, -1, -1);
    es_turn_caller_stopped(&t, MS(2000));
    frames(2500, 3500, 2600, 3500);
    frames(3500, 4200, -1, -1);                         /* 700 ms pause in the answer */
    frames(4200, 5000, 4200, 5000);
    CHECK(measured == 1 && t.turns == 1, "one answer in two pieces is one turn, got %d", measured);
    es_turn_caller_started(&t, MS(6000));
    frames(5000, 7500, -1, -1);
    es_turn_caller_stopped(&t, MS(7000));
    frames(7500, 12000, -1, -1);
    CHECK(measured == 1 && es_turn_waiting_ms(&t, MS(12000)) == 5000, "unanswered: waiting %llu ms", (unsigned long long) es_turn_waiting_ms(&t, MS(12000)));

    /* 9. odd input: a stop before its start, NULLs, time going nowhere */
    es_turn_init(&t); measured = 0;
    es_turn_caller_started(&t, MS(5000));
    es_turn_caller_stopped(&t, MS(4000));
    frames(5000, 6000, 5500, 6000);
    CHECK(measured == 1 && last.speech_ms == 0 && last.response_ms == 500, "a stop before its start is taken as the start");
    es_turn_init(NULL); es_turn_caller_started(NULL, 1); es_turn_caller_stopped(NULL, 1);
    CHECK(es_turn_agent_frame(NULL, 1, 1, NULL) == 0 && es_turn_waiting_ms(NULL, 1) == 0, "NULLs");
    es_turn_init(&t);
    es_turn_caller_stopped(&t, MS(1000));
    CHECK(es_turn_agent_frame(&t, MS(2000), 1, NULL) == 1, "a result with nowhere to put it");

    {   /* the level of a block */
        int16_t z[160], s[160];
        size_t i;
        memset(z, 0, sizeof z);
        for (i = 0; i < 160; i++) s[i] = (int16_t) (i % 2 ? 1000 : -1000);
        CHECK(es_turn_level(z, 160) == 0.0 && es_turn_level(s, 160) > 999.0 && es_turn_level(s, 160) < 1001.0, "level");
        CHECK(es_turn_level(NULL, 160) == 0.0 && es_turn_level(s, 0) == 0.0, "level: nothing to look at");
    }

    /* ---- from the audio itself: speech against silence and against a background ---- */

    /* 10. an agent that sends true silence between answers, as before */
    es_turn_init(&t); measured = 0;
    audio(0, 5200, 0, -1, -1, 0);
    es_turn_caller_started(&t, MS(3000));
    es_turn_caller_stopped(&t, MS(5000));
    audio(5200, 8000, 0, 5900, 8000, 0);
    CHECK(measured == 1 && last.response_ms == 900, "silence, then speech: %d measured, %llu ms", measured, (unsigned long long) last.response_ms);

    /* 11. the same call with an office playing under everything the agent sends: the
     *     background is not the agent talking, so the stop is not an overlap, and the wait
     *     is the same */
    es_turn_init(&t); measured = 0;
    audio(0, 2000, 180, 0, 2000, 0);                    /* a greeting first, over the background */
    audio(2000, 5200, 180, -1, -1, 0);
    es_turn_caller_started(&t, MS(3000));
    es_turn_caller_stopped(&t, MS(5000));
    audio(5200, 8000, 180, 5900, 8000, 0);
    CHECK(t.overlaps == 0, "a background is not the agent talking over the caller (%llu overlaps)", (unsigned long long) t.overlaps);
    CHECK(measured == 1 && last.response_ms == 900, "background, then speech: %d measured, %llu ms", measured, (unsigned long long) last.response_ms);

    /* 12. clicks and a voice in the background while the caller waits: too short to be an answer */
    es_turn_init(&t); measured = 0;
    audio(0, 5200, 180, -1, -1, 0);
    es_turn_caller_started(&t, MS(3000));
    es_turn_caller_stopped(&t, MS(5000));
    audio(5200, 9000, 180, 7500, 9000, 1);              /* 60 ms bursts eight times the background, every 700 ms */
    CHECK(measured == 1 && last.response_ms == 2500, "background noises are not the answer: %d measured, %llu ms",
          measured, (unsigned long long) last.response_ms);

    /* 13. the background is there from the first frame, before the agent has said anything:
     *     found within a few seconds */
    es_turn_init(&t); measured = 0;
    audio(0, 6200, 250, -1, -1, 0);
    es_turn_caller_started(&t, MS(4000));
    es_turn_caller_stopped(&t, MS(6000));
    audio(6200, 9000, 250, 7000, 9000, 0);
    CHECK(measured == 1 && last.response_ms == 1000 && t.overlaps == 0, "background from the start: %d measured, %llu ms, %llu overlaps",
          measured, (unsigned long long) last.response_ms, (unsigned long long) t.overlaps);

    /* 14. the agent really is talking over the caller, background or not: still an overlap */
    es_turn_init(&t); measured = 0;
    audio(0, 3000, 180, -1, -1, 0);
    es_turn_caller_started(&t, MS(4000));
    audio(3000, 6500, 180, 3500, 6500, 0);
    es_turn_caller_stopped(&t, MS(6000));
    audio(6500, 8000, 180, 6500, 8000, 0);
    CHECK(measured == 0 && t.overlaps == 1, "talk-over on a background: %d measured, %llu overlaps", measured, (unsigned long long) t.overlaps);

    /* 15. a long answer does not turn into background: the caller's next stop inside it is an overlap */
    es_turn_init(&t); measured = 0;
    audio(0, 2000, 180, -1, -1, 0);
    audio(2000, 42000, 180, 2000, 42000, 0);            /* 40 s of speech */
    es_turn_caller_started(&t, MS(39000));
    es_turn_caller_stopped(&t, MS(41000));
    audio(42000, 43000, 180, 42000, 43000, 0);
    CHECK(measured == 0 && t.overlaps == 1, "40 s of speech is still speech: %d measured, %llu overlaps", measured, (unsigned long long) t.overlaps);

    /* 16. a "background" as loud as speech is treated as the agent, as before */
    es_turn_init(&t); measured = 0;
    audio(0, 20000, 3000, -1, -1, 0);
    es_turn_caller_started(&t, MS(17000));
    es_turn_caller_stopped(&t, MS(19500));
    audio(20000, 21000, 3000, -1, -1, 0);
    CHECK(measured == 0 && t.overlaps == 1, "a loud steady sound is the agent: %llu overlaps", (unsigned long long) t.overlaps);

    /* 17. nothing to play, wideband frames, and bad arguments */
    es_turn_init(&t); measured = 0;
    es_turn_caller_stopped(&t, MS(1000));
    CHECK(es_turn_agent_pcm(&t, MS(1500), NULL, 0, 8000, NULL) == 0 && es_turn_waiting_ms(&t, MS(1500)) == 500, "nothing to play: still waiting");
    {
        int16_t w[320];
        int ms, done = 0;
        for (ms = 2000; ms < 3000; ms += 20) {
            fill(w, 320, 4000);
            if (es_turn_agent_pcm(&t, MS(ms), w, 320, 16000, &last)) done++;
        }
        CHECK(done == 1 && last.response_ms == 1000, "16 kHz frames: %d measured, %llu ms", done, (unsigned long long) last.response_ms);
        CHECK(es_turn_agent_pcm(NULL, 1, w, 320, 16000, NULL) == 0 && es_turn_agent_pcm(&t, MS(4000), w, 320, 0, NULL) == 0, "bad arguments");
    }

    printf(fails ? "turn: %d FAILED\n" : "turn: ok\n", fails);
    return fails ? 1 : 0;
}
