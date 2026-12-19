/* Function (F) mappings, AUX configuration and light/logic application.
 * Owns the function-apply lock and the cached bindings, track categories,
 * AUX configuration and motion/logic state. */

#include "web.h"
#include "web_internal.h"
#include "web_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "auxio.h"
#include "default_scheme_data.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "settings.h"
#include "sound.h"
#include "sound_graph_store.h"

static const char *TAG_FUNC = "web";

static bool s_fn[WEB_FN_COUNT];
static uint8_t s_track_cat[SETTINGS_MAX_TRACKS];
static bool s_track_cat_loaded;
static settings_func_map_t s_func_map[SETTINGS_FUNC_MAP_COUNT];
static func_binding_t s_func_bind[FUNC_BIND_MAX];
static size_t s_func_bind_count;
static settings_aux_cfg_t s_aux_cfg[SETTINGS_AUX_COUNT];
static uint16_t s_func_last_mask[SETTINGS_FUNC_MAP_COUNT];
static SemaphoreHandle_t s_func_mutex;
/* Serializes read-modify-write of the binding store/NVS (bind add/remove,
 * project mapping apply, legacy map edits). DCC only takes s_func_mutex and is
 * never blocked by these NVS writes. */
static SemaphoreHandle_t s_bind_mutex;
/* Protects s_aux_cfg snapshots and updates independently of s_func_mutex. */
static SemaphoreHandle_t s_aux_mutex;
static bool s_func_bind_present;
static uint16_t s_outputs_applied;
static audio_voice_handle_t s_legacy_voice[SETTINGS_FUNC_MAP_COUNT][2];
static settings_track_t s_func_tracks[SETTINGS_MAX_TRACKS];
static size_t s_func_tracks_count;
static bool s_func_tracks_valid;
static bool s_motion_forward = true;
static uint8_t s_motion_speed;
static bool s_motion_initialized;
static portMUX_TYPE s_emergency_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_emergency_pending;


/* Heap size of the /api/audio/tracks JSON frame (was a 8 KB stack buffer). */
#define WEB_TRACKS_JSON_MAX 8192

/* Bounded wait: the DCC task also decodes the emergency stop, so it must
 * never park indefinitely on the function lock held by HTTP/NVS work. */
#define WEB_FUNC_LOCK_WAIT_MS 30U

static const char *const WEB_OUT_NAMES[9] = {
    "F0F", "F0R", "AUX1", "AUX2", "AUX3", "AUX4", "AUX5", "AUX6", "AUX7"
};

static void web_format_outputs(uint16_t mask, char *out, size_t n)
{
    size_t used = 0;
    if (n == 0) {
        return;
    }
    out[0] = '\0';
    if (mask == 0U) {
        buf_appendf(out, n, &used, "%s", "—");
        return;
    }
    for (uint8_t b = 0; b < 9U; ++b) {
        if ((mask & (uint16_t)(1U << b)) != 0U) {
            buf_appendf(out, n, &used, "%s%s", used ? "," : "", WEB_OUT_NAMES[b]);
        }
    }
}

static const char *web_dir_name(uint8_t d)
{
    return d == SETTINGS_FUNC_DIR_FWD ? "вперёд"
           : d == SETTINGS_FUNC_DIR_REV ? "назад"
                                        : "—";
}

static const char *web_spd_name(uint8_t s)
{
    return s == SETTINGS_FUNC_SPD_MOVING ? "движ."
           : s == SETTINGS_FUNC_SPD_STOP ? "стоп"
                                         : "—";
}


/* ---------- function outputs ---------- */


uint8_t web_get_voice_volume(uint8_t fn)
{
    uint8_t engine_vol;
    uint8_t effects_vol;
    /* Called from the DCC audio path: never block behind an HTTP NVS save. */
    if (web_cfg_lock(0)) {
        engine_vol = web_cfg()->engine_volume;
        effects_vol = web_cfg()->effects_volume;
        web_cfg_unlock();
    } else {
        engine_vol = web_cfg()->engine_volume;
        effects_vol = web_cfg()->effects_volume;
    }
    return web_util_voice_volume(fn, s_track_cat, s_track_cat_loaded,
                                 engine_vol, effects_vol);
}

void web_master_volume_changed(uint8_t vol0_100)
{
    if (vol0_100 > 100U) {
        vol0_100 = 100U;
    }
    if (web_cfg_lock(pdMS_TO_TICKS(100))) {
        web_cfg()->master_volume = vol0_100;
        (void)settings_save_deferred(web_cfg());
        web_cfg_unlock();
    }
    (void)audio_set_volume(vol0_100);
}

/* Effect-specific cycle period (ms): Mars ~1.75 Hz, beacon ~1.1 Hz, strobe
 * and ditch use their own cadence; others ignore it. */
static uint8_t aux_level_to_pwm(uint8_t level)
{
    if (level > 100U) level = 100U;
    return (uint8_t)((uint16_t)level * 255U / 100U);
}
static uint16_t aux_effect_period(uint8_t effect)
{
    switch (effect) {
        case AUXIO_EFFECT_MARS:
            return 570U;
        case AUXIO_EFFECT_BEACON:
            return 900U;
        case AUXIO_EFFECT_STROBE:
            return 1000U;
        case AUXIO_EFFECT_DITCH:
            return 600U;
        default:
            return 800U;
    }
}

static uint8_t func_out_channel(uint8_t bit)
{
    if (bit == 0U) {
        return AUXIO_CH_F0F;
    }
    if (bit == 1U) {
        return AUXIO_CH_F0R;
    }
    return (uint8_t)(AUXIO_CH_AUX1 + (bit - 2U));
}

/* Rebuild the canonical bindings from the legacy function map (one-time
 * migration / legacy-map resync) and persist them. */
static esp_err_t func_bind_migrate_from_map(void)
{
    /* Keep canonical SOUND/LOGIC bindings (created via the binding API); only
     * the legacy-derived OUTPUT/SLOT records are rebuilt from the map, so a
     * legacy /api/func-map POST cannot wipe custom sound bindings. */
    func_binding_t keep[FUNC_BIND_MAX];
    size_t keep_n = 0;
    for (size_t i = 0; i < s_func_bind_count && keep_n < FUNC_BIND_MAX; ++i) {
        if (s_func_bind[i].used != 0U && s_func_bind[i].target_type != FUNC_TARGET_OUTPUT &&
            s_func_bind[i].target_type != FUNC_TARGET_SLOT) {
            keep[keep_n++] = s_func_bind[i];
        }
    }
    size_t n = 0;
    esp_err_t err = settings_func_bind_legacy_convert(s_func_map, SETTINGS_FUNC_MAP_COUNT,
                                                     s_func_bind, &n);
    if (err == ESP_OK) {
        for (size_t i = 0; i < keep_n && n < FUNC_BIND_MAX; ++i) {
            s_func_bind[n++] = keep[i];
        }
        s_func_bind_count = n;
        err = settings_func_bind_save(s_func_bind, n);
    }
    return err;
}

/* Seed the factory F0/AUX outputs when the store predates the schema marker.
 * Persisting first keeps RAM and NVS consistent; a failed write leaves the
 * empty list untouched so the next boot can retry. */
static bool func_bind_seed_factory(void)
{
    settings_func_map_t factory[SETTINGS_FUNC_MAP_COUNT];
    settings_func_map_factory(factory, SETTINGS_FUNC_MAP_COUNT);
    func_binding_t seed[FUNC_BIND_MAX];
    size_t seed_count = 0;
    if (settings_func_bind_legacy_convert(factory, SETTINGS_FUNC_MAP_COUNT, seed,
                                          &seed_count) != ESP_OK ||
        seed_count == 0U ||
        settings_func_bind_save(seed, seed_count) != ESP_OK) {
        return false;
    }
    memcpy(s_func_bind, seed, sizeof(seed));
    s_func_bind_count = seed_count;
    s_func_bind_present = true;
    return true;
}

/* Load the canonical bindings, migrating the legacy map when the store is
 * empty. Safe to call once at init. */
