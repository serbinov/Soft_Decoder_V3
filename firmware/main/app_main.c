#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/gpio.h"
#if defined(ESP_PLATFORM)
#include "esp_partition.h"
#endif
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "audio.h"
#include "auxio.h"
#include "dcc.h"
#include "default_scheme_data.h"
#include "motor.h"
#include "pinmap.h"
#include "platform_compat.h"
#include "provision.h"
#include "settings.h"
#include "sound.h"
#include "sound_graph_store.h"
#include "storage.h"
#include "track.h"
#include "web.h"

static const char *TAG = "soft_decoder";

/* RTOS task budget contract. Safety and motor must run every 10 ms and the DCC
 * receiver has the highest application priority; keep the values in one place
 * so a drift is caught at compile time instead of only in a stale document. */
#define SAFETY_TASK_STACK       3072U
#define SAFETY_TASK_PRIO        6U
#define SAFETY_PERIOD_MS        10U
#define PERSISTENCE_TASK_STACK  4096U
#define PERSISTENCE_TASK_PRIO   3U
#define PERSISTENCE_PERIOD_MS   100U
_Static_assert(SAFETY_PERIOD_MS == 10U, "safety period must stay 10 ms");
_Static_assert(SAFETY_TASK_STACK >= 3072U, "safety stack regression");
_Static_assert(SAFETY_TASK_PRIO > PERSISTENCE_TASK_PRIO,
               "safety must outrank the persistence worker");
_Static_assert(PERSISTENCE_PERIOD_MS == 100U, "persistence period drift");

/* Brownout reset reason (ESP_RST_BROWNOUT from esp_system.h). */
static QueueHandle_t s_safety_ready;
static bool s_motor_stall_latched;
static portMUX_TYPE s_safety_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_function_cleanup_requested;
/* Brownout recovery latch: a brownout reset must not resume the last duty.
 * Motion stays inhibited until a clean stop (DCC speed 0) or a power cycle. */
static bool s_brownout_latched;
static bool s_brownout_block_logged;
static bool s_layout_ok = true;
static bool s_pins_ok = true;

static bool platform_layout_ok(void)
{
#if defined(ESP_PLATFORM)
    const esp_partition_t *od = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    const esp_partition_t *a0 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    const esp_partition_t *a1 = esp_partition_find_first(
        ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, NULL);
    bool ok = od != NULL && a0 != NULL && a1 != NULL &&
              od->address == PLATFORM_OTADATA_OFFSET && od->size == PLATFORM_OTADATA_SIZE &&
              a0->address == PLATFORM_OTA_0_OFFSET && a0->size == PLATFORM_OTA_SLOT_SIZE &&
              a1->address == PLATFORM_OTA_1_OFFSET && a1->size == PLATFORM_OTA_SLOT_SIZE;
    if (!ok) {
        ESP_LOGE("ota_compat", "platform layout mismatch: expected otadata=0x%lx/0x%lx ota0=0x%lx/0x%lx ota1=0x%lx/0x%lx",
                 (unsigned long)PLATFORM_OTADATA_OFFSET, (unsigned long)PLATFORM_OTADATA_SIZE,
                 (unsigned long)PLATFORM_OTA_0_OFFSET, (unsigned long)PLATFORM_OTA_SLOT_SIZE,
                 (unsigned long)PLATFORM_OTA_1_OFFSET, (unsigned long)PLATFORM_OTA_SLOT_SIZE);
    }
    return ok;
#else
    return true;  /* host tests use stubs */
#endif
}

static void update_decoder_address(void)
{
    dcc_reload_config();
}

static bool brownout_clear_if_safe(void)
{
    bool cleared = false;
    portENTER_CRITICAL(&s_safety_mux);
    s_brownout_latched = false;
    s_brownout_block_logged = false;
    /* The SAFETY inhibit is shared: a clean stop only clears the brownout
     * cause, never a failed platform layout or pin map. */
    if (!s_motor_stall_latched && s_layout_ok && s_pins_ok) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, false);
        cleared = true;
    }
    portEXIT_CRITICAL(&s_safety_mux);
    if (cleared) {
        ESP_LOGW(TAG, "BROWNOUT latch cleared by a clean stop");
        web_log_event("Power", "brownout recovery: clean stop received");
    } else {
        ESP_LOGW(TAG, "BROWNOUT latch cleared; safety inhibit retained");
    }
    return cleared;
}

