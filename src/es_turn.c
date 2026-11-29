/*
 * es_turn — see es_turn.h.
 * Copyright (c) 2026 Varun Pratap Singh. MIT License.
 */
#include "es_turn.h"
#include <string.h>
#include <math.h>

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

/* The frame at `now_us` has been accounted for in agent_run_start / agent_last: is a turn
 * complete, or the caller's stop an overlap? */
static int turn_judge(es_turn_t *t, int64_t now_us, es_turn_result_t *out)
{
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

int es_turn_agent_frame(es_turn_t *t, int64_t now_us, int audible, es_turn_result_t *out)
{
    if (!t) return 0;
    if (audible) {
        if (!t->agent_last || now_us - t->agent_last > ES_TURN_GAP_US) t->agent_run_start = now_us;
        t->agent_last = now_us;
    }
    return turn_judge(t, now_us, out);
}

int es_turn_agent_pcm(es_turn_t *t, int64_t now_us, const int16_t *pcm, size_t nsamples, int rate,
                      es_turn_result_t *out)
{
    if (!t) return 0;
    if (pcm && nsamples && rate > 0) {
        double level = es_turn_level(pcm, nsamples);
        double secs = (double) nsamples / (double) rate;
        int loud;

        /* The background estimate follows the level down quickly and drifts up slowly, so
         * it sits at what the audio keeps returning to between words, and speech (which
         * comes and goes) barely moves it. Nothing to play is not part of the agent's audio
         * and does not reach here. */
        if (t->floor <= 0.0) {
            t->floor = ES_TURN_FLOOR_MIN;
        } else if (level < t->floor) {
            double a = secs * 10.0;                      /* a fifth of the way per 20 ms */
            t->floor += (level - t->floor) * (a > 1.0 ? 1.0 : a);
        } else {
            t->floor *= pow(10.0, ES_TURN_RISE_DB_S * secs / 20.0);
        }
        if (t->floor < ES_TURN_FLOOR_MIN) t->floor = ES_TURN_FLOOR_MIN;
        if (t->floor > ES_TURN_FLOOR_MAX) t->floor = ES_TURN_FLOOR_MAX;

        loud = level >= ES_TURN_LEVEL_MIN && level >= t->floor * ES_TURN_MARGIN;
        if (loud) {
            if (!t->loud_last || now_us - t->loud_last > ES_TURN_GAP_US) { t->loud_start = now_us; t->loud_us = 0; }
            t->loud_last = now_us;
            t->loud_us += (int64_t) (secs * 1000000.0);
            if (t->loud_us >= ES_TURN_MIN_US) {          /* long enough to be an utterance: it began at its first loud frame */
                if (!t->agent_last || t->loud_start > t->agent_last) t->agent_run_start = t->loud_start;
                t->agent_last = now_us;
            }
        }
    }
    return turn_judge(t, now_us, out);
}

uint64_t es_turn_waiting_ms(const es_turn_t *t, int64_t now_us)
{
    if (!t || !t->awaiting || now_us <= t->caller_end) return 0;
    return (uint64_t) (now_us - t->caller_end) / 1000;
}

double es_turn_level(const int16_t *pcm, size_t nsamples)
{
    double sum = 0.0;
    size_t i;
    if (!pcm || !nsamples) return 0.0;
    for (i = 0; i < nsamples; i++) sum += (double) pcm[i] * (double) pcm[i];
    return sqrt(sum / (double) nsamples);
}