static esp_err_t func_bind_load(void)
{
    size_t n = 0;
    esp_err_t err = settings_func_bind_load(s_func_bind, &n);
    if (err == ESP_OK) {
        s_func_bind_count = n;
        s_func_bind_present = true;
    } else if (err == ESP_ERR_NOT_FOUND) {
        err = func_bind_migrate_from_map();
        s_func_bind_present = true;
    } else {
        s_func_bind_count = 0;
        s_func_bind_present = true;
    }
    return err;
}

static bool func_var_resolve(void *ctx, uint8_t index, int32_t *out)
{
    (void)ctx;
    return sound_variable_get(index, out);
}

/* Desired output mask for one function: canonical bindings when present,
 * otherwise the legacy per-function map (verbatim old behaviour). */
static uint16_t func_desired_locked(uint8_t fn, bool fn_on)
{
    if (s_func_bind_present || s_func_bind_count > 0U) {
        uint8_t dir = s_motion_forward ? FUNC_DIR_FWD : FUNC_DIR_REV;
        uint8_t st = (s_motion_speed != 0U) ? FUNC_STATE_MOVING : FUNC_STATE_STOPPED;
        return fn_on ? func_eval_ex(s_func_bind, s_func_bind_count, fn, st, dir, NULL, NULL,
                                    func_var_resolve, NULL) : 0U;
    }
    return web_util_func_desired(&s_func_map[fn], fn_on, s_motion_forward, s_motion_speed);
}

static uint16_t s_logic_active;
static int8_t s_logic_notch;


/* Force every light/AUX output off and drop the applied-output mirror. Used by
 * the emergency path and by an in-flight apply that lost the safety epoch. */
static void func_outputs_force_off_locked(void)
{
    for (uint8_t ch = 0; ch < AUXIO_CH_COUNT; ++ch) {
        (void)auxio_set_enabled(ch, false);
    }
    s_outputs_applied = 0;
    s_logic_active = 0;
}

/* Apply an emergency reset that could not take s_func_mutex at the time.
 * Caller must hold s_func_mutex. Never holds the spinlock across driver or
 * audio calls. */
static void func_emergency_pending_apply_locked(void)
{
    bool pending;
    portENTER_CRITICAL(&s_emergency_mux);
    pending = s_emergency_pending;
    portEXIT_CRITICAL(&s_emergency_mux);
    if (!pending) return;
    memset(s_fn, 0, sizeof(s_fn));
    func_outputs_force_off_locked();
    sound_set_logic(false, false, false, false, s_logic_notch);
    s_motion_speed = 0;
    s_motion_initialized = true;
    portENTER_CRITICAL(&s_emergency_mux);
    s_emergency_pending = false;
    portEXIT_CRITICAL(&s_emergency_mux);
}

static void logic_collect_cb(void *ctx, uint8_t target_type, uint8_t target_id, bool active)
{
    if (target_type != FUNC_TARGET_LOGIC || !active ||
        target_id < FUNC_LOGIC_MUTE_STOP || target_id > FUNC_LOGIC_NOTCH_DOWN) {
        return;
    }
    *(uint16_t *)ctx |= (uint16_t)(1U << (target_id - 1U));
}

/* Apply FUNC_TARGET_LOGIC actions. Mutes are evaluated against the current
 * motion/light state; notch up/down are edge-triggered; drive hold/coast/brake
 * are passed to the sound engine, which owns the runtime speed transform. */
static void logic_apply_locked(uint16_t mask)
{
    const uint16_t up = (uint16_t)(1U << (FUNC_LOGIC_NOTCH_UP - 1U));
    const uint16_t down = (uint16_t)(1U << (FUNC_LOGIC_NOTCH_DOWN - 1U));
    if ((mask & up) != 0U && (s_logic_active & up) == 0U && s_logic_notch < 24) {
        ++s_logic_notch;
    }
    if ((mask & down) != 0U && (s_logic_active & down) == 0U && s_logic_notch > -24) {
        --s_logic_notch;
    }
    bool light_fwd = false, light_rev = false;
    (void)auxio_get_enabled(func_out_channel(0), &light_fwd);
    (void)auxio_get_enabled(func_out_channel(1), &light_rev);
    bool light_on = light_fwd || light_rev;
    bool mute = ((mask & (1U << (FUNC_LOGIC_MUTE_STOP - 1U))) != 0U &&
                 s_motion_speed == 0U) ||
                ((mask & (1U << (FUNC_LOGIC_MUTE_MOVE - 1U))) != 0U &&
                 s_motion_speed != 0U) ||
                ((mask & (1U << (FUNC_LOGIC_MUTE_LIGHT - 1U))) != 0U && light_on);
    sound_set_logic(mute,
                    (mask & (1U << (FUNC_LOGIC_DRIVE_HOLD - 1U))) != 0U,
                    (mask & (1U << (FUNC_LOGIC_COAST - 1U))) != 0U,
                    (mask & (1U << (FUNC_LOGIC_DYNAMIC_BRAKE - 1U))) != 0U,
                    s_logic_notch);
    s_logic_active = mask;
}

/* Caller must hold s_func_mutex (or be single-threaded at init). */
static void func_apply_all_locked(void)
{
    if (!web_actuation_ready() || web_maintenance_active()) return;
    uint16_t desired = 0U;
    uint16_t logic = 0U;
    uint8_t dir = s_motion_forward ? FUNC_DIR_FWD : FUNC_DIR_REV;
    uint8_t st = (s_motion_speed != 0U) ? FUNC_STATE_MOVING : FUNC_STATE_STOPPED;
    for (uint8_t f = 0; f < SETTINGS_FUNC_MAP_COUNT; ++f) {
        if (s_func_bind_present || s_func_bind_count > 0U) {
            s_func_last_mask[f] = s_fn[f]
                ? func_eval_ex(s_func_bind, s_func_bind_count, f, st, dir,
                               logic_collect_cb, &logic, func_var_resolve, NULL)
                : 0U;
        } else {
            s_func_last_mask[f] = web_util_func_desired(&s_func_map[f], s_fn[f],
                                                        s_motion_forward, s_motion_speed);
        }
        desired |= s_func_last_mask[f];
    }
    uint16_t prev = s_outputs_applied;
    uint16_t turn_off = (uint16_t)(prev & ~desired);
    uint16_t turn_on = (uint16_t)(desired & ~prev);
    for (uint8_t bit = 0; bit < 9U; ++bit) {
        uint16_t b = (uint16_t)(1U << bit);
        if ((turn_off & b) != 0U) {
            if (auxio_set_enabled(func_out_channel(bit), false) == ESP_OK) s_outputs_applied &= (uint16_t)~b;
        } else if ((turn_on & b) != 0U) {
            if (auxio_set_enabled(func_out_channel(bit), true) == ESP_OK) s_outputs_applied |= b;
        }
    }
    logic_apply_locked(logic);
}

/* Per-function entry point used by the REST/DCC paths. All bindings are
 * evaluated because direction/motion conditions can affect several F-keys. */
static void func_apply_output_locked(uint8_t fn)
{
    if (fn >= SETTINGS_FUNC_MAP_COUNT) return;
    func_apply_all_locked();
}

void web_motion_changed(uint8_t speed, bool forward)
{
    if (!web_actuation_ready() || web_maintenance_active()) return;
    if (s_motion_initialized && speed == s_motion_speed && forward == s_motion_forward) {
        return;
    }
    /* Sample before waiting: an emergency reset that runs while this task is
     * blocked on the function lock must invalidate this update. */
    uint32_t epoch = web_control_safety_epoch_get();
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Drop this motion update: the outputs keep their current state and the
         * next DCC speed report retries instead of parking the decoder task. */
        ESP_LOGW(TAG_FUNC, "web_motion_changed: function lock busy, update dropped");
        return;
    }
    func_emergency_pending_apply_locked();
    if (web_control_safety_epoch_get() != epoch) {
        s_motion_speed = 0;
        s_motion_forward = true;
        s_motion_initialized = true;
        func_outputs_force_off_locked();
        sound_set_logic(false, false, false, false, s_logic_notch);
        if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
        return;
    }
    s_motion_initialized = true;
    s_motion_speed = speed;
    s_motion_forward = forward;
    func_apply_all_locked();
    /* An emergency reset may have run while the function lock was contended.
     * Its outputs must win over this in-flight update. */
    if (web_control_safety_epoch_get() != epoch) {
        /* Discard the whole in-flight update, including its motion mirror, so a
         * repeat of the same command cannot be swallowed by the early return. */
        s_motion_speed = 0;
        s_motion_forward = true;
        s_motion_initialized = true;
        func_outputs_force_off_locked();
        sound_set_logic(false, false, false, false, s_logic_notch);
    }
    if (s_func_mutex != NULL) {
        xSemaphoreGive(s_func_mutex);
    }
    web_log_event("Ход", "скор %u, напр %s", (unsigned)speed,
                  forward ? "вперёд" : "назад");
}

