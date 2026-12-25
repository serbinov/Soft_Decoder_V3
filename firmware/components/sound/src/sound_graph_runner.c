#include "sound_graph.h"

#include <string.h>

static void sgr_release(sg_runner_t *r, sg_channel_t *c)
{
    if (c->playing && r->io.release) { r->io.release(r->io.ctx,c->handle); }
    c->playing = false;
    c->retry_play = false;
    c->handle = (sg_handle_t){SG_NONE,0};
}
/* Start the current state's sample. A missing free voice is transient: keep the
 * channel in its state and retry on the next tick instead of disabling it. */
static bool sgr_start_audio(sg_runner_t *r, sg_channel_t *c, bool engine)
{
    if (!r->graph->states[c->state].file[0]) { return true; }
    if (!r->io.play) { c->failed = true; return false; }
    esp_err_t err = r->io.play(r->io.ctx,engine,&r->graph->states[c->state],&c->handle);
    if (err == ESP_OK) { c->playing = true; c->retry_play = false; return true; }
    c->retry_play = (err == ESP_ERR_NO_MEM || err == ESP_ERR_INVALID_STATE);
    if (!c->retry_play) { c->failed = true; }
    return false;
}
static void sgr_enter(sg_runner_t *r, unsigned channel, uint8_t state)
{
    sg_channel_t *c = &r->channels[channel]; sgr_release(r,c);
    c->state = state; c->pending = SG_NONE; c->done = false; c->elapsed_ms = 0; c->loops_done = 0;
    c->entered = true; c->retry_play = false;
    memset(c->speed_match,0,sizeof(c->speed_match));
    const sg_state_t *s = &r->graph->states[state];
    if (s->has_set && s->set_var < r->graph->variable_count) { r->vars[s->set_var] = s->set_value; }
    (void)sgr_start_audio(r,c,channel == 0);
}
/* Repeat the current looping state without resetting elapsed_ms: a timeout loop
 * measures the total time in the loop, not the length of the last sample. */
static void sgr_replay_loop(sg_runner_t *r, unsigned channel)
{
    sg_channel_t *c = &r->channels[channel];
    c->done = false; c->entered = false;
    (void)sgr_start_audio(r,c,channel == 0);
}
void sg_runner_init(sg_runner_t *r, const sg_graph_t *g, const sg_io_t *io)
{
    memset(r,0,sizeof(*r)); r->graph = g; if (io) { r->io = *io; }
    r->forward = true; r->rng = 0x2545F491u;
    sg_runner_reset(r);
}
void sg_runner_reset(sg_runner_t *r)
{
    for (unsigned i = 0; i <= SG_MAX_EFFECTS; ++i) {
        sgr_release(r,&r->channels[i]); memset(&r->channels[i],0,sizeof(r->channels[i]));
        r->channels[i].handle.voice = SG_NONE; r->channels[i].pending = SG_NONE;
        r->channels[i].state = SG_NONE;
    }
    if (r->graph) {
        r->channels[0].state = r->graph->engine_entry_index;
        for (unsigned i = 0; i < r->graph->effect_count; ++i) { r->channels[i+1].state = r->graph->effects[i].entry_index; }
        for (unsigned i = 0; i < r->graph->variable_count && i < SG_MAX_VARIABLES; ++i) { r->vars[i] = r->graph->variables[i].init; }
    }
    /* No engine F-key means the prime mover runs continuously (its graph is
       still speed-driven); an Input-linked F toggles engine_on on press. */
    r->engine_on = r->graph && r->graph->engine_fn == SG_NONE;
    /* A continuous engine must be ticked from boot; otherwise wait for an F or
       a motion event. */
    r->armed = r->engine_on || (r->graph && r->graph->observers);
    r->fn_press = 0; r->fn_release = 0;
}
void sg_runner_function(sg_runner_t *r, uint8_t fn, bool on)
{
    if (fn > 28 || !r->graph) { return; } uint32_t bit = UINT32_C(1) << fn;
    if (((r->fn_levels & bit) != 0) == on) { return; }
    if (on) { r->fn_levels |= bit; r->fn_press |= bit; }
    else { r->fn_levels &= ~bit; r->fn_release |= bit; }
    r->armed = true;
    if (r->graph->engine_fn <= 28 && fn == r->graph->engine_fn) {
        if (r->graph->engine_hold) { r->engine_on = on; }
        else if (on) { r->engine_on = !r->engine_on; }
    }
}
/* Restore a level snapshot taken outside the runner (web/function routing).
 * Unlike replaying sg_runner_function() this is idempotent and generates no
 * press/release events; engine_on follows the held engine-F level and any held
 * key arms the engine so the next tick starts it immediately. */