static void brownout_clear_on_clean_stop(void)
{
    if (s_brownout_latched) (void)brownout_clear_if_safe();
}

/* G-RTOS-4: a brownout reset may leave the throttle at the last non-zero
 * speed. Latch motion off at boot and only release it after an explicit stop
 * (or a clean power cycle). As with the emergency stop below, a broadcast stop
 * does not count. Returning true means the command was consumed by
 * the recovery policy and must not reach the motor. */
static bool brownout_blocks_motion(uint8_t speed128)
{
    if (!s_brownout_latched) {
        return false;
    }
    if (speed128 != 0U) {
        if (!s_brownout_block_logged) {
            s_brownout_block_logged = true;
            ESP_LOGW(TAG, "BROWNOUT latch: speed %u ignored until a stop command",
                     (unsigned)speed128);
            web_log_event("Power", "brownout: speed %u ignored until stop",
                          (unsigned)speed128);
        }
        return true;
    }
    if (!dcc_speed_is_broadcast()) (void)brownout_clear_if_safe();
    return false;
}

/* The web emergency stop is held until this locomotive's throttle is set to
 * zero. A broadcast stop does not count: the station resumes the old speed
 * afterwards. Call with the rails lease held; true means "ignore the speed". */
static bool estop_blocks_motion(uint8_t speed128)
{
    static bool logged;
    if (!motor_estop_latched()) {
        logged = false;
        return false;
    }
    /* DCC is driving: a rail dropout must not pass for a DC throttle at zero. */
    track_note_dcc_motor_command();
    if (speed128 != 0U) {
        if (!logged) {
            logged = true;
            ESP_LOGW(TAG, "E-STOP latch: speed %u ignored until speed 0",
                     (unsigned)speed128);
            web_log_event("Стоп", "скорость %u не принята: сначала поставьте 0",
                          (unsigned)speed128);
        }
        return true;
    }
    if (!dcc_speed_is_broadcast()) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_ESTOP, false);
        logged = false;
        ESP_LOGW(TAG, "E-STOP latch cleared by DCC speed 0");
        web_log_event("Стоп", "экстренный стоп снят: скорость 0");
    }
    return false;
}

static void on_dcc_speed(uint8_t speed128, bool forward)
{
    if (track_is_dc_mode()) {
        return;
    }
    /* BEMF calibration runs the motor open-loop. A command station keeps
     * refreshing the last speed (usually 0 while the loco is parked), and
     * motor_set_speed(0) cancels calibration. Ignore DCC speed while the
     * calibration owns the bridge; an explicit DCC e-stop/reset still calls
     * motor_emergency_stop() directly and cancels it for safety. */
    if (motor_bemf_cal_active()) {
        return;
    }
    if (!web_control_rails_begin(NULL)) {
        /* Never drop a stop because the control mutex/lease is momentarily
         * busy: if the rails still own control, stop source-independently. */
        if (speed128 == 0U && web_control_source_is_rails()) {
            (void)motor_set_speed(0, forward);
            web_motion_changed(0, forward);
        }
        return;
    }
    if (estop_blocks_motion(speed128)) {
        web_control_rails_end();
        return;
    }
    /* A brownout recovery latch applies only while the rails own control;
     * a DCC speed must not clear it in web mode. */
    if (brownout_blocks_motion(speed128)) {
        web_control_rails_end();
        return;
    }
    /* Log every decoded speed change so the actual command received from
     * the throttle can be compared with what the motor does (only on a
     * change or an accept/reject transition, so a refreshing command
     * station does not flood the log). */
    static bool have_last;
    static uint8_t last_speed;
    static bool last_forward;
    static bool last_ok;
    bool changed = !have_last || speed128 != last_speed || forward != last_forward;
    esp_err_t err = motor_set_speed(speed128, forward);
    if (err == ESP_OK) {
        if (changed || !last_ok) {
            ESP_LOGI(TAG, "DCC speed: %u %s", (unsigned)speed128,
                     forward ? "fwd" : "rev");
        }
        track_note_dcc_motor_command();
    /* Re-evaluate the function direction/speed gates (web.c skips the
     * update when nothing actually changed). */
        web_motion_changed(speed128, forward);
    } else if (changed || last_ok) {
        ESP_LOGW(TAG, "DCC speed rejected: %u %s (%s, inhibited=%d, cal=%d)",
                 (unsigned)speed128, forward ? "fwd" : "rev",
                 esp_err_to_name(err), (int)motor_is_inhibited(),
                 (int)motor_bemf_cal_active());
    }
    have_last = true;
    last_speed = speed128;
    last_forward = forward;
    last_ok = (err == ESP_OK);
    web_control_rails_end();
}