void web_emergency_reset(void)
{
    /* Invalidate every function/motion apply that is already in flight before
     * touching the shared state. This is lock-free and cannot be starved by a
     * handler that holds s_func_mutex across slow I/O. */
    web_control_safety_epoch_bump();
    portENTER_CRITICAL(&s_emergency_mux);
    s_emergency_pending = true;
    portEXIT_CRITICAL(&s_emergency_mux);
    bool locked = false;
    if (s_func_mutex != NULL) {
        /* Never block a DCC/safety callback behind an HTTP handler that holds
         * the function lock across storage/NVS. If the lock is busy, clear the
         * latched outputs and state directly; the epoch check in the apply
         * paths makes the reset win once that handler finishes. */
        locked = xSemaphoreTake(s_func_mutex, 0) == pdTRUE;
    }
    if (!locked) {
        ESP_LOGW(TAG_FUNC, "emergency reset without function lock");
    }
    memset(s_fn, 0, sizeof(s_fn));
    func_outputs_force_off_locked();
    sound_set_logic(false, false, false, false, s_logic_notch);
    s_motion_speed = 0;
    s_motion_initialized = true;
    if (locked) {
        portENTER_CRITICAL(&s_emergency_mux);
        s_emergency_pending = false;
        portEXIT_CRITICAL(&s_emergency_mux);
    }
    if (locked) xSemaphoreGive(s_func_mutex);
}

void web_func_audio_slots(uint8_t fn, uint8_t *slot_a, uint8_t *slot_b)
{
    if (fn >= SETTINGS_FUNC_MAP_COUNT || (s_func_bind_present && s_func_bind_count == 0U)) {
        if (slot_a != NULL) {
            *slot_a = 0U;
        }
        if (slot_b != NULL) {
            *slot_b = 0U;
        }
        return;
    }
    if (slot_a != NULL) {
        *slot_a = s_func_map[fn].slot_a;
    }
    if (slot_b != NULL) {
        *slot_b = s_func_map[fn].slot_b;
    }
}

/* Refresh the RAM snapshot used by the DCC/function hot path. NVS is read here
 * (init / upload / delete), never from web_apply_function(). */
static void func_tracks_cache_refresh(void)
{
    bool locked = false;
    if (s_func_mutex != NULL) {
        if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
            /* Keep the previous snapshot: a later refresh (upload/delete) will
             * rebuild it once the lock is free again. */
            ESP_LOGW(TAG_FUNC, "func_tracks_cache_refresh: function lock busy, skipped");
            return;
        }
        locked = true;
    }
    size_t count = 0;
    esp_err_t err = settings_tracks_load(s_func_tracks, &count);
    if (err == ESP_OK) {
        if (count > SETTINGS_MAX_TRACKS) count = SETTINGS_MAX_TRACKS;
        s_func_tracks_count = count;
        s_func_tracks_valid = true;
    } else if (err == ESP_ERR_NOT_FOUND) {
        s_func_tracks_count = 0;
        s_func_tracks_valid = true;
    } else {
        s_func_tracks_count = 0;
        s_func_tracks_valid = false;
    }
    if (locked) xSemaphoreGive(s_func_mutex);
}

/* Apply a function state exactly like the DCC decoder does: drive the mapped
 * AUX/light outputs and start/stop the mapped sound slots. Both the DCC
 * callback (rails mode) and POST /api/function (web mode) go through here, so
 * the reaction is identical regardless of the control source. Removed the old
 * hard-coded F2..F8 -> AUX1..AUX7 binding; everything now comes from the map. */
void web_apply_function(uint8_t fn, bool state)
{
    if (!web_actuation_ready() || web_maintenance_active()) return;
    if (fn >= SETTINGS_FUNC_MAP_COUNT) {
        return;
    }
    uint32_t epoch = web_control_safety_epoch_get();
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Do not touch s_fn or the outputs: a partially applied function would
         * keep the emergency stop from winning. The next packet retries. */
        ESP_LOGW(TAG_FUNC, "web_apply_function: function lock busy, F%u dropped",
                 (unsigned)fn);
        return;
    }
    func_emergency_pending_apply_locked();
    /* An emergency reset may have completed while we were waiting for the
     * function lock. Do not apply anything in that case. */
    if (web_control_safety_epoch_get() != epoch) {
        if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
        return;
    }

    bool changed = (s_fn[fn] != state);
    s_fn[fn] = state;
    func_apply_output_locked(fn);
    if (web_control_safety_epoch_get() != epoch) {
        /* web_emergency_reset() ran while this apply was in flight. */
        s_fn[fn] = false;
        func_outputs_force_off_locked();
        sound_set_logic(false, false, false, false, s_logic_notch);
        if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
        return;
    }

    char sounds[48];
    size_t sounds_used = 0;
    sounds[0] = '\0';

    /* With an active sound scheme the engine owns the function-key routing and
     * the reserved engine voices, so the legacy slot mapping below is skipped. */
    bool scheme_on = sound_enabled();
    if (changed && scheme_on && web_control_safety_epoch_get() == epoch) {
        sound_function(fn, state);
    }

    if (changed && !scheme_on && fn >= 1U && fn <= 20U) {
        uint8_t slot_a = 0, slot_b = 0;
        web_func_audio_slots(fn, &slot_a, &slot_b);
        bool use_b = slot_b != 0U;

        if (!state || (slot_a == 0U && !use_b)) {
            audio_voice_release_owned(s_legacy_voice[fn][0]);
            audio_voice_release_owned(s_legacy_voice[fn][1]);
            memset(s_legacy_voice[fn], 0, sizeof(s_legacy_voice[fn]));
        } else {
            /* RAM snapshot only: web_apply_function() runs on the DCC task and
             * must never touch NVS or the filesystem. */
            size_t count = s_func_tracks_count;
            if (s_func_tracks_valid) {
                const uint8_t want[2] = { slot_a, use_b ? slot_b : 0U };
                for (uint8_t k = 0; k < 2U; ++k) {
                    bool started = false;
                    if (web_control_safety_epoch_get() != epoch) break;
                    if (want[k] != 0U) {
                        for (size_t i = 0; i < count; ++i) {
                            if (s_func_tracks[i].slot == want[k] &&
                                s_func_tracks[i].enabled &&
                                s_func_tracks[i].file[0] != '\0') {
                                char abs_path[160];
                                snprintf(abs_path, sizeof(abs_path), WEB_USERDATA_DIR "/%s",
                                         s_func_tracks[i].file);
                                audio_voice_handle_t *h = &s_legacy_voice[fn][k];
                                if (audio_voice_get_state(*h) != AUDIO_VOICE_FINISHED ||
                                    audio_voice_alloc_owned(h) == ESP_OK) {
                                    started = audio_voice_play_owned(h, abs_path, true,
                                                                   web_get_voice_volume(fn)) == ESP_OK;
                                }
                                break;
                            }
                        }
                    }
                    if (started) {
                        buf_appendf(sounds, sizeof(sounds), &sounds_used,
                                    "%s%u", sounds_used ? "," : "", (unsigned)want[k]);
                    } else {
                        audio_voice_release_owned(s_legacy_voice[fn][k]);
                        memset(&s_legacy_voice[fn][k], 0, sizeof(s_legacy_voice[fn][k]));
                    }
                }
            }
        }
    }

    if (web_control_safety_epoch_get() != epoch) {
        /* The reset must win even if it arrived after the output/sound phase. */
        audio_voice_release_owned(s_legacy_voice[fn][0]);
        audio_voice_release_owned(s_legacy_voice[fn][1]);
        memset(s_legacy_voice[fn], 0, sizeof(s_legacy_voice[fn]));
        sound_request_stop();
        func_outputs_force_off_locked();
        sound_set_logic(false, false, false, false, s_logic_notch);
        s_fn[fn] = false;
        changed = false;
    }

    if (changed) {
        const settings_func_map_t *m = &s_func_map[fn];
        uint16_t des = func_desired_locked(fn, state);
        char aux[48];
        char tag[8];
        web_format_outputs(des, aux, sizeof(aux));
        snprintf(tag, sizeof(tag), "F%u", (unsigned)fn);
        /* With canonical bindings the legacy per-key dir/speed fields are
         * unused; report the actual motion state instead of misleading
         * dashes. In graph mode sound is owned by the scheme, not by a slot. */
        const bool canonical = s_func_bind_present || s_func_bind_count > 0U;
        const char *dir_text = canonical
            ? (s_motion_forward ? "вперёд" : "назад")
            : web_dir_name(m->dir);
        const char *spd_text = canonical
            ? (s_motion_speed != 0U ? "движ." : "стоп")
            : web_spd_name(m->speed);
        /* With a scheme active report the WAV file(s) this F triggers; an
         * AUX-only function (or F0 lights) must not look as if it plays a
         * sound just because a graph owns sound routing. "схема" remains the
         * fallback when the scheme reacts to the key but the event direction
         * has no sound state (e.g. a silent control transition). */
        char sound_name[64];
        const char *sound_text;
        if (!scheme_on) {
            sound_text = sounds_used ? sounds : "—";
        } else if (sound_graph_function_files(fn, state, sound_name, sizeof(sound_name)) > 0U &&
                   sound_name[0] != '\0') {
            sound_text = sound_name;
        } else {
            sound_text = sound_graph_function_used(fn) ? "схема" : "—";
        }
        web_log_event(tag, "%s | AUX: %s | звук: %s | напр: %s | скор: %s",
                      state ? "ВКЛ" : "ВЫКЛ", aux, sound_text,
                      dir_text, spd_text);
    }

    if (s_func_mutex != NULL) {
        xSemaphoreGive(s_func_mutex);
    }
}

