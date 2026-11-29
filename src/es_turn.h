/*
 * es_turn — how long the caller waited for the agent, turn by turn.
 *
 * Fed two things: when the caller's speech starts and stops (from the module's speech
 * detection, already corrected for its delay), and, for every frame put into the call,
 * whether the agent was audible in it. From those it works out, for each time the caller
 * stops talking, how long it was until the agent was next heard. Pure C, no FreeSWITCH and
 * no clock of its own (every time is passed in, in microseconds), so it is unit-tested
 * off-box (../test/test_turn.c).
 *
 * What counts and what does not:
 *   - The wait runs from the caller's last sound to the first frame in which the agent is
 *     heard speaking again after being quiet. Silence the agent sends is not an answer.
 *   - Nor is a background sound. Some agents mix a steady ambience (an office, a call
 *     centre) under everything they send, so their audio never falls silent. The level the
 *     agent's audio rests at between utterances is tracked, and only audio well above it
 *     counts as speech (es_turn_agent_pcm). A click or a voice in that background is short
 *     or quiet; an utterance has to be loud for ES_TURN_MIN_US before it counts, and then
 *     counts from its first loud frame.
 *   - An agent that starts in the gap between the caller's last sound and the moment the
 *     speech detector reports the stop is still measured (the detector reports late).
 *   - If the agent is talking over the caller when the caller stops, there is no wait to
 *     measure: it is counted as an overlap, not as a turn.
 *   - If the caller starts again before the agent answers, the earlier stop is forgotten.
 *
 * Not thread-safe: the caller serialises the calls.
 *
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#ifndef ES_TURN_H
#define ES_TURN_H

#include <stdint.h>
#include <stddef.h>

#define ES_TURN_GAP_US 300000   /* the agent quiet for this long: its next sound starts a new utterance */
#define ES_TURN_MIN_US 100000   /* loud audio in an utterance before it counts as one */

/* Levels are RMS on the 16-bit scale. */
#define ES_TURN_LEVEL_MIN   100.0   /* -50 dBFS: below this nothing is speech, whatever the background */
#define ES_TURN_FLOOR_MIN    25.0   /* the background estimate never goes below this */
#define ES_TURN_FLOOR_MAX   328.0   /* -40 dBFS: a "background" resting louder than this is treated as the agent */
#define ES_TURN_MARGIN        6.0   /* speech is this many times the background (about 15.5 dB) */
#define ES_TURN_RISE_DB_S     2.0   /* the estimate drifts up this fast, so it finds a background that began loud */

typedef struct {
    /* agent, as played into the call */
    int64_t  agent_run_start;   /* when the utterance now (or last) playing began; 0 = never */
    int64_t  agent_last;        /* the last frame in which the agent was audible; 0 = never */
    /* telling speech from a background (es_turn_agent_pcm) */
    double   floor;             /* the level the agent's audio rests at; 0 = nothing heard yet */
    int64_t  loud_start;        /* first loud frame of the run of loud frames now going */
    int64_t  loud_last;         /* its latest; 0 = none yet */
    int64_t  loud_us;           /* loud audio in it so far */
    /* caller */
    int64_t  caller_start;      /* start of the caller's current or last utterance */
    int64_t  caller_end;        /* end of the last one */
    int      awaiting;          /* the caller has stopped and the agent has not answered yet */
    int      checked;           /* the overlap test was made for this stop */
    /* results */
    uint64_t turns;             /* waits measured */
    uint64_t overlaps;          /* stops with the agent already talking */
    uint64_t last_ms, max_ms;   /* the last wait and the longest */
    int64_t  max_end;           /* caller_end of the longest one */
} es_turn_t;

/* one measured turn */
typedef struct {
    uint64_t n;                 /* 1 for the first */
    uint64_t response_ms;       /* the caller's wait */
    uint64_t speech_ms;         /* how long the caller had spoken */
    int64_t  caller_end;        /* when the caller stopped */
} es_turn_result_t;

void es_turn_init(es_turn_t *t);

/* The caller began to speak at `start_us` (already moved back by the detector's delay). */
void es_turn_caller_started(es_turn_t *t, int64_t start_us);
/* The caller's speech ended at `end_us` (already moved back likewise). */
void es_turn_caller_stopped(es_turn_t *t, int64_t end_us);

/* One frame was written to the call at `now_us`; `audible` says whether it carried agent
 * audio that is not silence. Returns 1 and fills `out` when this frame completes a turn. */
int  es_turn_agent_frame(es_turn_t *t, int64_t now_us, int audible, es_turn_result_t *out);

/* The same, from the audio itself: `pcm` is what was written to the call at `now_us`
 * (`nsamples` 16-bit samples at `rate` Hz), or NULL / 0 when the agent had nothing to play.
 * Decides whether the agent is speaking in it, as against silent or playing a background. */
int  es_turn_agent_pcm(es_turn_t *t, int64_t now_us, const int16_t *pcm, size_t nsamples, int rate,
                       es_turn_result_t *out);

/* How long the caller has been waiting at `now_us` for an answer that has not come; 0 when
 * nobody is waiting. At the end of a call this is the wait the caller gave up on. */
uint64_t es_turn_waiting_ms(const es_turn_t *t, int64_t now_us);

/* RMS level of a block of 16-bit audio, 0 for none. */
double es_turn_level(const int16_t *pcm, size_t nsamples);

#endif /* ES_TURN_H */
