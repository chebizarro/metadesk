/*
 * metadesk — bitrate_ctrl.c
 * Adaptive bitrate controller — AIMD with hysteresis.
 *
 * The algorithm is intentionally simple and deterministic:
 *
 *   1. If RTT > rtt_high → multiplicative decrease (emergency)
 *      new_br = current * decrease_pct / 100
 *      Decrease is immediate — no waiting for consecutive samples.
 *
 *   2. If RTT < rtt_low for N consecutive samples → additive increase
 *      headroom = max - current
 *      step = headroom * increase_pct / 100
 *      Probe in steps of at least 20% of current; fold the final
 *      sub-step into the preceding probe.
 *
 *   3. Otherwise → hold (hysteresis band between low and high)
 *      No change to bitrate.
 *
 *   4. Cooldown: no change allowed within cooldown_ms of last change.
 *      Exception: decrease always fires (safety over smoothness).
 *
 * This produces a sawtooth pattern under congestion: rapid drops
 * followed by slow recovery, which is well-understood and robust.
 */
#include "bitrate_ctrl.h"
#include "log.h"
#define MD_LOG_TAG "bitrate"

#include <stdlib.h>
#include <string.h>

struct MdBitrateCtrl {
    MdBitrateCtrlConfig cfg;
    uint32_t            current_bitrate;
    uint32_t            last_change_ms;     /* timestamp of last bitrate change */
    uint32_t            consecutive_low;    /* consecutive samples below rtt_low */
    MdBitrateAction     last_action;
    uint32_t            rtt_bin_start, rtt_min[4], queue_delay_ms, last_rtt_ms;
    unsigned            rtt_bin, pressure_samples, standing_delay_samples;
};

/* ── Helpers ─────────────────────────────────────────────────── */

static void apply_defaults(MdBitrateCtrlConfig *cfg) {
    if (cfg->rtt_high_ms == 0)
        cfg->rtt_high_ms = MD_BITRATE_CTRL_DEFAULT_RTT_HIGH;
    if (cfg->rtt_low_ms == 0)
        cfg->rtt_low_ms = MD_BITRATE_CTRL_DEFAULT_RTT_LOW;
    if (cfg->decrease_pct == 0)
        cfg->decrease_pct = MD_BITRATE_CTRL_DEFAULT_DECREASE_PCT;
    if (cfg->increase_pct == 0)
        cfg->increase_pct = MD_BITRATE_CTRL_DEFAULT_INCREASE_PCT;
    if (cfg->cooldown_ms == 0)
        cfg->cooldown_ms = MD_BITRATE_CTRL_DEFAULT_COOLDOWN_MS;
    if (cfg->increase_threshold == 0)
        cfg->increase_threshold = MD_BITRATE_CTRL_DEFAULT_INCREASE_THRESH;

    /* Ensure sane thresholds. These correct *contradictory* caller-supplied
     * values (not the 0=unset defaults above), so warn rather than silently
     * rewriting them out from under the caller. */
    if (cfg->rtt_low_ms >= cfg->rtt_high_ms) {
        MD_LOG_W("rtt_low_ms (%u) >= rtt_high_ms (%u); clamping low to %u",
                 cfg->rtt_low_ms, cfg->rtt_high_ms, cfg->rtt_high_ms / 2);
        cfg->rtt_low_ms = cfg->rtt_high_ms / 2;
    }

    /* decrease_pct must be < 100 or it is not a decrease. */
    if (cfg->decrease_pct >= 100) {
        MD_LOG_W("decrease_pct (%u) >= 100; clamping to 70", cfg->decrease_pct);
        cfg->decrease_pct = 70;
    }
}

static uint32_t clamp(uint32_t val, uint32_t lo, uint32_t hi) {
    if (val < lo) return lo;
    if (val > hi) return hi;
    return val;
}

uint32_t md_bitrate_ctrl_set_max(MdBitrateCtrl *c, uint32_t maximum) {
    if (!c) return 0;
    maximum = clamp(maximum, MD_ENCODER_MIN_BITRATE, MD_ENCODER_MAX_BITRATE);
    c->cfg.max_bitrate = maximum;
    c->cfg.min_bitrate = maximum / 16;
    if (c->cfg.min_bitrate < MD_ENCODER_MIN_BITRATE) c->cfg.min_bitrate = MD_ENCODER_MIN_BITRATE;
    c->current_bitrate = clamp(c->current_bitrate, c->cfg.min_bitrate, maximum);
    return c->current_bitrate;
}