bool web_func_map_get(uint8_t fn, uint8_t *slot_a, uint8_t *slot_b, uint16_t *aux,
                      uint8_t *dir, uint8_t *speed)
{
    if (fn >= SETTINGS_FUNC_MAP_COUNT) {
        return false;
    }
    if (slot_a != NULL) {
        *slot_a = s_func_map[fn].slot_a;
    }
    if (slot_b != NULL) {
        *slot_b = s_func_map[fn].slot_b;
    }
    if (aux != NULL) {
        *aux = s_func_map[fn].aux_mask;
    }
    if (dir != NULL) {
        *dir = s_func_map[fn].dir;
    }
    if (speed != NULL) {
        *speed = s_func_map[fn].speed;
    }
    return true;
}

bool web_func_map_set(uint8_t fn, uint8_t slot_a, uint8_t slot_b, uint16_t aux,
                      uint8_t dir, uint8_t speed)
{
    if (fn >= SETTINGS_FUNC_MAP_COUNT || slot_a > SETTINGS_MAX_TRACKS ||
        slot_b > SETTINGS_MAX_TRACKS || web_maintenance_active() || sound_graph_active()) {
        return false;
    }
    if (s_func_mutex == NULL) return false;
    bool bind_locked = false;
    if (s_bind_mutex != NULL) {
        if (xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
        bind_locked = true;
    }
    settings_func_map_t old_map[SETTINGS_FUNC_MAP_COUNT], next[SETTINGS_FUNC_MAP_COUNT];
    func_binding_t old[FUNC_BIND_MAX], bindings[FUNC_BIND_MAX] = { { 0 } };
    if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        if (bind_locked) xSemaphoreGive(s_bind_mutex);
        return false;
    }
    memcpy(old_map, s_func_map, sizeof(old_map));
    memcpy(next, s_func_map, sizeof(next));
    memcpy(old, s_func_bind, sizeof(old));
    size_t old_n = s_func_bind_count;
    xSemaphoreGive(s_func_mutex);
    next[fn].slot_a = slot_a;
    next[fn].slot_b = slot_b;
    next[fn].aux_mask = aux;
    next[fn].dir = dir;
    next[fn].speed = speed;
    size_t n = 0;
    if (settings_func_bind_legacy_convert(next, SETTINGS_FUNC_MAP_COUNT, bindings, &n) != ESP_OK) {
        if (bind_locked) xSemaphoreGive(s_bind_mutex);
        return false;
    }
    for (size_t i = 0; i < old_n && n < FUNC_BIND_MAX; ++i) {
        if (old[i].used && old[i].target_type != FUNC_TARGET_OUTPUT && old[i].target_type != FUNC_TARGET_SLOT)
            bindings[n++] = old[i];
    }
    bool saved = settings_func_map_save(next, SETTINGS_FUNC_MAP_COUNT) == ESP_OK;
    if (saved) saved = settings_func_bind_save(bindings, n) == ESP_OK;
    if (!saved) {
        /* Restore both NVS records; a single failed half of the pair must not
         * leave the legacy map and the canonical bindings disagreeing. */
        (void)settings_func_map_save(old_map, SETTINGS_FUNC_MAP_COUNT);
        (void)settings_func_bind_save(old, old_n);
        if (bind_locked) xSemaphoreGive(s_bind_mutex);
        return false;
    }
    if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        /* NVS is new but RAM could not be published: put NVS back so the next
         * boot does not adopt a change this call reported as failed. */
        (void)settings_func_map_save(old_map, SETTINGS_FUNC_MAP_COUNT);
        (void)settings_func_bind_save(old, old_n);
        if (bind_locked) xSemaphoreGive(s_bind_mutex);
        return false;
    }
    memcpy(s_func_map, next, sizeof(next));
    memcpy(s_func_bind, bindings, sizeof(bindings));
    s_func_bind_count = n;
    s_func_bind_present = true;
    func_apply_output_locked(fn);
    xSemaphoreGive(s_func_mutex);
    if (bind_locked) xSemaphoreGive(s_bind_mutex);
    {
        char auxs[48];
        char slots[24];
        size_t su = 0;
        char tag[8];
        web_format_outputs(aux, auxs, sizeof(auxs));
        slots[0] = '\0';
        buf_appendf(slots, sizeof(slots), &su, "%s",
                    slot_a != 0U ? "" : "—");
        if (slot_a != 0U) {
            buf_appendf(slots, sizeof(slots), &su, "%u", (unsigned)slot_a);
        }
        if (slot_b != 0U) {
            buf_appendf(slots, sizeof(slots), &su, ",%u", (unsigned)slot_b);
        }
        snprintf(tag, sizeof(tag), "F%u", (unsigned)fn);
        web_log_event(tag, "карта: AUX %s | звук %s | напр %s | скор %s",
                      auxs, slots, web_dir_name(dir), web_spd_name(speed));
    }
    return true;
}

static esp_err_t outputs_init(void)
{
    esp_err_t err = auxio_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG_FUNC, "auxio init failed");
    }
    return err;
}








/* Persist a candidate binding list and adopt it under the apply lock. The NVS
 * write runs outside s_func_mutex so a slow flash commit cannot stall DCC, and
 * a failed write rolls the RAM state and outputs back to the previous list.
 * Caller must hold s_bind_mutex (when it exists) so the read-modify-write and
 * the NVS commit are one serialized operation. */
static void release_legacy_voices_locked(void)
{
    for (size_t f = 0; f < SETTINGS_FUNC_MAP_COUNT; ++f) {
        audio_voice_release_owned(s_legacy_voice[f][0]);
        audio_voice_release_owned(s_legacy_voice[f][1]);
    }
    memset(s_legacy_voice, 0, sizeof(s_legacy_voice));
}

