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

    {   /* what counts as audible */
        int16_t z[160], q[160], s[160];
        size_t i;
        memset(z, 0, sizeof z);
        for (i = 0; i < 160; i++) { q[i] = (int16_t) (i % 2 ? 8 : -8); s[i] = 0; }
        s[80] = -2000;
        CHECK(!es_turn_audible(z, 160) && !es_turn_audible(q, 160) && es_turn_audible(s, 160), "audible");
        CHECK(!es_turn_audible(NULL, 160) && !es_turn_audible(s, 0), "audible: nothing to look at");
    }

    printf(fails ? "turn: %d FAILED\n" : "turn: ok\n", fails);
    return fails ? 1 : 0;
}