/* Both the DCC stream (rails mode) and the web UI apply a function through the
 * same web_apply_function(): mapped AUX/light outputs plus the mapped sound
 * slots, so the reaction is identical regardless of the control source. */
static void on_dcc_function(uint8_t fn, bool state)
{
    if (track_is_dc_mode()) {
        return;
    }
    /* Control source isolation: in web mode the DCC stream must not drive
     * functions/light/AUX — everything (including AUX) is web-controlled. */
    if (!web_control_rails_begin(NULL)) {
        return;
    }
    web_apply_function(fn, state);
    web_control_rails_end();
}

static esp_err_t on_dcc_cv_write(uint16_t cv, uint8_t value, bool service_mode)
{
    esp_err_t err = settings_cv_write(cv, value);
    if (err != ESP_OK) {
        return err;
    }
    /* Flash writes run in the persistence worker, never in the DCC callback. */
    settings_cv_commit_deferred();
    if (cv == 63U || (cv == 8U && value == 8U)) {
        uint8_t volume = 0;
        (void)settings_cv_read(63U, &volume);
        web_master_volume_changed(settings_volume_pct_from_cv63(volume));
    }
    web_log_event("CV", "CV %u = %u (%s)", (unsigned)cv, (unsigned)value,
                  service_mode ? "сервис" : "DCC");
    if (cv == 1 || cv == 8 || cv == 17 || cv == 18 || cv == 19 || cv == 21 ||
        cv == 22 || cv == 29) {
        update_decoder_address();
    }
    return ESP_OK;
}

static bool on_dcc_cv_read(uint16_t cv, uint8_t *out_value)
{
    return settings_cv_read(cv, out_value) == ESP_OK;
}

static void clear_functions(void)
{
    for (uint8_t fn = 0; fn < SETTINGS_FUNC_MAP_COUNT; ++fn) {
        /* Mapping-aware: turns off the outputs and stops the sounds each F is
         * configured to drive. */
        web_apply_function(fn, false);
    }
    /* Silence the scheme engine (including the latched prime mover) as well. */
    sound_stop_all();
}

static void on_dcc_reset(void)
{
    if (!web_actuation_ready()) return;
    motor_emergency_stop();
    audio_stop_all();
    sound_stop_all();
    web_emergency_reset();
    if (web_control_rails_begin(NULL)) {
        track_note_dcc_motor_command();
        web_control_rails_end();
    }
    web_log_event("DCC", "сброс декодера (broadcast)");
    ESP_LOGI(TAG, "Decoder reset (broadcast)");
}

static void on_dcc_emergency_stop(void)
{
    /* Safety actions must not depend on the control mutex: a REST handler can
     * hold it across NVS work. They also must not depend on the active source:
     * a layout emergency stop applies to a web-driven locomotive as well. */
    if (!web_actuation_ready()) return;
    motor_emergency_stop();
    sound_request_stop();
    audio_stop_all();
    web_emergency_reset();
    if (web_control_rails_begin(NULL)) {
        track_note_dcc_motor_command();
        web_control_rails_end();
    }
}