static bool web_func_bind_commit_locked(func_binding_t *tmp, size_t n)
{
    func_binding_t old[FUNC_BIND_MAX];
    size_t old_n;
    bool old_present;

    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Abort without persisting: the RAM list and the outputs stay exactly
         * as they were, so NVS keeps matching the previous bindings. */
        ESP_LOGW(TAG_FUNC, "web_func_bind_commit: function lock busy, not committed");
        return false;
    }
    memcpy(old, s_func_bind, sizeof(old));
    old_n = s_func_bind_count;
    old_present = s_func_bind_present;
    memcpy(s_func_bind, tmp, sizeof(s_func_bind));
    s_func_bind_count = n;
    s_func_bind_present = true;
    func_apply_output_locked(0);
    if (s_func_mutex != NULL) {
        xSemaphoreGive(s_func_mutex);
    }

    if (settings_func_bind_save(tmp, n) != ESP_OK) {
        ESP_LOGW(TAG_FUNC, "web_func_bind_commit: NVS save failed, rolling back");
        /* The new bindings were already applied to the outputs above. Put the
         * hardware back on the restored list too; otherwise RAM/NVS say "old"
         * while the AUX/light pins keep the rejected new state. */
        if (s_func_mutex == NULL) {
            memcpy(s_func_bind, old, sizeof(old));
            s_func_bind_count = old_n;
            s_func_bind_present = old_present;
            func_outputs_force_off_locked();
            func_apply_output_locked(0);
            return false;
        }
        if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) == pdTRUE) {
            memcpy(s_func_bind, old, sizeof(old));
            s_func_bind_count = old_n;
            s_func_bind_present = old_present;
            func_outputs_force_off_locked();
            func_apply_output_locked(0);
            xSemaphoreGive(s_func_mutex);
        } else {
            ESP_LOGW(TAG_FUNC, "web_func_bind_commit: rollback lock busy");
        }
        return false;
    }
    /* Only now that the empty list is durable may the legacy voices go away;
     * releasing them before a failed write would silence a rolled-back map. */
    if (n == 0U) {
        if (s_func_mutex == NULL) {
            release_legacy_voices_locked();
        } else if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) == pdTRUE) {
            release_legacy_voices_locked();
            xSemaphoreGive(s_func_mutex);
        } else {
            ESP_LOGW(TAG_FUNC, "web_func_bind_commit: voice cleanup lock busy");
        }
    }
    return true;
}

static bool web_func_bind_commit(func_binding_t *tmp, size_t n)
{
    if (s_bind_mutex != NULL &&
        xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG_FUNC, "web_func_bind_commit: bind lock busy, not committed");
        return false;
    }
    bool ok = web_func_bind_commit_locked(tmp, n);
    if (s_bind_mutex != NULL) xSemaphoreGive(s_bind_mutex);
    return ok;
}

static bool web_func_bind_snapshot(func_binding_t *out, size_t *count)
{
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG_FUNC, "web_func_bind_snapshot: function lock busy");
        return false;
    }
    memcpy(out, s_func_bind, sizeof(s_func_bind));
    *count = s_func_bind_count;
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
    return true;
}

bool web_func_bind_add(const func_binding_t *b)
{
    if (s_bind_mutex != NULL &&
        xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        return false;
    }
    func_binding_t tmp[FUNC_BIND_MAX];
    size_t n = 0;
    bool ok = web_func_bind_snapshot(tmp, &n) &&
              settings_func_bind_add(tmp, &n, b) == ESP_OK &&
              web_func_bind_commit_locked(tmp, n);
    if (s_bind_mutex != NULL) xSemaphoreGive(s_bind_mutex);
    return ok;
}

bool web_func_bind_remove(size_t idx)
{
    if (s_bind_mutex != NULL &&
        xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        return false;
    }
    func_binding_t tmp[FUNC_BIND_MAX];
    size_t n = 0;
    bool ok = web_func_bind_snapshot(tmp, &n) &&
              settings_func_bind_remove(tmp, &n, idx) == ESP_OK &&
              web_func_bind_commit_locked(tmp, n);
    if (s_bind_mutex != NULL) xSemaphoreGive(s_bind_mutex);
    return ok;
}

/* ---- output mapping carried by the active sound project -----------------
 *
 * The editor stores the device mapping inside its embedded project copy:
 *   editor.project.editor.bindTuples = ["fn:type:id:dir:state:flags:short:short_ms:min_ms:fade_ms", ...]
 *   editor.project.editor.auxCfg     = ["ch:level:effect", ...]
 * Keeping it with the graph makes AUX/light routing part of the sound pack.
 * The legacy NVS binding store is still authoritative for projects that do
 * not carry this metadata (old graphs, hand-edited bindings).
 */

static bool web_bind_tuple_parse(const char *text, func_binding_t *out)
{
    unsigned fn = 0, type = 0, id = 0, dir = 0, state = 0;
    unsigned flags = 0, short_table = 0, short_ms = 0, min_ms = 0, fade_ms = 0;
    char extra = 0;
    if (text == NULL || out == NULL ||
        sscanf(text, "%u:%u:%u:%u:%u:%u:%u:%u:%u:%u%c", &fn, &type, &id, &dir, &state,
               &flags, &short_table, &short_ms, &min_ms, &fade_ms, &extra) != 10) {
        return false;
    }
    if (fn >= SETTINGS_FUNC_MAP_COUNT ||
        type < FUNC_TARGET_OUTPUT || type > FUNC_TARGET_LOGIC ||
        dir > FUNC_DIR_REV || state > FUNC_STATE_STOPPED ||
        flags > 0xFFU || short_table > 0xFFU ||
        short_ms > 0xFFFFU || min_ms > 0xFFFFU || fade_ms > 0xFFFFU) {
        return false;
    }
    bool id_ok = type == FUNC_TARGET_OUTPUT ? id <= 8U
                 : type == FUNC_TARGET_LOGIC ? (id >= 1U && id <= 8U)
                 : type == FUNC_TARGET_SLOT ? (id >= 1U && id <= SETTINGS_MAX_TRACKS)
                 : id <= 0xFFU;
    if (!id_ok) return false;
    memset(out, 0, sizeof(*out));
    out->used = 1;
    out->fn = (uint8_t)fn;
    out->target_type = (uint8_t)type;
    out->target_id = (uint8_t)id;
    out->dir = (uint8_t)dir;
    out->state = (uint8_t)state;
    out->flags = (uint8_t)flags;
    out->short_table = (uint8_t)short_table;
    out->short_ms = (uint16_t)short_ms;
    out->min_ms = (uint16_t)min_ms;
    out->fade_ms = (uint16_t)fade_ms;
    return true;
}

static bool web_aux_tuple_parse(const char *text, uint8_t *ch, uint8_t *level, uint8_t *effect)
{
    unsigned c = 0, lv = 0, fx = 0;
    char extra = 0;
    if (text == NULL || ch == NULL || level == NULL || effect == NULL ||
        sscanf(text, "%u:%u:%u%c", &c, &lv, &fx, &extra) != 3) {
        return false;
    }
    if (c >= SETTINGS_AUX_COUNT || lv > 100U || fx >= AUXIO_EFFECT_COUNT) return false;
    *ch = (uint8_t)c;
    *level = (uint8_t)lv;
    *effect = (uint8_t)fx;
    return true;
}

/* Bounded literal search: the embedded built-in scheme blob has no NUL
 * terminator, so every scan is limited by the caller-provided length. */
static const char *web_json_find(const char *json, size_t len, const char *needle)
{
    if (json == NULL || needle == NULL) return NULL;
    size_t n = strlen(needle);
    if (n == 0U || n > len) return NULL;
    for (size_t i = 0; i + n <= len; ++i) {
        if (json[i] == needle[0] && memcmp(json + i, needle, n) == 0) return json + i;
    }
    return NULL;
}

/* Position of the opening '[' of a JSON array value for a top-level-looking
 * quoted key. Keys are unique in the editor metadata, and the tuple values
 * contain only digits and colons, so no full JSON parser is needed here. */
static const char *web_json_array_start(const char *json, size_t len, const char *key)
{
    if (json == NULL || key == NULL) return NULL;
    char needle[40];
    int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(needle)) return NULL;
    const char *p = web_json_find(json, len, needle);
    if (p == NULL) return NULL;
    const char *end = json + len;
    p += (size_t)n;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    if (p >= end || *p != ':') return NULL;
    ++p;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p < end && *p == '[' ? p : NULL;
}

static bool web_json_next_string(const char **cursor, const char *end, char *out,
                                 size_t capacity, bool *done)
{
    const char *p = *cursor;
    for (;;) {
        if (p >= end) return false;
        if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') { ++p; continue; }
        break;
    }
    if (*p == ']') {
        *done = true;
        *cursor = p + 1;
        return true;
    }
    if (*p != '"') return false;
    ++p;
    size_t n = 0;
    while (p < end && *p != '"') {
        if (*p == '\\' || n + 1U >= capacity) return false;
        out[n++] = *p++;
    }
    if (p >= end || *p != '"') return false;
    out[n] = '\0';
    *cursor = p + 1;
    *done = false;
    return true;
}

