/*
 * es_turn — see es_turn.h.
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#include "es_turn.h"
#include <string.h>

void es_turn_init(es_turn_t *t) { if (t) memset(t, 0, sizeof *t); }

void es_turn_caller_started(es_turn_t *t, int64_t start_us)
{
    if (!t) return;
    t->caller_start = start_us;
    t->awaiting = 0;            /* still talking: whatever stop came before was a pause */
}

void es_turn_caller_stopped(es_turn_t *t, int64_t end_us)
{
    if (!t) return;
    if (end_us < t->caller_start) end_us = t->caller_start;
    t->caller_end = end_us;
    t->awaiting = 1;
    t->checked = 0;
}

int es_turn_agent_frame(es_turn_t *t, int64_t now_us, int audible, es_turn_result_t *out)
{
    if (!t) return 0;
    if (audible) {
        if (!t->agent_last || now_us - t->agent_last > ES_TURN_GAP_US) t->agent_run_start = now_us;
        t->agent_last = now_us;
    }
    if (!t->awaiting) return 0;

    if (t->agent_run_start > t->caller_end) {            /* a new utterance since the caller stopped */
        uint64_t ms = (uint64_t) (t->agent_run_start - t->caller_end) / 1000;
        t->awaiting = 0;
        t->turns++;
        t->last_ms = ms;
        if (ms >= t->max_ms) { t->max_ms = ms; t->max_end = t->caller_end; }
        if (out) {
            out->n = t->turns;
            out->response_ms = ms;
            out->speech_ms = (uint64_t) (t->caller_end - t->caller_start) / 1000;
            out->caller_end = t->caller_end;
        }
        return 1;
    }
    if (!t->checked) {                                   /* once per stop, at the first frame after it is known */
        t->checked = 1;
        if (t->agent_last && now_us - t->agent_last <= ES_TURN_GAP_US) {
            t->awaiting = 0;                             /* the agent never stopped: nothing to wait for */
            t->overlaps++;
        }
    }
    return 0;
}

uint64_t es_turn_waiting_ms(const es_turn_t *t, int64_t now_us)
{
    if (!t || !t->awaiting || now_us <= t->caller_end) return 0;
    return (uint64_t) (now_us - t->caller_end) / 1000;
}

int es_turn_audible(const int16_t *pcm, size_t nsamples)
{
    size_t i;
    if (!pcm) return 0;
    for (i = 0; i < nsamples; i++)
        if (pcm[i] >= 328 || pcm[i] <= -328) return 1;
    return 0;
}