static void on_dcc_hard_reset(void)
{
    if (!web_actuation_ready()) {
        return;
    }
    /* The safety half of an NMRA hard reset is source-independent: a broadcast
     * reset must stop a web-driven locomotive too. Only the CV writes below
     * change decoder configuration and stay gated to the rails source. */
    motor_emergency_stop();
    clear_functions();
    audio_stop_all();
    web_emergency_reset();
    web_log_event("DCC", "аппаратный сброс (broadcast)");
    ESP_LOGI(TAG, "Hard reset (broadcast)");

    if (web_control_rails_begin(NULL)) {
        if (settings_cv_hard_reset() == ESP_OK) {
            update_decoder_address();
        }
        track_note_dcc_motor_command();
        web_control_rails_end();
    }
}

static bool dcc_packet_timed_out(int64_t now)
{
    /* Lock-free source check: a REST handler holding the control mutex across
     * NVS work must not look like "web mode" and clear the DCC-timeout inhibit. */
    if (!web_control_source_is_rails()) {
        return false;
    }
    int64_t last = dcc_last_packet_us();
    if (track_is_dc_mode()) {
        /* Plain DC on the rails is an analog power source only when CV29 bit 2
         * permits it. Otherwise it is a DCC failure (hung station, braking
         * section): nobody drives the motor, so the packet time-out must stop
         * it. A bench supply that never carried DCC is not a failure. */
        uint8_t cv29 = 0;
        bool permitted = settings_cv_read(29, &cv29) == ESP_OK && (cv29 & 0x04U) != 0U;
        if (permitted || last == 0) {
            return false;
        }
    }
    uint8_t cv11 = 0;
    (void)settings_cv_read(11, &cv11);
    /* NMRA packet time-out: 0 disables it, otherwise 0.5 s per CV11 unit
     * (max 255 -> ~127 s, above the required 20 s minimum). */
    return cv11 != 0U && now - last > (int64_t)cv11 * 500000LL;
}

static void persistence_task(void *arg)
{
    (void)arg;
    bool wdt = esp_task_wdt_add(NULL) == ESP_OK;
    if (!wdt) {
        ESP_LOGD(TAG, "Persistence worker not subscribed to TWDT");
    }
    /* Maintenance/provisioning blocks storage for seconds or minutes. Report
     * the first deferral (and the recovery), not one warning per 2 s tick. */
    esp_err_t last_flush_err = ESP_OK;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(PERSISTENCE_PERIOD_MS));
        if (wdt) (void)esp_task_wdt_reset();
        portENTER_CRITICAL(&s_safety_mux);
        bool cleanup = s_function_cleanup_requested;
        s_function_cleanup_requested = false;
        bool stalled = s_motor_stall_latched;
        portEXIT_CRITICAL(&s_safety_mux);
        if (cleanup && (stalled || dcc_packet_timed_out(esp_timer_get_time()))) {
            clear_functions();
        }
        esp_err_t err = settings_pending_flush();
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            if (err != last_flush_err) {
                ESP_LOGW(TAG, "Settings flush deferred: %s", esp_err_to_name(err));
                last_flush_err = err;
            }
        } else if (last_flush_err != ESP_OK) {
            ESP_LOGI(TAG, "Settings flush resumed");
            last_flush_err = ESP_OK;
        }
    }
}

static void safety_step(bool *timeout_active)
{
    /* Calibration owns PWM separately from motor_tick. Its drive lease must
     * expire even if the ordinary motor heartbeat is still healthy. */
    motor_bemf_cal_watchdog();
    int64_t now = esp_timer_get_time();
    int64_t tick = motor_last_tick_us();
    if (!s_motor_stall_latched && (tick == 0 || now - tick > 200000LL)) {
        portENTER_CRITICAL(&s_safety_mux);
        s_motor_stall_latched = true;
        s_function_cleanup_requested = true;
        portEXIT_CRITICAL(&s_safety_mux);
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
        sound_request_stop();
        dcc_set_control_enabled(false);
        ESP_LOGE(TAG, "Motor task stalled: output inhibited until restart");
    }
    bool timed_out = dcc_packet_timed_out(now);
    if (timed_out != *timeout_active) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_DCC_TIMEOUT, timed_out);
        if (timed_out) {
            sound_request_stop();
            portENTER_CRITICAL(&s_safety_mux);
            s_function_cleanup_requested = true;
            portEXIT_CRITICAL(&s_safety_mux);
            ESP_LOGW(TAG, "CV11 packet timeout: output inhibited");
        }
    }
    *timeout_active = timed_out;
}