static bool web_bindings_equal(const func_binding_t *a, const func_binding_t *b, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (a[i].used != b[i].used || a[i].fn != b[i].fn ||
            a[i].target_type != b[i].target_type || a[i].target_id != b[i].target_id ||
            a[i].dir != b[i].dir || a[i].state != b[i].state ||
            a[i].mode != b[i].mode || a[i].flags != b[i].flags ||
            a[i].short_table != b[i].short_table || a[i].short_ms != b[i].short_ms ||
            a[i].min_ms != b[i].min_ms || a[i].fade_ms != b[i].fade_ms) {
            return false;
        }
    }
    return true;
}

/* Only projects written by an editor that stamps the mapping schema carry
 * trustworthy bindTuples/auxCfg. Older editor copies normalize those keys to
 * empty arrays; treating them as authoritative would clear F0 and all AUX. */
static bool web_json_output_map_version(const char *json, size_t len)
{
    const char *p = web_json_find(json, len, "\"outputMapVersion\"");
    if (p == NULL) return false;
    const char *end = json + len;
    p += strlen("\"outputMapVersion\"");
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    if (p >= end || *p != ':') return false;
    ++p;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    if (p >= end || *p != '1') return false;
    ++p;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p < end && (*p == ',' || *p == '}');
}

/* Parse the output mapping carried by an editor-stamped project. Returns
 * false only for malformed metadata; a project without outputMapVersion is
 * valid but carries no mapping. */
static bool web_parse_project_outputs(const char *json, size_t len,
                                      func_binding_t *binds, size_t *bind_count,
                                      bool *have_binds,
                                      settings_aux_cfg_t *aux, bool *have_aux)
{
    *bind_count = 0;
    *have_binds = false;
    *have_aux = false;
    memset(aux, 0, sizeof(*aux) * SETTINGS_AUX_COUNT);
    if (json == NULL || len == 0U) return false;
    if (!web_json_output_map_version(json, len)) return true;
    const char *end = json + len;

    const char *array = web_json_array_start(json, len, "bindTuples");
    if (array != NULL) {
        bool ok = true, done = false;
        const char *p = array + 1;
        while (!done) {
            char item[96];
            if (!web_json_next_string(&p, end, item, sizeof(item), &done)) { ok = false; break; }
            if (done) break;
            if (*bind_count >= FUNC_BIND_MAX ||
                !web_bind_tuple_parse(item, &binds[*bind_count])) {
                ok = false;
                break;
            }
            ++*bind_count;
        }
        if (!ok) return false;
        *have_binds = true;
    }

    array = web_json_array_start(json, len, "auxCfg");
    if (array != NULL) {
        bool ok = true, done = false;
        const char *p = array + 1;
        while (!done) {
            char item[32];
            if (!web_json_next_string(&p, end, item, sizeof(item), &done)) { ok = false; break; }
            if (done) break;
            uint8_t ch = 0, level = 0, effect = 0;
            if (!web_aux_tuple_parse(item, &ch, &level, &effect)) { ok = false; break; }
            aux[ch].level = level;
            aux[ch].effect = effect;
        }
        if (!ok) return false;
        *have_aux = true;
    }
    return true;
}

/* Used by the graph apply/import paths before they commit a project. */
bool web_func_project_outputs_valid(const char *json, size_t len, bool *has_mapping)
{
    if (has_mapping != NULL) *has_mapping = false;
    if (json == NULL || len == 0U) return false;
    func_binding_t *binds = calloc(FUNC_BIND_MAX, sizeof(*binds));
    if (binds == NULL) return false;
    settings_aux_cfg_t aux[SETTINGS_AUX_COUNT];
    size_t bind_count = 0;
    bool have_binds = false, have_aux = false;
    bool ok = web_parse_project_outputs(json, len, binds, &bind_count, &have_binds,
                                        aux, &have_aux);
    free(binds);
    if (ok && has_mapping != NULL) *has_mapping = have_binds || have_aux;
    return ok;
}

bool web_func_apply_project_outputs(const char *json, size_t len)
{
    if (json == NULL || len == 0U) return false;
    func_binding_t *binds = calloc(FUNC_BIND_MAX, sizeof(*binds));
    if (binds == NULL) return false;
    settings_aux_cfg_t aux[SETTINGS_AUX_COUNT];
    size_t bind_count = 0;
    bool have_binds = false, have_aux = false;
    if (!web_parse_project_outputs(json, len, binds, &bind_count, &have_binds, aux, &have_aux)) {
        free(binds);
        return false;
    }

    bool handled = false;
    bool apply_ok = true;
    if (have_binds) {
        bool bind_ok = true;
        if (s_bind_mutex != NULL &&
            xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
            bind_ok = false;
        } else {
            bool same = false;
            bool locked = s_func_mutex != NULL &&
                          xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) == pdTRUE;
            if (locked) {
                same = s_func_bind_present && s_func_bind_count == bind_count &&
                       web_bindings_equal(s_func_bind, binds, bind_count);
                xSemaphoreGive(s_func_mutex);
            }
            if (!same) {
                if (web_func_bind_commit_locked(binds, bind_count)) {
                    (void)settings_func_bind_version_save(SETTINGS_FUNC_BIND_VERSION);
                } else {
                    ESP_LOGW(TAG_FUNC, "project output bindings were not saved");
                    bind_ok = false;
                }
            }
            if (s_bind_mutex != NULL) xSemaphoreGive(s_bind_mutex);
        }
        if (!bind_ok) {
            free(binds);
            return false;
        }
        handled = true;
    }
    if (have_aux) {
        settings_aux_cfg_t current[SETTINGS_AUX_COUNT];
        web_func_aux_snapshot(current);
        for (uint8_t ch = 0; ch < SETTINGS_AUX_COUNT; ++ch) {
            if (current[ch].level == aux[ch].level && current[ch].effect == aux[ch].effect) continue;
            if (web_func_aux_update(ch, aux[ch].level, aux[ch].effect) != WEB_AUX_UPDATE_OK) {
                ESP_LOGW(TAG_FUNC, "project AUX config for channel %u was not saved", (unsigned)ch);
                apply_ok = false;
            }
        }
        handled = true;
    }
    free(binds);
    return handled && apply_ok;
}

/* Recompute light/AUX outputs from the current binding list. Used after a
 * project mapping was applied while maintenance suppressed actuation, once
 * the maintenance window is closed. */
void web_func_reapply_outputs(void)
{
    if (s_func_mutex == NULL) {
        func_apply_output_locked(0);
        return;
    }
    if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) == pdTRUE) {
        func_apply_output_locked(0);
        xSemaphoreGive(s_func_mutex);
    } else {
        ESP_LOGW(TAG_FUNC, "web_func_reapply_outputs: function lock busy");
    }
}

bool web_func_sync_outputs_from_active_project(void)
{
    sound_graph_status_t st;
    memset(&st, 0, sizeof(st));
    sound_graph_status_get(&st);
    if (!st.active || st.id[0] == '\0' || st.revision == 0U) return false;
    char *json = NULL;
    size_t len = 0;
    uint32_t actual = 0;
    if (sg_store_read(st.id, st.revision, &json, &len, &actual) != ESP_OK || json == NULL) {
        free(json);
        return false;
    }
    bool handled = web_func_apply_project_outputs(json, len);
    free(json);
    return handled;
}

/* A reference project written by an older firmware/editor has no output
 * mapping metadata. It can also arrive with an empty legacy binding store,
 * because the old Sound Schemes view cleared the bindings on save/activate.
 * In that exact combination boot would leave F/AUX outputs silent until the
 * editor is opened. Adopt the current built-in reference mapping instead.
 * The check is deliberately narrow: built-in project, empty store, and a
 * stored project WITHOUT the mapping schema marker. */