/* ── Public API ──────────────────────────────────────────────── */

MdBitrateCtrl *md_bitrate_ctrl_create(const MdBitrateCtrlConfig *cfg) {
    if (!cfg) return NULL;

    MdBitrateCtrl *ctrl = calloc(1, sizeof(MdBitrateCtrl));
    if (!ctrl) return NULL;

    ctrl->cfg = *cfg;
    apply_defaults(&ctrl->cfg);

    if (!ctrl->cfg.max_bitrate)
        ctrl->cfg.max_bitrate = MD_BITRATE_CTRL_DEFAULT_MAX_BITRATE;
    ctrl->cfg.max_bitrate = clamp(ctrl->cfg.max_bitrate,
        MD_ENCODER_MIN_BITRATE, MD_ENCODER_MAX_BITRATE);
    ctrl->cfg.min_bitrate = clamp(ctrl->cfg.min_bitrate,
        MD_ENCODER_MIN_BITRATE, ctrl->cfg.max_bitrate);

    /* Initial bitrate */
    ctrl->current_bitrate = ctrl->cfg.initial_bitrate
        ? clamp(ctrl->cfg.initial_bitrate,
                ctrl->cfg.min_bitrate, ctrl->cfg.max_bitrate)
        : ctrl->cfg.max_bitrate;

    ctrl->last_action = MD_BITRATE_HOLD;
    return ctrl;
}

uint32_t md_bitrate_ctrl_update(MdBitrateCtrl *ctrl,
                                uint32_t avg_rtt_ms,
                                uint32_t now_ms) {
    if (!ctrl) return 0;

    uint32_t br = ctrl->current_bitrate;
    uint32_t elapsed = now_ms - ctrl->last_change_ms;

    /* ── Decrease path (always fires, ignores cooldown) ──────── */
    if (avg_rtt_ms > ctrl->cfg.rtt_high_ms) {
        ctrl->consecutive_low = 0;

        uint32_t new_br = (uint32_t)((uint64_t)br * ctrl->cfg.decrease_pct / 100);
        new_br = clamp(new_br, ctrl->cfg.min_bitrate, ctrl->cfg.max_bitrate);

        if (new_br < br) {
            ctrl->current_bitrate = new_br;
            ctrl->last_change_ms = now_ms;
            ctrl->last_action = MD_BITRATE_DECREASE;
            return new_br;
        }
        /* Already at min — hold */
        ctrl->last_action = MD_BITRATE_HOLD;
        return br;
    }

    /* ── Increase path (requires cooldown + consecutive samples) ─ */
    if (avg_rtt_ms < ctrl->cfg.rtt_low_ms) {
        ctrl->consecutive_low++;

        if (ctrl->consecutive_low >= ctrl->cfg.increase_threshold
            && elapsed >= ctrl->cfg.cooldown_ms
            && br < ctrl->cfg.max_bitrate) {

            uint32_t headroom = ctrl->cfg.max_bitrate - br;
            uint32_t min_step = (br + 4) / 5;
            uint64_t step = (uint64_t)headroom * ctrl->cfg.increase_pct / 100;
            if (step < min_step) step = min_step;
            uint32_t new_br = step < headroom ? br + (uint32_t)step : ctrl->cfg.max_bitrate;
            /* Don't leave a sub-15% final probe after a full-sized one. */
            if ((uint64_t)(ctrl->cfg.max_bitrate - new_br) * 100 < (uint64_t)new_br * 15)
                new_br = ctrl->cfg.max_bitrate;

            ctrl->current_bitrate = new_br;
            ctrl->last_change_ms = now_ms;
            ctrl->consecutive_low = 0;
            ctrl->last_action = MD_BITRATE_INCREASE;
            return new_br;
        }

        /* Not enough consecutive samples or in cooldown — hold */
        ctrl->last_action = MD_BITRATE_HOLD;
        return br;
    }

    /* ── Dead zone (hysteresis band) ─────────────────────────── */
    ctrl->consecutive_low = 0;
    ctrl->last_action = MD_BITRATE_HOLD;
    return br;
}

/* Four rotating five-second minima keep a propagation floor without
 * pinning it forever after a route change. An isolated delay sample only
 * contributes alongside local backlog; persistent delay can also signal a
 * queue downstream of the writer. */
