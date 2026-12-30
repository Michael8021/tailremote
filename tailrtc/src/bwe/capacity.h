#ifndef TAILRTC_BWE_CAPACITY_H
#define TAILRTC_BWE_CAPACITY_H

#include "../tailrtc_internal.h"

/* What the link can carry, learned while it is full: then it delivers exactly
 * that (as in BBR). The target approaches it the way CUBIC does: fast from far
 * below, flat around it, and faster again once that has held for a while. Only
 * time spent sending counts in full, so a pause between two movements does not
 * bring back the overshoot. A probe that fills the link makes the next one
 * wait longer, one that finds room makes it come sooner. */
#define BWE_CAP_LEVEL      0.93 /* room for frames that come out larger */
#define BWE_CAP_MARGIN     0.10
#define BWE_CAP_WAIT_MIN_S 4.0
#define BWE_CAP_WAIT_MAX_S 32.0

static double cap_limit(const tailrtc_bwe_t *bwe)
{
    if (bwe->cap_bps <= 0.0) return (double)bwe->max_bps;
    double x = bwe->cap_calm_s / bwe->cap_wait_s - 1.0;
    return bwe->cap_bps * (BWE_CAP_LEVEL + BWE_CAP_MARGIN * x * x * x);
}

/* Start again from below. */
static void cap_back_off(tailrtc_bwe_t *bwe)
{
    if (bwe->cap_bps > 0.0 && bwe->cap_calm_s > 0.7 * bwe->cap_wait_s) {
        bwe->cap_wait_s *= 2.0;
        if (bwe->cap_wait_s > BWE_CAP_WAIT_MAX_S) bwe->cap_wait_s = BWE_CAP_WAIT_MAX_S;
    }
    bwe->cap_calm_s = 0.0;
}

/* The link is full. */
static void cap_learn(tailrtc_bwe_t *bwe)
{
    double got = bwe->acked_bps;
    if (got <= 0.0) return;
    if (bwe->cap_bps <= 0.0) bwe->cap_wait_s = BWE_CAP_WAIT_MIN_S;
    bwe->cap_bps = (bwe->cap_bps <= 0.0 || got > bwe->cap_bps)
        ? got : bwe->cap_bps + 0.6 * (got - bwe->cap_bps);
    cap_back_off(bwe);
}

/* As fast as frames may leave: a shaper lets a few packets pass faster than it
 * lets a whole frame. 0 = not known. */
static double cap_pace(const tailrtc_bwe_t *bwe)
{
    if (bwe->cap_bps <= 0.0) return 0.0;
    double limit = cap_limit(bwe);
    return 1.1 * (limit > bwe->cap_bps ? limit : bwe->cap_bps);
}

/* Returns 1 when a queue shows that the link has just become full. */
static int cap_update(tailrtc_bwe_t *bwe, int64_t now_us)
{
    double dt_sec = bwe->cap_last_us > 0 ? (double)(now_us - bwe->cap_last_us) / 1e6 : 0.0;
    if (dt_sec > 1.0) dt_sec = 1.0;
    bwe->cap_last_us = now_us;
    /* Wi-Fi that holds packets back delays all of them for a moment as well,
     * but then nothing arrives. A full link keeps delivering. */
    int standing = bwe->has_owd && bwe->last_min_q_ms >= 15.0 &&
                   bwe->sent_bps >= 0.6 * (double)bwe->delay_target_bps &&
                   bwe->sent_bps >= 1000000.0 &&
                   bwe->fast_acked_bps >= 0.6 * bwe->acked_bps &&
                   bwe->acked_bps < 1.02 * bwe->sent_bps;
    if (!standing) {
        bwe->cap_queue_since_us = 0;
    } else if (bwe->cap_queue_since_us == 0) {
        bwe->cap_queue_since_us = now_us;
    } else if (now_us - bwe->cap_queue_since_us >= 150000LL) {
        bwe->cap_queue_since_us = now_us;
        cap_learn(bwe);
        return 1;
    }
    if (bwe->cap_bps > 0.0 && !standing) {
        int loaded = bwe->sent_bps >= 0.6 * (double)bwe->delay_target_bps;
        /* Packets sent together that arrive much faster than the known capacity
         * hint that there is more now, or that a shaper lets short bursts pass. */
        double pace = bwe->link_bps > 2.0 * bwe->cap_bps ? 3.0 : 1.0;
        bwe->cap_calm_s += loaded ? pace * dt_sec : 0.1 * dt_sec;
        /* Old knowledge fades, but only real traffic proves that there is more. */
        if (!loaded && bwe->cap_calm_s > 1.5 * bwe->cap_wait_s) bwe->cap_calm_s = 1.5 * bwe->cap_wait_s;
        if (bwe->last_min_q_ms < 10.0 && bwe->acked_bps > bwe->cap_bps) {
            if (bwe->acked_bps > 1.1 * bwe->cap_bps) bwe->cap_wait_s = BWE_CAP_WAIT_MIN_S;
            bwe->cap_bps = bwe->acked_bps;
        }
    }
    return 0;
}

#endif