static bool web_func_restore_default_outputs(const char *builtin_json, size_t builtin_len,
                                              bool allow_seeded)
{
    if (builtin_json == NULL || builtin_len == 0U) return false;
    sound_graph_status_t st;
    memset(&st, 0, sizeof(st));
    sound_graph_status_get(&st);
    if (!st.active || st.revision == 0U || strcmp(st.id, SG_DEFAULT_PROJECT_ID) != 0) {
        return false;
    }
    if (s_func_mutex == NULL ||
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        return false;
    }
    bool empty = s_func_bind_count == 0U;
    xSemaphoreGive(s_func_mutex);
    /* A store filled with the factory F0 seed in this boot is still a lost
     * mapping, not a user choice: the full reference mapping may replace it. */
    if (!empty && !allow_seeded) return false;

    char *active = NULL;
    size_t active_len = 0;
    uint32_t actual = 0;
    esp_err_t err = sg_store_read(st.id, st.revision, &active, &active_len, &actual);
    if (err != ESP_OK || active == NULL) {
        free(active);
        return false;
    }
    bool mapped = web_json_output_map_version(active, active_len);
    free(active);
    if (mapped) return false; /* a marked project with an empty list is intentional */

    bool has_mapping = false;
    if (!web_func_project_outputs_valid(builtin_json, builtin_len, &has_mapping) || !has_mapping) {
        return false;
    }
    return web_func_apply_project_outputs(builtin_json, builtin_len);
}


esp_err_t web_func_init(void)
{
    memset(s_fn, 0, sizeof(s_fn));
    s_func_mutex = xSemaphoreCreateMutex();
    if (s_func_mutex == NULL) return ESP_ERR_NO_MEM;
    s_bind_mutex = xSemaphoreCreateMutex();
    if (s_bind_mutex == NULL) return ESP_ERR_NO_MEM;
    s_aux_mutex = xSemaphoreCreateMutex();
    if (s_aux_mutex == NULL) return ESP_ERR_NO_MEM;

    esp_err_t err;
    {
        size_t cat_count = 0;
        err = settings_track_cats_load(s_track_cat, &cat_count);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) return err;
        s_track_cat_loaded = true;
    }
    {
        size_t fmap_count = 0;
        err = settings_func_map_load(s_func_map, &fmap_count);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) return err;
    }
    memset(s_func_bind, 0, sizeof(s_func_bind));
    s_func_bind_count = 0;
    err = func_bind_load();
    if (err != ESP_OK) return err;

    /* A decoder that was flashed over an older build can carry an empty
     * binding store: sounds keep working from the graph while F0/AUX stay
     * silent until the editor writes outputs. Seed the factory outputs once
     * after the update; a later intentionally empty list is preserved by the
     * schema marker. */
    uint8_t bind_version = 0;
    bool bind_versioned =
        settings_func_bind_version_load(&bind_version) == ESP_OK &&
        bind_version >= SETTINGS_FUNC_BIND_VERSION;
    bool bindings_seeded = false;
    if (s_func_bind_count == 0U && !bind_versioned) {
        if (func_bind_seed_factory()) {
            bindings_seeded = true;
            ESP_LOGW(TAG_FUNC, "empty bindings after update: restored factory F0/AUX outputs");
        }
    }
    if (!bind_versioned && s_func_bind_count > 0U) {
        (void)settings_func_bind_version_save(SETTINGS_FUNC_BIND_VERSION);
    }
    if (s_func_bind_count == 0U) {
        /* A stored empty binding list is a valid "no outputs" state, but it is
         * also what an older editor could leave behind. Sounds keep working
         * from the graph while F0/AUX stay silent, so make the cause visible. */
        ESP_LOGW(TAG_FUNC, "no function bindings: AUX/light outputs stay off "
                 "until the editor writes its outputs");
    }
    func_tracks_cache_refresh();

    /* Bring up the AUX outputs before restoring the saved per-channel level/
     * effect: auxio_config() only programmes channels that auxio_init() has
     * created, otherwise it fails and the values are overwritten with defaults. */
    err = outputs_init();
    if (err != ESP_OK) return err;

    {
        size_t aux_count = 0;
        err = settings_aux_cfg_load(s_aux_cfg, &aux_count);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) return err;
        for (uint8_t i = 0; i < SETTINGS_AUX_COUNT; ++i) {
            if (s_aux_cfg[i].level > 100U) s_aux_cfg[i].level = 100U;
            if ((uint32_t)s_aux_cfg[i].effect >= AUXIO_EFFECT_COUNT)
                s_aux_cfg[i].effect = AUXIO_EFFECT_STEADY;
            uint8_t pwm = aux_level_to_pwm(s_aux_cfg[i].level);
            err = auxio_config(i, pwm, 0, (auxio_effect_t)s_aux_cfg[i].effect,
                               aux_effect_period(s_aux_cfg[i].effect));
            if (err != ESP_OK) return err;
        }
    }
    /* The active sound project carries its output mapping (F-key -> AUX/light,
     * AUX level/effect). Restore it here so a full flash or NVS erase cannot
     * leave AUX dark while the scheme and sounds are still installed. Projects
     * without that metadata keep the legacy binding store loaded above. */
    if (web_func_sync_outputs_from_active_project()) {
        ESP_LOGI(TAG_FUNC, "output mapping restored from the active sound project");
    } else {
        size_t builtin_len = 0;
        const char *builtin = default_scheme_blob(&builtin_len);
        if (web_func_restore_default_outputs(builtin, builtin_len, bindings_seeded)) {
            ESP_LOGW(TAG_FUNC, "legacy reference: restored built-in output mapping");
            web_log_event("AUX", "восстановлен маппинг выходов встроенной схемы");
        }
    }
    return ESP_OK;
}

void web_func_refresh_tracks(void)
{
    func_tracks_cache_refresh();
}

uint32_t web_func_levels(void)
{
    uint32_t levels = 0;
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Fail-safe snapshot: report no active functions instead of blocking. */
        ESP_LOGW(TAG_FUNC, "web_func_levels: function lock busy");
        return 0U;
    }
    for (uint8_t fn = 0; fn < WEB_FN_COUNT; ++fn) if (s_fn[fn]) levels |= 1UL << fn;
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
    return levels;
}

void web_func_io_state(uint16_t *outputs, uint16_t *logic, uint32_t *functions)
{
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Never read the shared mirrors unlocked: return an empty snapshot. */
        ESP_LOGW(TAG_FUNC, "web_func_io_state: function lock busy");
        *outputs = 0U;
        *logic = 0U;
        *functions = 0U;
        return;
    }
    *outputs = s_outputs_applied;
    *logic = s_logic_active;
    uint32_t fn = 0;
    for (uint8_t i = 0; i < WEB_FN_COUNT; ++i) if (s_fn[i]) fn |= 1UL << i;
    *functions = fn;
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
}

uint8_t web_func_track_cat(size_t index)
{
    return index < SETTINGS_MAX_TRACKS ? s_track_cat[index] : 0;
}

void web_func_track_cat_set(size_t index, uint8_t cat)
{
    if (index >= SETTINGS_MAX_TRACKS) return;
    s_track_cat[index] = cat;
    (void)settings_track_cats_save(s_track_cat, SETTINGS_MAX_TRACKS);
}