static esp_err_t seed_builtin_graph(uint32_t *revision, bool *seeded)
{
    size_t seed_length = 0;
    const char *seed = default_scheme_blob(&seed_length);
    if (revision) { *revision = 0; }
    if (seeded) { *seeded = false; }
    if (seed == NULL || seed_length == 0) { return ESP_ERR_INVALID_ARG; }
    return sg_store_seed_default(SG_DEFAULT_PROJECT_ID, seed, seed_length,
                                 revision, seeded);
}

/* Read a committed revision and hand it to the runtime. Returns an error on the
 * first failing stage; json/graph are released on every path. */
static esp_err_t install_graph_from_store(const char *id, uint32_t revision,
                                          sg_diagnostic_t *diagnostic)
{
    char *json = NULL;
    size_t length = 0;
    uint32_t actual = 0;
    sg_graph_t *graph = malloc(sizeof(*graph));
    if (graph == NULL) { return ESP_ERR_NO_MEM; }
    esp_err_t err = sg_store_read(id, revision, &json, &length, &actual);
    if (err == ESP_OK) { err = sg_parse(json, length, graph, diagnostic); }
    if (err == ESP_OK) { err = sg_assets_validate(graph, diagnostic); }
    if (err == ESP_OK) { err = sound_graph_install(graph, id, actual); }
    free(json);
    free(graph);
    return err;
}

/* Seed and install the built-in project after the selected graph failed.
 * sg_store_seed_default() refuses to replace an existing graph selection, so
 * clear the broken selection first; the legacy marker only unlocks seeding and
 * never restores legacy slot audio. Exactly one attempt is made. */
static esp_err_t restore_builtin_graph(char *id, size_t capacity, uint32_t *revision,
                                       sg_diagnostic_t *diagnostic)
{
    if (!storage_is_mounted()) { return ESP_ERR_INVALID_STATE; }
    esp_err_t err = sg_store_select_legacy();
    if (err != ESP_OK) { return err; }
    uint32_t seed_revision = 0;
    bool seeded = false;
    err = seed_builtin_graph(&seed_revision, &seeded);
    if (err != ESP_OK) { return err; }
    err = install_graph_from_store(SG_DEFAULT_PROJECT_ID, seed_revision, diagnostic);
    if (err != ESP_OK) { return err; }
    snprintf(id, capacity, "%s", SG_DEFAULT_PROJECT_ID);
    *revision = seed_revision;
    return ESP_OK;
}