void sg_runner_prime_levels(sg_runner_t *r, uint32_t levels)
{
    if (!r || !r->graph) { return; }
    r->fn_levels = levels & ((UINT32_C(1) << 29) - 1U);
    r->fn_press = 0;
    r->fn_release = 0;
    if (r->graph->engine_fn == SG_NONE) {
        r->engine_on = true;
    } else if (r->graph->engine_fn <= 28U) {
        r->engine_on = (r->fn_levels & (UINT32_C(1) << r->graph->engine_fn)) != 0;
    } else {
        r->engine_on = false;
    }
    r->armed = r->engine_on || r->graph->observers || r->fn_levels != 0;
}
void sg_runner_power(sg_runner_t *r, bool on)
{
    r->engine_on = on; r->armed = true;
}
static uint32_t sgr_rand(sg_runner_t *r){ r->rng = r->rng * 1664525u + 1013904223u; return r->rng; }
/* Built-in status variables come from the current tick; user variables are stored. */
static int32_t sgr_var(sg_runner_t *r, uint8_t idx, uint8_t speed)
{
    if (idx >= r->graph->variable_count) { return 0; }
    switch (r->graph->variables[idx].kind) {
        case SG_VAR_SPEED: return speed;
        case SG_VAR_FORWARD: return r->forward ? 1 : 0;
        case SG_VAR_MOVING: return speed > 0 ? 1 : 0;
        case SG_VAR_ENGINE: return r->engine_on ? 1 : 0;
        default: return r->vars[idx];
    }
}
static bool sgr_condition(sg_runner_t *r, sg_channel_t *ch, unsigned idx, uint8_t speed, int32_t accel, bool entered)
{
    const sg_condition_t *c = &r->graph->transitions[idx].condition;
    uint32_t bit = c->fn <= 28 ? UINT32_C(1) << c->fn : 0;
    switch (c->type) {
        case SG_FN_PRESS: return (r->fn_press & bit) != 0;
        case SG_FN_RELEASE: return (r->fn_release & bit) != 0;
        case SG_FN_ON: return (r->fn_levels & bit) != 0;
        case SG_FN_OFF: return (r->fn_levels & bit) == 0;
        case SG_ENGINE_ON: return r->engine_on;
        case SG_ENGINE_OFF: return !r->engine_on;
        case SG_DIR_FWD: return r->forward;
        case SG_DIR_REV: return !r->forward;
        case SG_SAMPLE_DONE: return ch->done;
        case SG_STATE_ENTER: return entered;
        case SG_RANDOM: return (sgr_rand(r) % 100u) < (c->has_min ? c->min : 100u);
        case SG_TIMEOUT: return c->has_min && ch->elapsed_ms >= (uint32_t)c->min * 50u;
        case SG_VAR_CMP: {
            int32_t lhs = sgr_var(r,c->var,speed);
            int32_t rhs = c->has_var2 ? sgr_var(r,c->var2,speed) : c->value;
            switch (c->op) {
                case SG_CMP_EQ: return lhs == rhs;
                case SG_CMP_NE: return lhs != rhs;
                case SG_CMP_LT: return lhs < rhs;
                case SG_CMP_LE: return lhs <= rhs;
                case SG_CMP_GT: return lhs > rhs;
                default: return lhs >= rhs;
            }
        }
        default: break;
    }
    int64_t value = c->type == SG_SPEED ? speed : c->type == SG_ACCEL ? accel : -(int64_t)accel;
    int32_t lo = c->has_min ? c->min : 0, hi = c->has_max ? c->max : 255;
    if (c->type == SG_SPEED && ch->speed_match[idx]) {
        lo -= r->graph->hysteresis; hi += r->graph->hysteresis;
    } else if (c->type == SG_SPEED && r->graph->states[ch->state].file[0] != '\0') {
        /* Leaving a sounding state needs the extra margin. A silent state takes
         * the plain range: it links adjacent speed bands, and a margin on both
         * sides of their border would leave a steady speed there without sound. */
        if (c->has_min && lo > 0) { lo += r->graph->hysteresis; }
        if (c->has_max && hi < 255) { hi -= r->graph->hysteresis; }
        if (lo > 255) { lo = 255; } if (hi < 0) { hi = 0; }
    }
    bool match = value >= lo && value <= hi;
    if (c->type == SG_SPEED) { ch->speed_match[idx] = match; }
    return match;
}
static int sgr_best(sg_runner_t *r, const uint8_t *cand, int n)
{
    if (n <= 0) { return -1; }
    uint8_t maxp = 0;
    for (int i = 0; i < n; ++i) { uint8_t p = r->graph->transitions[cand[i]].priority; if (p > maxp) { maxp = p; } }
    uint8_t group[SG_MAX_TRANSITIONS] = {0}; int g = 0; bool rnd = false;
    for (int i = 0; i < n; ++i) {
        const sg_transition_t *e = &r->graph->transitions[cand[i]];
        if (e->priority == maxp) { group[g++] = cand[i]; if (e->condition.type == SG_RANDOM) { rnd = true; } }
    }
    if (g == 0) { return -1; }
    if (!rnd || g <= 1) { return group[0]; }
    return group[sgr_rand(r) % (unsigned)g];
}
void sg_runner_tick(sg_runner_t *r, uint8_t speed, int32_t accel, bool forward, uint32_t dt_ms)
{
    if (!r || !r->graph || !r->armed) { return; }
    r->forward = forward;
    for (unsigned i = 0; i <= r->graph->effect_count; ++i) {
        sg_channel_t *ch = &r->channels[i]; if (ch->failed) { continue; }
        ch->elapsed_ms += dt_ms;
        if (!ch->started) { ch->started = true; sgr_enter(r,i,ch->state); if (ch->failed) { continue; } }
        if (ch->retry_play && !ch->playing) { (void)sgr_start_audio(r,ch,i == 0); if (ch->failed) { continue; } }
        bool was_entered = ch->entered; ch->entered = false;
        if (!r->graph->states[ch->state].file[0]) { ch->done = true; }
        if (ch->playing && r->io.poll) {
            sg_audio_state_t audio = r->io.poll(r->io.ctx,ch->handle);
            if (audio == SG_AUDIO_FAILED) { sgr_release(r,ch); ch->failed = true; ch->pending = SG_NONE; continue; }
            if (audio == SG_AUDIO_IDLE) {
                /* Stop/abort/stale is not a decode/IO failure: release the voice
                 * and restart the same state on a later tick. */
                sgr_release(r,ch);
                ch->retry_play = true;
                continue;
            }
            if (audio == SG_AUDIO_DONE) {
                sgr_release(r,ch);
                const sg_state_t *st = &r->graph->states[ch->state];
                if (st->loop && st->loops > 0 && ++ch->loops_done < st->loops) {
                    /* more repeats to go: replay without signalling sample_done;
                     * keep elapsed_ms so a timeout covers the whole loop run. */
                    ch->done = false; ch->entered = false;
                    (void)sgr_start_audio(r,ch,i == 0);
                } else { ch->done = true; }
            }
        }
        uint8_t imm[SG_MAX_TRANSITIONS] = {0}, pend[SG_MAX_TRANSITIONS] = {0}; int ni = 0, np = 0;
        const sg_state_t *cur = &r->graph->states[ch->state];
            /* An endless engine loop (or engine Start transition when the
             * throttle moves out of the band) should follow speed immediately
             * rather than freezing the speed band. Only speed/motion transitions
             * get the immediate treatment; F-event transitions keep after_sample. */
            bool engine_speed_change = i == 0 && (!cur->loop || cur->loops == 0);
        for (unsigned j = 0; j < r->graph->transition_count; ++j) {
            const sg_transition_t *e = &r->graph->transitions[j];
            if (e->source_index != ch->state || !sgr_condition(r,ch,j,speed,accel,was_entered)) { continue; }
            bool speed_band = engine_speed_change &&
                (e->condition.type == SG_SPEED || e->condition.type == SG_ACCEL || e->condition.type == SG_DECEL);
            if (e->timing == SG_AFTER_SAMPLE && ch->playing && !speed_band) { pend[np++] = (uint8_t)j; }
            else { imm[ni++] = (uint8_t)j; }
        }
        int best = sgr_best(r,imm,ni), pb = sgr_best(r,pend,np);
        ch->pending = pb < 0 ? SG_NONE : (uint8_t)pb;
        if (best >= 0) {
            const sg_transition_t *e = &r->graph->transitions[best];
            sgr_enter(r,i,e->target_index); continue;
        }
        if (ch->done && cur->loop && cur->loops == 0) { sgr_replay_loop(r,i); }
        else { ch->done = false; }
    }
    r->fn_press = 0; r->fn_release = 0;
}