uint32_t md_bitrate_ctrl_update_route(MdBitrateCtrl *ctrl, uint32_t rtt_ms,
                                     uint32_t backlog_ms, uint32_t now_ms) {
    if (!ctrl) return 0;
    if (rtt_ms) {
        ctrl->last_rtt_ms = rtt_ms;
        uint32_t bins = (now_ms - ctrl->rtt_bin_start) / 5000;
        if (bins >= 4) memset(ctrl->rtt_min, 0, sizeof(ctrl->rtt_min));
        else for (unsigned i = 1; i <= bins; ++i)
            ctrl->rtt_min[(ctrl->rtt_bin + i) % 4] = 0;
        ctrl->rtt_bin = (ctrl->rtt_bin + bins) % 4;
        ctrl->rtt_bin_start += bins * 5000;
        uint32_t *bin = &ctrl->rtt_min[ctrl->rtt_bin];
        if (!*bin || rtt_ms < *bin) *bin = rtt_ms;
        uint32_t floor = rtt_ms;
        for (unsigned i = 0; i < 4; ++i)
            if (ctrl->rtt_min[i] && ctrl->rtt_min[i] < floor) floor = ctrl->rtt_min[i];
        uint32_t delay = rtt_ms - floor;
        uint32_t previous = ctrl->queue_delay_ms;
        uint32_t delta = delay > previous ? delay - previous : previous - delay;
        /* The local FIFO can drain into downstream buffers. Two similarly
         * elevated pongs distinguish standing delay from isolated spikes. */
        if (delay >= ctrl->cfg.rtt_high_ms / 2) {
            if (!ctrl->standing_delay_samples || delta > ctrl->cfg.rtt_low_ms)
                ctrl->standing_delay_samples = 1;
            else if (ctrl->standing_delay_samples < 2)
                ctrl->standing_delay_samples++;
        } else ctrl->standing_delay_samples = 0;
        ctrl->queue_delay_ms = delay;
    }
    /* On a low-RTT path, pacing and encoder bursts can fill the local
     * queue without any link congestion. Wait for a path signal before
     * using that backlog as a standalone reason to reduce the rate. */
    bool pressured = (backlog_ms >= 65 && ctrl->last_rtt_ms >= 20) ||
        (backlog_ms >= 35 && ctrl->queue_delay_ms >= ctrl->cfg.rtt_low_ms);
    if (!pressured) ctrl->pressure_samples = 0;
    else if (ctrl->pressure_samples < 2) ctrl->pressure_samples++;
    if ((ctrl->pressure_samples >= 2 || (rtt_ms && ctrl->standing_delay_samples >= 2)) &&
        now_ms - ctrl->last_change_ms >= ctrl->cfg.cooldown_ms) {
        ctrl->pressure_samples = ctrl->standing_delay_samples = 0;
        return md_bitrate_ctrl_update(ctrl, ctrl->cfg.rtt_high_ms + 1, now_ms);
    }
    /* Probe gently and only after the backlog repeatedly drains. Limit
     * probe frequency independently of the faster decrease path. */
    if (backlog_ms < 25 && !ctrl->standing_delay_samples && now_ms - ctrl->last_change_ms >= 3000)
        return md_bitrate_ctrl_update(ctrl, 0, now_ms);
    return md_bitrate_ctrl_update(ctrl, ctrl->cfg.rtt_high_ms, now_ms);
}

uint32_t md_bitrate_ctrl_get_bitrate(const MdBitrateCtrl *ctrl) {
    return ctrl ? ctrl->current_bitrate : 0;
}

MdBitrateAction md_bitrate_ctrl_get_action(const MdBitrateCtrl *ctrl) {
    return ctrl ? ctrl->last_action : MD_BITRATE_HOLD;
}

void md_bitrate_ctrl_reset(MdBitrateCtrl *ctrl) {
    if (!ctrl) return;
    ctrl->current_bitrate = ctrl->cfg.initial_bitrate
        ? clamp(ctrl->cfg.initial_bitrate,
                ctrl->cfg.min_bitrate, ctrl->cfg.max_bitrate)
        : ctrl->cfg.max_bitrate;
    ctrl->last_change_ms = ctrl->rtt_bin_start = ctrl->queue_delay_ms = 0;
    ctrl->rtt_bin = ctrl->pressure_samples = ctrl->last_rtt_ms = ctrl->standing_delay_samples = 0;
    memset(ctrl->rtt_min, 0, sizeof(ctrl->rtt_min));
    ctrl->consecutive_low = 0;
    ctrl->last_action = MD_BITRATE_HOLD;
}

void md_bitrate_ctrl_destroy(MdBitrateCtrl *ctrl) {
    free(ctrl);
}