static void restore_sound_graph(void)
{
    if (!storage_is_mounted()) { return; }
    char id[SG_ID_CAP] = { 0 };
    uint32_t revision = 0;
    bool selected = false;
    esp_err_t err = sg_store_selection(id, sizeof(id), &revision, &selected);
    if (err != ESP_OK) {
        /* Unreadable selection record: try the factory project once. */
        sg_diagnostic_t diagnostic = { 0 };
        esp_err_t selection_err = err;
        err = restore_builtin_graph(id, sizeof(id), &revision, &diagnostic);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "Sound selection unavailable (%s); built-in project installed",
                     esp_err_to_name(selection_err));
        } else {
            sound_graph_fail_closed();
            ESP_LOGW(TAG, "Sound selection failed (%s) and built-in restore failed: %s (%s)",
                     esp_err_to_name(selection_err), esp_err_to_name(err),
                     diagnostic.message);
        }
        return;
    }
    if (!selected) {
        /* No graph selected: the built-in ChME3 project is the factory scheme.
         * A project saved earlier wins (even if the selection record was lost),
         * so user edits are never replaced by the built-in copy. */
        uint32_t seed_revision = 0;
        bool seeded = false;
        esp_err_t seed_err = seed_builtin_graph(&seed_revision, &seeded);
        if (seed_err == ESP_OK) {
            snprintf(id, sizeof(id), "%s", SG_DEFAULT_PROJECT_ID);
            revision = seed_revision;
            selected = true;
            ESP_LOGI(TAG, "Built-in sound scheme %s (revision %lu)",
                     seeded ? "installed" : "restored", (unsigned long)revision);
        } else {
            ESP_LOGW(TAG, "Built-in sound scheme seed failed: %s", esp_err_to_name(seed_err));
        }
    }
    if (!selected) { return; }
    sg_diagnostic_t diagnostic = { 0 };
    err = install_graph_from_store(id, revision, &diagnostic);
    if (err != ESP_OK) {
        if (strcmp(id, SG_DEFAULT_PROJECT_ID) == 0 || !storage_is_mounted()) {
            /* A selected graph is not permission to resurrect legacy F-slot
             * audio. Keep routing ownership but remain silent. */
            sound_graph_fail_closed();
            ESP_LOGW(TAG, "Sound graph unavailable: %s (%s)",
                     esp_err_to_name(err), diagnostic.message);
            return;
        }
        ESP_LOGW(TAG, "Selected sound graph unavailable: %s (%s); restoring built-in project",
                 esp_err_to_name(err), diagnostic.message);
        sg_diagnostic_t fallback_diagnostic = { 0 };
        esp_err_t fallback_err = restore_builtin_graph(id, sizeof(id), &revision,
                                                       &fallback_diagnostic);
        if (fallback_err == ESP_OK) {
            ESP_LOGW(TAG, "Selected sound graph replaced by the built-in project (revision %lu)",
                     (unsigned long)revision);
        } else {
            sound_graph_fail_closed();
            ESP_LOGW(TAG, "Built-in restore failed: %s (%s)",
                     esp_err_to_name(fallback_err), fallback_diagnostic.message);
        }
    }
}

static void safety_task(void *arg)
{
    (void)arg;
    bool timeout_active = false;
    esp_err_t ready = esp_task_wdt_add(NULL);
    int64_t deadline = esp_timer_get_time() + 2000000LL;
    if (ready == ESP_OK) {
        while (motor_last_tick_us() == 0 && esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(SAFETY_PERIOD_MS));
            (void)esp_task_wdt_reset();
        }
        int64_t tick = motor_last_tick_us();
        if (tick == 0 || esp_timer_get_time() - tick > 200000LL) {
            ready = ESP_ERR_TIMEOUT;
        }
    }
    if (ready != ESP_OK) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
    }
    /* Queue remains allocated for the boot lifetime: a late worker may publish
     * after the main task's readiness deadline without touching freed memory. */
    (void)xQueueSend(s_safety_ready, &ready, 0);
    if (ready != ESP_OK) {
        (void)esp_task_wdt_delete(NULL);
        vTaskDelete(NULL);
        return;
    }

    static uint32_t iters;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(SAFETY_PERIOD_MS));
        (void)esp_task_wdt_reset();
        safety_step(&timeout_active);
        (void)web_control_deadman_tick();
        if (++iters == 600U) {
            ESP_LOGI(TAG, "safety stack high-water: %u bytes",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
    }
}

static esp_err_t safety_start(void)
{
    s_safety_ready = xQueueCreate(1, sizeof(esp_err_t));
    if (s_safety_ready == NULL ||
        xTaskCreate(safety_task, "safety", SAFETY_TASK_STACK, NULL,
                    SAFETY_TASK_PRIO, NULL) != pdPASS) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t ready = ESP_ERR_TIMEOUT;
    if (xQueueReceive(s_safety_ready, &ready, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ready = ESP_ERR_TIMEOUT;
    }
    if (ready != ESP_OK) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
    }
    return ready;
}

static void ensure_audio_dir(void)
{
    mkdir("/userdata/audio", 0755);
}

/* Rebuild the track list from storage (moved to the track component so it can
 * be unit-tested); this wrapper maps the result onto the web journal. */