esp_err_t web_func_reconcile_slots(const bool *slots)
{
    settings_func_map_t old_map[SETTINGS_FUNC_MAP_COUNT];
    settings_func_map_t new_map[SETTINGS_FUNC_MAP_COUNT];
    func_binding_t old_bind[FUNC_BIND_MAX];
    func_binding_t new_bind[FUNC_BIND_MAX];
    size_t old_bind_count;
    size_t new_bind_count;
    bool func_locked = false;
    bool bind_locked = false;
    bool map_changed = false;
    bool bind_changed = false;

    if (s_bind_mutex != NULL) {
        if (xSemaphoreTake(s_bind_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        bind_locked = true;
    }
    if (s_func_mutex != NULL) {
        if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
            /* Abort without pruning: an unlocked edit could race the apply path. */
            ESP_LOGW(TAG_FUNC, "web_func_reconcile_slots: function lock busy, skipped");
            if (bind_locked) xSemaphoreGive(s_bind_mutex);
            return ESP_ERR_TIMEOUT;
        }
        func_locked = true;
    }

    /* Snapshot first: the copy below is pruned on stack and then published, so
     * the NVS write can run outside s_func_mutex with a rollback snapshot. */
    memcpy(old_map, s_func_map, sizeof(old_map));
    memcpy(new_map, s_func_map, sizeof(new_map));
    memcpy(old_bind, s_func_bind, sizeof(old_bind));
    old_bind_count = s_func_bind_count;
    new_bind_count = s_func_bind_count;

    for (uint8_t fn = 0; fn < SETTINGS_FUNC_MAP_COUNT; ++fn) {
        if (new_map[fn].slot_a != 0U &&
            (new_map[fn].slot_a > SETTINGS_MAX_TRACKS ||
             !slots[new_map[fn].slot_a])) {
            new_map[fn].slot_a = 0;
            map_changed = true;
        }
        if (new_map[fn].slot_b != 0U &&
            (new_map[fn].slot_b > SETTINGS_MAX_TRACKS ||
             !slots[new_map[fn].slot_b])) {
            new_map[fn].slot_b = 0;
            map_changed = true;
        }
    }

    size_t kept_bind = 0;
    for (size_t i = 0; i < old_bind_count; ++i) {
        const func_binding_t *b = &old_bind[i];
        if (b->used && b->target_type == FUNC_TARGET_SLOT &&
            (b->target_id == 0U || b->target_id > SETTINGS_MAX_TRACKS ||
             !slots[b->target_id])) {
            bind_changed = true;
            continue;
        }
        if (kept_bind != i) new_bind[kept_bind] = *b;
        ++kept_bind;
    }
    if (bind_changed) {
        new_bind_count = kept_bind;
    }

    if (map_changed) memcpy(s_func_map, new_map, sizeof(new_map));
    if (bind_changed) {
        memcpy(s_func_bind, new_bind, sizeof(new_bind));
        s_func_bind_count = new_bind_count;
    }
    if (func_locked) xSemaphoreGive(s_func_mutex);

    esp_err_t result = ESP_OK;
    if (map_changed) {
        esp_err_t save = settings_func_map_save(new_map, SETTINGS_FUNC_MAP_COUNT);
        if (result == ESP_OK) result = save;
    }
    if (bind_changed) {
        esp_err_t save = settings_func_bind_save(new_bind, new_bind_count);
        if (result == ESP_OK) result = save;
    }

    if (result != ESP_OK) {
        ESP_LOGW(TAG_FUNC, "web_func_reconcile_slots: NVS save failed, rolling back");
        /* Restore both NVS records so a partial save (map ok, bindings failed,
         * or vice versa) cannot survive the rollback. */
        if (map_changed) (void)settings_func_map_save(old_map, SETTINGS_FUNC_MAP_COUNT);
        if (bind_changed) (void)settings_func_bind_save(old_bind, old_bind_count);
        if (s_func_mutex == NULL) {
            memcpy(s_func_map, old_map, sizeof(old_map));
            memcpy(s_func_bind, old_bind, sizeof(old_bind));
            s_func_bind_count = old_bind_count;
        } else if (xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) == pdTRUE) {
            memcpy(s_func_map, old_map, sizeof(old_map));
            memcpy(s_func_bind, old_bind, sizeof(old_bind));
            s_func_bind_count = old_bind_count;
            xSemaphoreGive(s_func_mutex);
        } else {
            ESP_LOGW(TAG_FUNC, "web_func_reconcile_slots: rollback lock busy");
        }
    }
    if (bind_locked) xSemaphoreGive(s_bind_mutex);
    func_tracks_cache_refresh();
    return result;
}

bool web_func_slots_referenced(const bool *slot_used)
{
    bool binding_ref = false;
    bool func_locked = s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(100)) == pdTRUE;
    if (func_locked) {
        for (size_t i = 0; i < s_func_bind_count; ++i) {
            const func_binding_t *b = &s_func_bind[i];
            if (b->used && b->target_type == FUNC_TARGET_SLOT &&
                b->target_id >= 1U && b->target_id <= SETTINGS_MAX_TRACKS &&
                slot_used[b->target_id]) {
                binding_ref = true;
                break;
            }
        }
        for (uint8_t f = 0; f < SETTINGS_FUNC_MAP_COUNT && !binding_ref; ++f) {
            uint8_t a = s_func_map[f].slot_a;
            uint8_t b = s_func_map[f].slot_b;
            if ((a >= 1U && a <= SETTINGS_MAX_TRACKS && slot_used[a]) ||
                (b >= 1U && b <= SETTINGS_MAX_TRACKS && slot_used[b])) {
                binding_ref = true;
            }
        }
        xSemaphoreGive(s_func_mutex);
    }
    return binding_ref;
}


void web_func_states(bool out[WEB_FN_COUNT])
{
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Fail-safe snapshot: report every function off instead of blocking. */
        ESP_LOGW(TAG_FUNC, "web_func_states: function lock busy");
        memset(out, 0, sizeof(s_fn));
        return;
    }
    memcpy(out, s_fn, sizeof(s_fn));
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
}

const char *web_func_output_name(uint8_t ch)
{
    return ch < WEB_ARRAY_SIZE(WEB_OUT_NAMES) ? WEB_OUT_NAMES[ch] : "";
}

size_t web_func_bind_count_get(void)
{
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Fail-safe snapshot: report an empty list instead of blocking. */
        ESP_LOGW(TAG_FUNC, "web_func_bind_count_get: function lock busy");
        return 0U;
    }
    size_t count = s_func_bind_count;
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
    return count;
}

bool web_func_bind_at(size_t idx, func_binding_t *out)
{
    if (out == NULL) return false;
    memset(out, 0, sizeof(*out));
    if (s_func_mutex != NULL &&
        xSemaphoreTake(s_func_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Abort the read: the caller must not see a half-copied record. */
        ESP_LOGW(TAG_FUNC, "web_func_bind_at: function lock busy");
        return false;
    }
    bool ok = idx < s_func_bind_count && idx < FUNC_BIND_MAX;
    if (ok) *out = s_func_bind[idx];
    if (s_func_mutex != NULL) xSemaphoreGive(s_func_mutex);
    return ok;
}

void web_func_aux_snapshot(settings_aux_cfg_t out[SETTINGS_AUX_COUNT])
{
    if (s_aux_mutex != NULL &&
        xSemaphoreTake(s_aux_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        /* Fail-safe snapshot: report zeros instead of a torn array. */
        ESP_LOGW(TAG_FUNC, "web_func_aux_snapshot: aux lock busy");
        memset(out, 0, sizeof(s_aux_cfg));
        return;
    }
    memcpy(out, s_aux_cfg, sizeof(s_aux_cfg));
    if (s_aux_mutex != NULL) xSemaphoreGive(s_aux_mutex);
}

web_aux_update_t web_func_aux_update(uint8_t ch, uint8_t level, uint8_t fx)
{
    if (ch >= SETTINGS_AUX_COUNT) return WEB_AUX_UPDATE_SAVE_FAIL;
    if (s_aux_mutex != NULL &&
        xSemaphoreTake(s_aux_mutex, pdMS_TO_TICKS(WEB_FUNC_LOCK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG_FUNC, "web_func_aux_update: aux lock busy");
        return WEB_AUX_UPDATE_SAVE_FAIL;
    }
    settings_aux_cfg_t previous = s_aux_cfg[ch];
    web_aux_update_t result = WEB_AUX_UPDATE_OK;
    s_aux_cfg[ch].level = level;
    s_aux_cfg[ch].effect = fx;
    if (settings_aux_cfg_save(s_aux_cfg, SETTINGS_AUX_COUNT) != ESP_OK) {
        s_aux_cfg[ch] = previous;
        result = WEB_AUX_UPDATE_SAVE_FAIL;
    } else {
        uint8_t pwm = aux_level_to_pwm(level);
        if (auxio_config(ch, pwm, 0, (auxio_effect_t)fx, aux_effect_period(fx)) != ESP_OK) {
            s_aux_cfg[ch] = previous;
            (void)settings_aux_cfg_save(s_aux_cfg, SETTINGS_AUX_COUNT);
            uint8_t prev_pwm = aux_level_to_pwm(previous.level);
            (void)auxio_config(ch, prev_pwm, 0, (auxio_effect_t)previous.effect,
                               aux_effect_period(previous.effect));
            result = WEB_AUX_UPDATE_APPLY_FAIL;
        }
    }
    if (s_aux_mutex != NULL) xSemaphoreGive(s_aux_mutex);
    return result;
}