static void recover_tracks_from_storage(void)
{
    track_recover_result_t r;
    track_recover_from_storage("/userdata/audio", "/userdata", &r);
    if (r.error != ESP_OK) {
        ESP_LOGW(TAG, "Track recovery incomplete: %s (retry=%u)",
                 esp_err_to_name(r.error), r.retry_pending ? 1U : 0U);
    }
    if (r.had_nvs) {
        ESP_LOGI(TAG, "track list present in NVS (%u slots)", (unsigned)r.count);
    } else if (r.from_manifest) {
        web_log_event("Звуки", "метаданные восстановлены из манифеста (%u слотов)",
                      (unsigned)r.count);
    } else if (r.files_found == 0) {
        web_log_event("Звуки", "список в NVS пуст, .wav файлы на хранилище не найдены");
    } else if (r.rebuilt) {
        ESP_LOGW(TAG, "Track list rebuilt from storage: %u file(s)", (unsigned)r.count);
    } else {
        ESP_LOGW(TAG, "Track rebuild: %u file(s), none bindable", (unsigned)r.files_found);
    }
}

/* Drive every actuator pin to its inactive level before anything else
 * (logging, NVS, provisioning). Only the board's load pins are touched:
 * flash/PSRAM, USB, UART and the external NOR are never driven. */
static esp_err_t board_boot_safe(void)
{
    motor_boot_safe();
    esp_err_t err = auxio_boot_safe();
    if (err != ESP_OK) return err;
    err = audio_boot_safe();
    if (err != ESP_OK) return err;
    gpio_config_t ack = {
        .pin_bit_mask = 1ULL << PIN_ACK_LOAD,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&ack);
    if (err == ESP_OK) err = gpio_set_level((gpio_num_t)PIN_ACK_LOAD, 0);
    return err;
}

void app_main(void)
{
    /* First firmware action: every actuator to its inactive level. */
    esp_err_t boot_safe_err = board_boot_safe();

    int reset_reason = esp_reset_reason();
    s_brownout_latched = reset_reason == ESP_RST_BROWNOUT;
    ESP_LOGI(TAG, "Soft Decoder V3 boot (reset=%d%s)", reset_reason,
             s_brownout_latched ? " BROWNOUT" : "");
    if (boot_safe_err != ESP_OK) {
        ESP_LOGW(TAG, "board boot-safe failed: %s", esp_err_to_name(boot_safe_err));
    }
    if (s_brownout_latched) {
        /* A brownout may have interrupted a moving locomotive. Do not resume
         * the last duty: inhibit motion until a clean stop or power cycle. */
        ESP_LOGE(TAG, "BROWNOUT reset: motion latched off until a clean stop/power cycle");
    }
    /* Validate after the outputs are safe: a bad map must inhibit motion,
     * not abort the boot with floating pins. */
    s_pins_ok = pinmap_validate() == ESP_OK;
    if (!s_pins_ok) {
        ESP_LOGE(TAG, "Pin map validation failed: motion inhibited");
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
    }
    s_layout_ok = platform_layout_ok();
    if (!s_layout_ok) {
        ESP_LOGE(TAG, "OTA platform mismatch: motion inhibited, OTA will not be confirmed; USB update required");
    }
    ESP_ERROR_CHECK(storage_init());
    /* Storage is optional: without the external W25Q128 (or if its LittleFS
     * fails to mount) the decoder must keep running with sound disabled, so a
     * mount failure is logged and not treated as fatal. */
    esp_err_t storage_err = storage_mount();
    if (storage_err != ESP_OK) {
        ESP_LOGW(TAG, "Storage unavailable (%s): sound features disabled",
                 esp_err_to_name(storage_err));
    }
    ESP_LOGI(TAG, "Storage: %s", storage_get_backend() == STORAGE_BACKEND_EXTERNAL_NOR
                                    ? "external NOR" : "none");

    ESP_ERROR_CHECK(settings_init());

    /* Serial provisioning: if the host sends "PROV" on UART0 during the boot
     * window, erase the external NOR, receive the sound files and restart. */
    if (provision_try()) {
        ESP_LOGI(TAG, "Provisioning handled, restarting...");
    }

    ensure_audio_dir();

    /* Finish/roll back an interrupted sound-pack import before
     * restore_sound_graph() reads the selection record. */
    if (web_storage_recovery() == ESP_FAIL) {
        ESP_LOGW(TAG, "Sound pack recovery incomplete; previous library kept for next boot");
    }

    ESP_ERROR_CHECK(motor_init());
    /* motor_init() starts with a clean inhibit mask: apply both again. */
    if (!s_layout_ok || !s_pins_ok) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
    }
    if (s_brownout_latched) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
    }
    {
        esp_err_t err = audio_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Audio init failed: %s", esp_err_to_name(err));
        }
    }

    /* Sound scheme engine: needs audio + storage + settings; must run before
     * the DCC callbacks can apply a function key. */
    {
        esp_err_t err = sound_init();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Sound init failed: %s", esp_err_to_name(err));
            sound_graph_fail_closed();
        } else {
            restore_sound_graph();
        }
    }

    ESP_ERROR_CHECK(dcc_init());

    /* Restore manifest metadata BEFORE web_init(): web_init() caches the
     * categories and the function map in RAM, so recovering afterwards would
     * leave the defaults active for the whole session. web_log_event() is a
     * no-op before web_init(), so recovery messages are not journaled. */
    recover_tracks_from_storage();

    {
        esp_err_t err = web_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Control consumers not ready: %s", esp_err_to_name(err));
            (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
            return;
        }
    }

    (void)web_control_set_clean_stop_cb(brownout_clear_on_clean_stop);

    if (s_brownout_latched) {
        web_log_event("Power", "brownout: motion latched until stop/power cycle");
    }

    {
        esp_err_t err = track_init();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Track init failed: %s", esp_err_to_name(err));
            (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
            return;
        }
    }

    if (xTaskCreate(persistence_task, "settings", PERSISTENCE_TASK_STACK, NULL,
                    PERSISTENCE_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Persistence worker create failed");
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
        return;
    }

    esp_err_t safety_err = safety_start();
    if (safety_err != ESP_OK) {
        ESP_LOGE(TAG, "Safety not ready: %s; motion and OTA confirmation denied",
                 esp_err_to_name(safety_err));
        return;
    }
    dcc_register_speed_cb(on_dcc_speed);
    dcc_register_function_cb(on_dcc_function);
    dcc_register_cv_write_cb(on_dcc_cv_write);
    dcc_register_cv_read_cb(on_dcc_cv_read);
    dcc_register_reset_cb(on_dcc_reset);
    dcc_register_emergency_stop_cb(on_dcc_emergency_stop);
    dcc_register_hard_reset_cb(on_dcc_hard_reset);
    update_decoder_address();
    esp_err_t ready_err = web_set_actuation_ready(true);
    if (ready_err != ESP_OK) {
        (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true);
        ESP_LOGE(TAG, "Control admission failed: %s", esp_err_to_name(ready_err));
        return;
    }
    dcc_set_control_enabled(true);
    provision_listener_start();

    /* OTA rollback guard: after esp_ota_set_boot_partition() the new image boots
     * as PENDING_VERIFY. Confirm it once every peripheral came up so the
     * bootloader keeps it; if this firmware crashes before this point (or the
     * watchdog reboots it), the previous image is restored automatically. On a
     * plain USB flash the state is not PENDING_VERIFY and the call is a no-op. */
    {
        if (!s_layout_ok) {
            ESP_LOGE(TAG, "OTA not confirmed: platform layout mismatch (USB update required)");
            web_log_event("OTA", "layout mismatch: USB update required");
        } else {
            esp_err_t ota_err = esp_ota_mark_app_valid_cancel_rollback();
            if (ota_err == ESP_OK) {
                ESP_LOGI(TAG, "OTA image confirmed");
            } else if (ota_err != ESP_ERR_OTA_ROLLBACK_INVALID_STATE) {
                ESP_LOGW(TAG, "OTA confirm failed: %s", esp_err_to_name(ota_err));
            }
        }
    }

    ESP_LOGI(TAG, "Boot complete");
}
