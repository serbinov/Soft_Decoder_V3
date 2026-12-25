#include <unity.h>
#include <setjmp.h>
#include <sys/stat.h>
#include "esp_ota_ops.h"

/* Host SDK header omissions have been reported to the shared-stub owner. */
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void);
#ifndef ESP_ERR_OTA_ROLLBACK_INVALID_STATE
#define ESP_ERR_OTA_ROLLBACK_INVALID_STATE 0x1506
#endif

/* No host filesystem or hardware operations are allowed in the boot suite. */
static int no_files_mkdir(const char *path, int mode)
{
    (void)path;
    (void)mode;
    return 0;
}

/* The host stub always reports a cold boot. Route the boot-reason check through
 * this hook so the brownout latch policy can be exercised. */
#ifndef ESP_RST_BROWNOUT
#define ESP_RST_BROWNOUT 3
#endif
static int g_reset_reason;
static int test_reset_reason(void) { return g_reset_reason; }

/* ESP_ERROR_CHECK aborts the real boot. Allow a test to arm a jump so a fatal
 * init failure can be observed without killing the host runner; unarmed calls
 * keep the production abort. */
static jmp_buf g_error_check_exit;
static int g_error_check_armed;
static esp_err_t g_error_check_err;
static void test_error_check(esp_err_t err)
{
    if (err == ESP_OK) { return; }
    if (g_error_check_armed) {
        g_error_check_err = err;
        longjmp(g_error_check_exit, 1);
    }
    fprintf(stderr, "ESP_ERROR_CHECK failed: %d at app_main.c\n", (int)err);
    abort();
}
#undef ESP_ERROR_CHECK
#define ESP_ERROR_CHECK(x) test_error_check(x)
#define esp_reset_reason test_reset_reason
#define mkdir no_files_mkdir
#include "../../main/app_main.c"
#undef mkdir
#undef esp_reset_reason
#undef ESP_ERROR_CHECK
#define ESP_ERROR_CHECK(x) \
    do { esp_err_t __ec = (x); if (__ec != ESP_OK) { \
        fprintf(stderr, "ESP_ERROR_CHECK failed: %d at %s:%d\n", (int)__ec, __FILE__, __LINE__); \
        abort(); } } while (0)
#define esp_ota_mark_app_valid_cancel_rollback sdk_mark_app_valid_cancel_rollback
#define vTaskDelay sdk_task_delay
#include "../../test_libs/teststubs/stubs.c"
#undef esp_ota_mark_app_valid_cancel_rollback
#undef vTaskDelay

static esp_err_t g_web_err, g_track_err, g_ready_err, g_motor_err, g_cv_err;
static esp_err_t g_hard_reset_err, g_safety_ack;
static bool g_send_ack, g_rails, g_dc, g_enabled, g_admitted;
static bool g_boot_mode, g_bound_worker;
/* Simulates an HTTP handler holding the control mutex across NVS work. The
 * lock-free source check must still report rails mode. */
static bool g_control_lock_held;
static int g_worker_delays;
static jmp_buf g_worker_exit;
static int g_lease_depth, g_lease_ends, g_motor_calls, g_notes, g_motion;
static int g_functions, g_sound_stops, g_sound_requests, g_reload, g_deferred, g_flush, g_volume;
static int g_emergency_resets;
static uint8_t g_last_fn;
static bool g_last_fn_state;
static int g_graph_faults, g_graph_installs;
static unsigned g_cal_watchdog_calls;
static bool g_bound_safety;
static unsigned g_safety_delays;
static jmp_buf g_safety_exit;
static bool g_graph_selected;
static bool g_selection_is_graph;
static char g_install_id[SG_ID_CAP];
static uint32_t g_install_revision;
static int g_seed_calls, g_legacy_select_calls;
static esp_err_t g_seed_err;
static bool g_storage_mounted;
static bool g_graph_reading_default;
static esp_err_t g_selection_err, g_graph_read_err, g_graph_parse_err, g_graph_assets_err;
static esp_err_t g_sound_init_err;
static int g_listener, g_confirm, g_hard_reset_calls;
static uint32_t g_mask;
static int64_t g_tick, g_packet;
static uint8_t g_cv[SETTINGS_CV_COUNT + 1];
static dcc_speed_cb_t g_speed_cb;
static dcc_function_cb_t g_function_cb;
static dcc_cv_write_cb_t g_write_cb;
static dcc_cv_read_cb_t g_read_cb;
static dcc_reset_cb_t g_reset_cb, g_estop_cb, g_hard_cb;
static bool g_cal_active;

/* Boot-stage fault injection. Defaults keep every existing test on the happy
 * path; each boot test flips exactly one knob. */
static esp_err_t g_pinmap_err, g_storage_mount_err, g_audio_init_err, g_auxio_boot_err;
static esp_err_t g_storage_init_err, g_settings_init_err, g_motor_init_err, g_dcc_init_err;
static esp_err_t g_web_recovery_err, g_ota_confirm_err, g_graph_force_read_err;
static int g_storage_init_calls, g_settings_init_calls, g_motor_init_calls, g_dcc_init_calls;
static bool g_provision_handled;
static esp_err_t g_flush_err;
static int g_flush_fail_remaining;
static int g_worker_iterations, g_safety_iterations;
static bool g_allow_unleased;
static const char *g_selection_id;
static track_recover_result_t g_track_recover;
static int g_web_logs;

esp_err_t pinmap_validate(void) { return g_pinmap_err; }
void motor_boot_safe(void) { g_mask = MOTOR_INHIBIT_CONTROL; }
/* The real motor_init() resets every inhibit reason to CONTROL. */
static bool g_motor_init_resets_mask;
esp_err_t motor_init(void)
{
    ++g_motor_init_calls;
    if (g_motor_init_resets_mask) { g_mask = MOTOR_INHIBIT_CONTROL; }
    return g_motor_init_err;
}
esp_err_t storage_init(void) { ++g_storage_init_calls; return g_storage_init_err; }
esp_err_t storage_mount(void) { return g_storage_mount_err; }
storage_backend_t storage_get_backend(void) { return STORAGE_BACKEND_NONE; }
bool storage_is_mounted(void) { return g_storage_mounted; }
void motor_bemf_cal_watchdog(void) { ++g_cal_watchdog_calls; }
bool motor_bemf_cal_active(void) { return g_cal_active; }
bool motor_estop_latched(void) { return (g_mask & MOTOR_INHIBIT_ESTOP) != 0; }
static bool g_speed_broadcast;
bool dcc_speed_is_broadcast(void) { return g_speed_broadcast; }
bool motor_is_inhibited(void) { return (g_mask & MOTOR_INHIBIT_CONTROL) != 0; }
esp_err_t settings_init(void) { ++g_settings_init_calls; return g_settings_init_err; }
esp_err_t audio_init(void) { return g_audio_init_err; }
esp_err_t auxio_boot_safe(void) { return g_auxio_boot_err; }
esp_err_t audio_boot_safe(void) { return ESP_OK; }
esp_err_t sound_init(void) { return g_sound_init_err; }
esp_err_t sg_store_selection(char *id, size_t capacity, uint32_t *revision, bool *selected)
{
    snprintf(id, capacity, "%s", g_selection_id);
    *revision = 2;
    *selected = g_graph_selected;
    /* A corrupt record still belongs to graph mode, which seed_default refuses
     * to overwrite until the caller clears the selection. */
    g_selection_is_graph = g_graph_selected || g_selection_err != ESP_OK;
    return g_selection_err;
}
const char *default_scheme_blob(size_t *length)
{
    if (length) { *length = 2; }
    return "{}";
}
esp_err_t sg_store_seed_default(const char *id, const char *json, size_t length,
                                uint32_t *revision, bool *seeded)
{
    (void)id;
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, id);
    TEST_ASSERT_EQUAL_UINT(2, length);
    TEST_ASSERT_EQUAL_MEMORY("{}", json, 2);
    ++g_seed_calls;
    if (revision) { *revision = 0; }
    if (seeded) { *seeded = false; }
    /* Mirrors the store: a selected graph is never replaced. */
    if (g_selection_is_graph) { return ESP_ERR_INVALID_STATE; }
    if (g_seed_err != ESP_OK) { return g_seed_err; }
    if (revision) { *revision = 7; }
    if (seeded) { *seeded = true; }
    g_selection_is_graph = true;
    return ESP_OK;
}
esp_err_t sg_store_select_legacy(void)
{
    ++g_legacy_select_calls;
    g_selection_is_graph = false;
    return ESP_OK;
}
esp_err_t sg_store_read(const char *id, uint32_t revision, char **out, size_t *length, uint32_t *actual)
{
    if (g_graph_force_read_err != ESP_OK) { return g_graph_force_read_err; }
    /* Per-attempt failures: the selected project can break while the built-in
     * fallback loaded afterwards still succeeds. */
    g_graph_reading_default = strcmp(id, SG_DEFAULT_PROJECT_ID) == 0;
    if (!g_graph_reading_default && g_graph_read_err != ESP_OK) { return g_graph_read_err; }
    *out = malloc(3);
    memcpy(*out, "{}", 3);
    *length = 2;
    *actual = revision;
    return ESP_OK;
}
esp_err_t sg_parse(const char *json, size_t length, sg_graph_t *out, sg_diagnostic_t *diag)
{
    (void)json; (void)length; (void)diag;
    memset(out, 0, sizeof(*out));
    return g_graph_reading_default ? ESP_OK : g_graph_parse_err;
}
esp_err_t sg_assets_validate(const sg_graph_t *graph, sg_diagnostic_t *diag)
{
    (void)graph; (void)diag;
    return g_graph_reading_default ? ESP_OK : g_graph_assets_err;
}
esp_err_t sound_graph_install(const sg_graph_t *graph, const char *id, uint32_t revision)
{
    (void)graph;
    snprintf(g_install_id, sizeof(g_install_id), "%s", id);
    g_install_revision = revision;
    ++g_graph_installs;
    return ESP_OK;
}
void sound_graph_fail_closed(void) { ++g_graph_faults; }
esp_err_t dcc_init(void) { g_enabled = false; ++g_dcc_init_calls; return g_dcc_init_err; }
bool provision_try(void) { return g_provision_handled; }
void provision_listener_start(void) { ++g_listener; }
void track_recover_from_storage(const char *audio, const char *root,
                                track_recover_result_t *out)
{
    TEST_ASSERT_EQUAL_STRING("/userdata/audio", audio);
    TEST_ASSERT_EQUAL_STRING("/userdata", root);
    *out = g_track_recover;
}
esp_err_t web_init(void) { g_boot_mode = true; return g_web_err; }
esp_err_t web_storage_recovery(void) { return g_web_recovery_err; }
esp_err_t track_init(void) { return g_track_err; }
esp_err_t web_set_actuation_ready(bool ready)
{
    TEST_ASSERT_TRUE(ready);
    TEST_ASSERT_NOT_NULL(g_speed_cb);
    TEST_ASSERT_NOT_NULL(g_estop_cb);
    TEST_ASSERT_NOT_NULL(g_hard_cb);
    TEST_ASSERT_EQUAL_INT(2, mock_task_create_calls);
    if (g_ready_err == ESP_OK) {
        g_admitted = true;
        g_mask &= ~MOTOR_INHIBIT_CONTROL;
    }
    return g_ready_err;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    ++g_confirm;
    return g_ota_confirm_err;
}
bool track_is_dc_mode(void) { return g_dc; }
bool web_control_is_rails(void)
{
    return g_rails && (!g_boot_mode || g_admitted) && !g_control_lock_held;
}
bool web_control_source_is_rails(void) { return g_rails && (!g_boot_mode || g_admitted); }
bool web_actuation_ready(void) { return !g_boot_mode || g_admitted; }
bool web_control_rails_begin(uint32_t *generation)
{
    (void)generation;
    if (!web_control_is_rails()) { return false; }
    ++g_lease_depth;
    return true;
}
void web_control_rails_end(void)
{
    TEST_ASSERT_EQUAL_INT(1, g_lease_depth);
    --g_lease_depth;
    ++g_lease_ends;
}
static void (*g_clean_stop_cb)(void);
void web_control_set_clean_stop_cb(void (*cb)(void)) { g_clean_stop_cb = cb; }
void web_control_notify_clean_stop(void) { if (g_clean_stop_cb != NULL) g_clean_stop_cb(); }
bool web_control_deadman_tick(void) { return false; }
esp_err_t motor_set_speed(uint8_t speed, bool forward)
{
    (void)speed;
    (void)forward;
    TEST_ASSERT_TRUE(g_lease_depth == 1 || g_allow_unleased);
    ++g_motor_calls;
    return g_motor_err;
}
void motor_emergency_stop(void)
{
    /* The DCC emergency callback stops motion before taking the source lease. */
    ++g_motor_calls;
}
void track_note_dcc_motor_command(void)
{
    TEST_ASSERT_EQUAL_INT(1, g_lease_depth);
    ++g_notes;
}
void web_motion_changed(uint8_t speed, bool forward)
{
    (void)speed;
    (void)forward;
    TEST_ASSERT_TRUE(g_lease_depth == 1 || g_allow_unleased);
    ++g_motion;
}
void web_apply_function(uint8_t fn, bool state)
{
    g_last_fn = fn;
    g_last_fn_state = state;
    ++g_functions;
}
void web_emergency_reset(void) { ++g_emergency_resets; }
void sound_stop_all(void) { ++g_sound_stops; }
void audio_stop_all(void) { }
void sound_set_volumes(uint8_t engine, uint8_t effects) { (void)engine; (void)effects; }
void sound_request_stop(void) { ++g_sound_requests; }
void web_log_event(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
    ++g_web_logs;
}
esp_err_t motor_set_inhibit_reason(motor_inhibit_reason_t reason, bool inhibited)
{
    if (inhibited) { g_mask |= reason; } else { g_mask &= ~reason; }
    return ESP_OK;
}
int64_t motor_last_tick_us(void) { return g_tick; }
int64_t dcc_last_packet_us(void) { return g_packet; }
void dcc_set_control_enabled(bool enabled) { g_enabled = enabled; }
void dcc_reload_config(void) { ++g_reload; }
void dcc_register_speed_cb(dcc_speed_cb_t cb) { g_speed_cb = cb; }
void dcc_register_function_cb(dcc_function_cb_t cb) { g_function_cb = cb; }
void dcc_register_cv_write_cb(dcc_cv_write_cb_t cb) { g_write_cb = cb; }
void dcc_register_cv_read_cb(dcc_cv_read_cb_t cb) { g_read_cb = cb; }
void dcc_register_reset_cb(dcc_reset_cb_t cb) { g_reset_cb = cb; }
void dcc_register_emergency_stop_cb(void (*cb)(void)) { g_estop_cb = cb; }
void dcc_register_hard_reset_cb(void (*cb)(void)) { g_hard_cb = cb; }
esp_err_t settings_cv_read(uint16_t cv, uint8_t *out)
{
    if (cv == 0 || cv > SETTINGS_CV_COUNT || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = g_cv[cv];
    return ESP_OK;
}
esp_err_t settings_cv_write(uint16_t cv, uint8_t value)
{
    if (g_cv_err != ESP_OK) { return g_cv_err; }
    if (cv == 8 && value == 8) { g_cv[63] = 128; }
    else { g_cv[cv] = value; }
    return ESP_OK;
}
void settings_cv_commit_deferred(void) { ++g_deferred; }
esp_err_t settings_pending_flush(void)
{
    ++g_flush;
    if (g_flush_fail_remaining > 0) {
        --g_flush_fail_remaining;
        return g_flush_err;
    }
    return ESP_OK;
}
esp_err_t settings_cv_hard_reset(void)
{
    ++g_hard_reset_calls;
    if (g_hard_reset_err != ESP_OK) { return g_hard_reset_err; }
    g_cv[19] = 0;
    g_cv[29] = 2;
    g_cv[31] = g_cv[32] = 0;
    return ESP_OK;
}
void web_master_volume_changed(uint8_t volume) { g_volume = volume; }
uint8_t settings_volume_pct_from_cv63(uint8_t cv63)
{
    return (uint8_t)(((uint16_t)cv63 * 100U + 127U) / 255U);
}

void vTaskDelay(TickType_t ticks)
{
    if (g_bound_safety) {
        TEST_ASSERT_EQUAL_UINT32(pdMS_TO_TICKS(10), ticks);
        if (++g_safety_delays > (unsigned)g_safety_iterations) { longjmp(g_safety_exit, 1); }
    }
    if (g_bound_worker) {
        TEST_ASSERT_EQUAL_UINT32(pdMS_TO_TICKS(100), ticks);
        if (++g_worker_delays > g_worker_iterations) { longjmp(g_worker_exit, 1); }
    }
    sdk_task_delay(ticks);
    if (g_bound_safety) { g_tick = esp_timer_get_time(); }
}

static void startup_hook(void (*task)(void *), void *param)
{
    (void)param;
    if (task == safety_task && g_send_ack) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_task_wdt_add(NULL));
        TEST_ASSERT_TRUE(g_tick != 0);
        TEST_ASSERT_TRUE(esp_timer_get_time() - g_tick <= 200000);
        TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(s_safety_ready, &g_safety_ack, 0));
    }
}

void setUp(void)
{
    g_web_err = g_track_err = g_ready_err = g_motor_err = g_cv_err = ESP_OK;
    g_hard_reset_err = g_safety_ack = ESP_OK;
    g_send_ack = g_rails = true;
    g_dc = g_enabled = g_admitted = false;
    g_boot_mode = g_bound_worker = false;
    g_control_lock_held = false;
    g_reset_reason = 0;
    g_worker_delays = 0;
    g_lease_depth = g_lease_ends = g_motor_calls = g_notes = g_motion = 0;
    g_functions = g_sound_stops = g_reload = g_deferred = g_flush = 0;
    g_emergency_resets = 0;
    g_last_fn = 0;
    g_last_fn_state = false;
    g_sound_requests = g_graph_faults = g_graph_installs = 0;
    g_cal_watchdog_calls = 0;
    g_cal_active = false;
    g_bound_safety = false;
    g_safety_delays = 0;
    g_graph_selected = false;
    g_selection_is_graph = false;
    g_storage_mounted = true;
    g_selection_err = g_graph_read_err = g_graph_parse_err = g_graph_assets_err = ESP_OK;
    g_sound_init_err = ESP_OK;
    g_seed_err = ESP_ERR_INVALID_STATE;
    g_seed_calls = g_legacy_select_calls = 0;
    g_graph_reading_default = true;
    g_install_id[0] = 0;
    g_install_revision = 0;
    g_volume = g_listener = g_confirm = g_hard_reset_calls = 0;
    g_mask = MOTOR_INHIBIT_CONTROL;
    g_pinmap_err = g_storage_mount_err = g_audio_init_err = g_auxio_boot_err = ESP_OK;
    g_storage_init_err = g_settings_init_err = g_motor_init_err = g_dcc_init_err = ESP_OK;
    g_web_recovery_err = g_ota_confirm_err = g_graph_force_read_err = ESP_OK;
    g_storage_init_calls = g_settings_init_calls = g_motor_init_calls = g_dcc_init_calls = 0;
    g_provision_handled = false;
    g_flush_err = ESP_OK;
    g_flush_fail_remaining = 0;
    g_worker_iterations = 1;
    g_safety_iterations = 3;
    g_allow_unleased = false;
    g_selection_id = "saved_graph";
    memset(&g_track_recover, 0, sizeof(g_track_recover));
    g_web_logs = 0;
    g_error_check_armed = 0;
    g_error_check_err = ESP_OK;
    mock_timer_now_us = 1000000;
    g_tick = g_packet = mock_timer_now_us;
    memset(g_cv, 0, sizeof(g_cv));
    g_speed_cb = NULL; g_function_cb = NULL; g_write_cb = NULL;
    g_read_cb = NULL; g_reset_cb = g_estop_cb = g_hard_cb = NULL;
    s_motor_stall_latched = s_function_cleanup_requested = false;
    s_brownout_latched = s_brownout_block_logged = false;
    s_layout_ok = true;
    s_pins_ok = true;
    g_motor_init_resets_mask = false;
    s_safety_ready = NULL;
    mock_task_create_ok = 1;
    mock_task_create_fail_after = -1;
    mock_task_create_calls = 0;
    mock_task_create_hook = startup_hook;
    mock_queue_create_fail = mock_queue_send_fail = 0;
    mock_queue_create_fail_after = mock_queue_send_fail_after = -1;
    mock_queue_create_calls = mock_queue_send_calls = 0;
    mock_task_wdt_add_err = mock_task_wdt_reset_calls = 0;
    mock_nvs_reset();
}
void tearDown(void)
{
    TEST_ASSERT_EQUAL_INT(0, g_lease_depth);
    if (s_safety_ready != NULL) { vQueueDelete(s_safety_ready); }
    mock_task_create_hook = NULL;
}

static void assert_boot_denied(void)
{
    TEST_ASSERT_FALSE(g_enabled);
    TEST_ASSERT_FALSE(g_admitted);
    TEST_ASSERT_EQUAL_INT(0, g_confirm);
    TEST_ASSERT_EQUAL_INT(0, g_listener);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    if (g_speed_cb != NULL) { g_speed_cb(60, true); }
    if (g_function_cb != NULL) { g_function_cb(1, true); }
    if (g_reset_cb != NULL) { g_reset_cb(); }
    if (g_estop_cb != NULL) { g_estop_cb(); }
    TEST_ASSERT_EQUAL_INT(0, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(0, g_functions);
}
static void test_boot_required_consumers_fail_closed(void)
{
    g_web_err = ESP_FAIL;
    app_main(); assert_boot_denied();
    TEST_ASSERT_EQUAL_INT(0, mock_task_create_calls);
    g_web_err = ESP_OK; g_track_err = ESP_FAIL;
    app_main(); assert_boot_denied();
    TEST_ASSERT_EQUAL_INT(0, mock_task_create_calls);
}
static void test_boot_persistence_allocation_fails_closed(void)
{
    mock_task_create_fail_after = 0;
    app_main(); assert_boot_denied();
}
static void test_boot_safety_allocation_fails_closed(void)
{
    mock_task_create_fail_after = 1;
    app_main(); assert_boot_denied();
    TEST_ASSERT_NOT_NULL(s_safety_ready);
}
static void test_boot_ready_queue_allocation_fails_closed(void)
{
    mock_queue_create_fail = 1;
    app_main(); assert_boot_denied();
}
static void test_boot_missing_ack_fails_closed_queue_survives(void)
{
    g_send_ack = false;
    app_main(); assert_boot_denied();
    TEST_ASSERT_NOT_NULL(s_safety_ready);
    esp_err_t late = ESP_OK;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueSend(s_safety_ready, &late, 0));
    TEST_ASSERT_EQUAL_INT(0, g_confirm);
}
static void test_boot_error_ack_fails_closed(void)
{
    g_safety_ack = ESP_ERR_TIMEOUT;
    app_main(); assert_boot_denied();
}
static void test_boot_web_admission_fails_closed(void)
{
    g_ready_err = ESP_ERR_TIMEOUT;
    app_main(); assert_boot_denied();
    TEST_ASSERT_NOT_NULL(g_speed_cb);
}
static void test_boot_success_registers_callbacks_before_admission(void)
{
    app_main();
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_EQUAL_UINT32(0, g_mask);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
    TEST_ASSERT_EQUAL_INT(1, g_listener);
    TEST_ASSERT_EQUAL_PTR(on_dcc_speed, g_speed_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_function, g_function_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_cv_write, g_write_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_cv_read, g_read_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_reset, g_reset_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_emergency_stop, g_estop_cb);
    TEST_ASSERT_EQUAL_PTR(on_dcc_hard_reset, g_hard_cb);
}
static void test_safety_start_wdt_registration_failure(void)
{
    mock_task_create_hook = NULL;
    s_safety_ready = xQueueCreate(1, sizeof(esp_err_t));
    mock_task_wdt_add_err = ESP_FAIL;
    safety_task(NULL);
    esp_err_t ready = ESP_OK;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(s_safety_ready, &ready, 0));
    TEST_ASSERT_EQUAL(ESP_FAIL, ready);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
}
static void test_safety_start_zero_and_stale_heartbeat_rejected(void)
{
    s_safety_ready = xQueueCreate(1, sizeof(esp_err_t));
    g_tick = 0;
    safety_task(NULL);
    esp_err_t ready = ESP_OK;
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(s_safety_ready, &ready, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ready);
    TEST_ASSERT_TRUE(mock_task_wdt_reset_calls > 0);
    g_tick = mock_timer_now_us - 300000;
    safety_task(NULL);
    TEST_ASSERT_EQUAL(pdTRUE, xQueueReceive(s_safety_ready, &ready, 0));
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, ready);
}
static void test_safety_step_first_tick_latches_without_storage(void)
{
    bool timeout = false;
    g_tick = 0; g_enabled = true;
    safety_step(&timeout);
    TEST_ASSERT_TRUE(s_motor_stall_latched);
    TEST_ASSERT_TRUE(s_function_cleanup_requested);
    TEST_ASSERT_FALSE(g_enabled);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    TEST_ASSERT_EQUAL_INT(0, g_flush);
    TEST_ASSERT_EQUAL_INT(0, g_deferred);
    TEST_ASSERT_EQUAL_INT(0, g_functions);
    TEST_ASSERT_EQUAL_INT(0, mock_nvs_set_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_nvs_commit_calls);
    g_tick = mock_timer_now_us;
    safety_step(&timeout);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    TEST_ASSERT_FALSE(g_enabled);
}
static void test_safety_step_stale_heartbeat_latches(void)
{
    bool timeout = false;
    g_tick = mock_timer_now_us - 200001;
    safety_step(&timeout);
    TEST_ASSERT_TRUE(s_motor_stall_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
}

static void test_calibration_guard_runs_independently_of_motor_heartbeat(void)
{
    bool timeout = false;
    for (unsigned i = 0; i < 100; ++i) {
        mock_timer_now_us += 10000;
        g_tick = mock_timer_now_us;
        safety_step(&timeout);
    }
    TEST_ASSERT_EQUAL_UINT32(100, g_cal_watchdog_calls);
    TEST_ASSERT_FALSE(s_motor_stall_latched);
    TEST_ASSERT_FALSE(timeout);
    TEST_ASSERT_EQUAL_INT(0, mock_nvs_set_calls);
    TEST_ASSERT_EQUAL_INT(0, mock_nvs_commit_calls);
    g_tick = 0;
    safety_step(&timeout);
    TEST_ASSERT_EQUAL_UINT32(101, g_cal_watchdog_calls);
    TEST_ASSERT_TRUE(s_motor_stall_latched);
}

static void test_actual_safety_task_checks_calibration_every_ten_ms(void)
{
    s_safety_ready = xQueueCreate(1, sizeof(esp_err_t));
    TEST_ASSERT_NOT_NULL(s_safety_ready);
    g_bound_safety = true;
    if (setjmp(g_safety_exit) == 0) {
        safety_task(NULL);
        TEST_FAIL_MESSAGE("Safety loop unexpectedly returned");
    }
    g_bound_safety = false;
    TEST_ASSERT_EQUAL_UINT32(3, g_cal_watchdog_calls);
    TEST_ASSERT_EQUAL_INT(3, mock_task_wdt_reset_calls);
    TEST_ASSERT_EQUAL_INT64(1030000, esp_timer_get_time());
    TEST_ASSERT_FALSE(s_motor_stall_latched);
    TEST_ASSERT_EQUAL_INT(0, mock_nvs_set_calls);
}
static void test_cv11_dcc_timeout_recovery_preserves_other_owners(void)
{
    bool timeout = false;
    g_cv[11] = 1;
    g_packet = mock_timer_now_us - 30000; /* < 0.5 s unit: not yet timed out. */
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    g_packet = mock_timer_now_us - 600000; /* > 0.5 s unit: timed out. */
    g_mask |= MOTOR_INHIBIT_SAFETY;
    safety_step(&timeout);
    TEST_ASSERT_TRUE(timeout);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_DCC_TIMEOUT, g_mask);
    g_packet = mock_timer_now_us;
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    TEST_ASSERT_BITS_LOW(MOTOR_INHIBIT_DCC_TIMEOUT, g_mask);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_CONTROL | MOTOR_INHIBIT_SAFETY, g_mask);
}
static void test_cv11_ignored_in_dc_and_web_modes(void)
{
    bool timeout = false;
    g_cv[11] = 1; g_packet = 0;
    g_dc = true;
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout); /* bench supply, DCC never seen */
    mock_timer_now_us = 5000000;
    g_packet = 1000000;
    g_cv[29] |= 4U;             /* analog operation permitted */
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    g_dc = false; g_rails = false;
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    TEST_ASSERT_BITS_LOW(MOTOR_INHIBIT_DCC_TIMEOUT, g_mask);
}
/* DCC was running, then the station hangs with constant DC on the rails and
 * analog operation is not permitted: the dead-man must still fire. */
static void test_cv11_fires_when_dcc_turns_into_forbidden_dc(void)
{
    bool timeout = false;
    g_cv[11] = 1;
    g_cv[29] = 2;
    g_dc = true;
    mock_timer_now_us = 5000000;
    g_packet = mock_timer_now_us - 400000;
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    g_packet = mock_timer_now_us - 600000;
    safety_step(&timeout);
    TEST_ASSERT_TRUE(timeout);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_DCC_TIMEOUT, g_mask);
    /* Packets are back: the inhibit is released. */
    g_dc = false;
    g_packet = mock_timer_now_us;
    safety_step(&timeout);
    TEST_ASSERT_FALSE(timeout);
    TEST_ASSERT_BITS_LOW(MOTOR_INHIBIT_DCC_TIMEOUT, g_mask);
}
static void test_dcc_timeout_uses_lock_free_source(void)
{
    /* A control-mutex timeout (web_control_is_rails false) must not look like
     * web mode and clear the DCC-timeout inhibit. */
    g_cv[11] = 1;
    g_packet = mock_timer_now_us - 600000;
    g_control_lock_held = true;
    TEST_ASSERT_FALSE(web_control_is_rails());
    TEST_ASSERT_TRUE(dcc_packet_timed_out(mock_timer_now_us));
    g_control_lock_held = false;
    TEST_ASSERT_TRUE(dcc_packet_timed_out(mock_timer_now_us));
}
static void test_callbacks_source_leases_and_accepted_motion_only(void)
{
    on_dcc_speed(30, true);
    TEST_ASSERT_EQUAL_INT(1, g_notes);
    TEST_ASSERT_EQUAL_INT(1, g_motion);
    g_motor_err = ESP_ERR_INVALID_STATE;
    on_dcc_speed(40, false);
    TEST_ASSERT_EQUAL_INT(1, g_notes);
    on_dcc_function(2, true);
    TEST_ASSERT_EQUAL_INT(1, g_functions);
    TEST_ASSERT_EQUAL_INT(1, g_notes);
    on_dcc_emergency_stop();
    TEST_ASSERT_EQUAL_INT(2, g_notes);
    on_dcc_reset();
    TEST_ASSERT_EQUAL_INT(3, g_notes);
    TEST_ASSERT_EQUAL_INT(1, g_functions);
    TEST_ASSERT_EQUAL_INT(1, g_sound_stops);
    TEST_ASSERT_EQUAL_INT(5, g_lease_ends);
    TEST_ASSERT_EQUAL_INT(2, g_emergency_resets);
    g_rails = false;
    on_dcc_speed(50, true); on_dcc_function(1, true);
    on_dcc_reset(); on_dcc_emergency_stop();
    TEST_ASSERT_EQUAL_INT(6, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(3, g_notes);
    TEST_ASSERT_EQUAL_INT(2, g_sound_stops);
    TEST_ASSERT_EQUAL_INT(4, g_emergency_resets);
    g_rails = true; g_dc = true;
    on_dcc_speed(50, true); on_dcc_function(1, true);
    TEST_ASSERT_EQUAL_INT(6, g_motor_calls);
}
/* A command station keeps refreshing the old speed. After the web emergency
 * stop those packets must not move the locomotive until its throttle is at 0. */
static void test_estop_latch_held_until_dcc_throttle_zero(void)
{
    g_mask = MOTOR_INHIBIT_ESTOP;
    on_dcc_speed(40, true);
    on_dcc_speed(40, true);
    TEST_ASSERT_EQUAL_INT(0, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(0, g_motion);
    TEST_ASSERT_EQUAL_INT(1, g_web_logs); /* reported once, not per packet */
    TEST_ASSERT_EQUAL_INT(2, g_notes);
    TEST_ASSERT_TRUE(motor_estop_latched());

    g_speed_broadcast = true;             /* station-wide stop */
    on_dcc_speed(0, true);
    g_speed_broadcast = false;
    TEST_ASSERT_TRUE(motor_estop_latched());
    on_dcc_emergency_stop();
    on_dcc_reset();
    TEST_ASSERT_TRUE(motor_estop_latched());

    g_rails = false;                      /* the page owns control */
    on_dcc_speed(0, true);
    TEST_ASSERT_TRUE(motor_estop_latched());
    g_rails = true;

    g_mask |= MOTOR_INHIBIT_SAFETY;
    on_dcc_speed(0, true);
    TEST_ASSERT_FALSE(motor_estop_latched());
    TEST_ASSERT_EQUAL_UINT32(MOTOR_INHIBIT_SAFETY, g_mask); /* only its own */
    int calls = g_motor_calls;
    on_dcc_speed(40, true);
    TEST_ASSERT_EQUAL_INT(calls + 1, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(0, g_lease_depth);
}
static void test_dcc_speed_ignored_while_bemf_calibration_owns_bridge(void)
{
    g_rails = true;
    g_dc = false;
    g_cal_active = true;
    int motor_calls = g_motor_calls, notes = g_notes, motion = g_motion, lease_ends = g_lease_ends;
    /* A command station refreshes the parked loco with speed 0; that must not
     * reach motor_set_speed() and cancel the calibration. */
    on_dcc_speed(0, true);
    on_dcc_speed(40, false);
    TEST_ASSERT_EQUAL_INT(motor_calls, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(notes, g_notes);
    TEST_ASSERT_EQUAL_INT(motion, g_motion);
    TEST_ASSERT_EQUAL_INT(lease_ends, g_lease_ends);
    TEST_ASSERT_EQUAL_INT(0, g_lease_depth);
    g_cal_active = false;
    on_dcc_speed(40, false);
    TEST_ASSERT_EQUAL_INT(motor_calls + 1, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(notes + 1, g_notes);
    TEST_ASSERT_EQUAL_INT(motion + 1, g_motion);
}

static void test_dcc_forwards_every_function_key(void)
{
    g_rails = true;
    g_dc = false;
    for (uint8_t fn = 0; fn < SETTINGS_FUNC_MAP_COUNT; ++fn) {
        g_functions = 0;
        on_dcc_function(fn, true);
        TEST_ASSERT_EQUAL_INT(1, g_functions);
        TEST_ASSERT_EQUAL_UINT8(fn, g_last_fn);
        TEST_ASSERT_TRUE(g_last_fn_state);
        on_dcc_function(fn, false);
        TEST_ASSERT_EQUAL_INT(2, g_functions);
        TEST_ASSERT_EQUAL_UINT8(fn, g_last_fn);
        TEST_ASSERT_FALSE(g_last_fn_state);
    }

    g_rails = false;
    for (uint8_t fn = 0; fn < SETTINGS_FUNC_MAP_COUNT; ++fn) {
        g_functions = 0;
        on_dcc_function(fn, true);
        TEST_ASSERT_EQUAL_INT(0, g_functions);
    }

    g_rails = true;
    g_dc = true;
    for (uint8_t fn = 0; fn < SETTINGS_FUNC_MAP_COUNT; ++fn) {
        g_functions = 0;
        on_dcc_function(fn, true);
        TEST_ASSERT_EQUAL_INT(0, g_functions);
    }
}

static void test_cv_write_error_prevents_ack_side_effects(void)
{
    g_cv_err = ESP_ERR_TIMEOUT;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, on_dcc_cv_write(8, 8, true));
    TEST_ASSERT_EQUAL_INT(0, g_deferred);
    TEST_ASSERT_EQUAL_INT(0, g_reload);
    TEST_ASSERT_EQUAL_INT(0, g_volume);
}
static void test_cv_write_reset_reload_and_master_alias(void)
{
    const uint16_t reload[] = {1, 8, 17, 18, 19, 21, 22, 29};
    for (size_t i = 0; i < sizeof(reload) / sizeof(reload[0]); ++i) {
        TEST_ASSERT_EQUAL(ESP_OK, on_dcc_cv_write(reload[i], 8, false));
        TEST_ASSERT_EQUAL_INT(i + 1, g_reload);
    }
    TEST_ASSERT_EQUAL_INT(50, g_volume);
    TEST_ASSERT_EQUAL(ESP_OK, on_dcc_cv_write(63, 255, false));
    TEST_ASSERT_EQUAL_INT(100, g_volume);
    TEST_ASSERT_EQUAL_INT(8, g_reload);
    TEST_ASSERT_EQUAL_INT(9, g_deferred);
    TEST_ASSERT_EQUAL_INT(0, g_flush);
}
static void assert_hard_reset_safety(void)
{
    TEST_ASSERT_EQUAL_INT(1, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(SETTINGS_FUNC_MAP_COUNT, g_functions);
    TEST_ASSERT_EQUAL_INT(1, g_sound_stops);
    TEST_ASSERT_EQUAL_INT(1, g_emergency_resets);
}

static void test_hard_reset_delegates_subset_and_error_reload(void)
{
    memset(g_cv, 55, sizeof(g_cv));
    on_dcc_hard_reset();
    TEST_ASSERT_EQUAL_INT(1, g_hard_reset_calls);
    TEST_ASSERT_EQUAL_INT(1, g_reload);
    assert_hard_reset_safety();
    for (uint16_t cv = 1; cv <= SETTINGS_CV_COUNT; ++cv) {
        uint8_t expected = cv == 29 ? 2 :
                           (cv == 19 || cv == 31 || cv == 32) ? 0 : 55;
        TEST_ASSERT_EQUAL_UINT8(expected, g_cv[cv]);
    }
    g_hard_reset_err = ESP_FAIL;
    on_dcc_hard_reset();
    TEST_ASSERT_EQUAL_INT(1, g_reload);
    TEST_ASSERT_EQUAL_INT(0, g_deferred);
}

static void test_hard_reset_denied_source_cannot_change_cvs(void)
{
    g_rails = false;
    on_dcc_hard_reset();
    TEST_ASSERT_EQUAL_INT(0, g_hard_reset_calls);
    TEST_ASSERT_EQUAL_INT(0, g_reload);
}

/* G-DCC-7: a broadcast hard reset must stop a web-driven locomotive and clear
 * its function/AUX outputs, even though the CV writes stay rails-only. */
static void test_hard_reset_safety_runs_in_web_mode(void)
{
    g_rails = false;
    on_dcc_hard_reset();
    TEST_ASSERT_EQUAL_INT(0, g_hard_reset_calls);
    TEST_ASSERT_EQUAL_INT(0, g_reload);
    TEST_ASSERT_EQUAL_INT(0, g_deferred);
    TEST_ASSERT_EQUAL_INT(0, g_lease_ends);
    assert_hard_reset_safety();
}

static void test_task_budget_contract(void)
{
    TEST_ASSERT_EQUAL_UINT32(10U, SAFETY_PERIOD_MS);
    TEST_ASSERT_EQUAL_UINT32(3072U, SAFETY_TASK_STACK);
    TEST_ASSERT_EQUAL_UINT32(6U, SAFETY_TASK_PRIO);
    TEST_ASSERT_EQUAL_UINT32(4096U, PERSISTENCE_TASK_STACK);
    TEST_ASSERT_EQUAL_UINT32(3U, PERSISTENCE_TASK_PRIO);
    TEST_ASSERT_EQUAL_UINT32(100U, PERSISTENCE_PERIOD_MS);
}

/* G-RTOS-4: a brownout reset must not resume the last duty. Nonzero DCC speed
 * is refused until an explicit stop, and only then is motion re-admitted. */
static void test_brownout_reset_latches_until_clean_stop(void)
{
    g_reset_reason = ESP_RST_BROWNOUT;
    app_main();
    TEST_ASSERT_TRUE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);

    int motor_calls = g_motor_calls;
    on_dcc_speed(50, true);
    TEST_ASSERT_EQUAL_INT(motor_calls, g_motor_calls);
    TEST_ASSERT_TRUE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);

    /* A DCC stop must not clear the latch while the web owns control. */
    g_rails = false;
    on_dcc_speed(0, true);
    TEST_ASSERT_TRUE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    g_rails = true;

    on_dcc_speed(0, true);
    TEST_ASSERT_FALSE(s_brownout_latched);
    TEST_ASSERT_BITS_LOW(MOTOR_INHIBIT_SAFETY, g_mask);
    TEST_ASSERT_EQUAL_INT(motor_calls + 1, g_motor_calls);

    on_dcc_speed(50, true);
    TEST_ASSERT_EQUAL_INT(motor_calls + 2, g_motor_calls);
}

/* "Stop all" is not a throttle at zero: the station resumes the old speed. */
static void test_brownout_latch_ignores_broadcast_stop(void)
{
    g_reset_reason = ESP_RST_BROWNOUT;
    app_main();
    g_speed_broadcast = true;
    on_dcc_speed(0, true);
    g_speed_broadcast = false;
    TEST_ASSERT_TRUE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);

    int motor_calls = g_motor_calls;
    on_dcc_speed(50, true);
    TEST_ASSERT_EQUAL_INT(motor_calls, g_motor_calls);

    on_dcc_speed(0, true);
    TEST_ASSERT_FALSE(s_brownout_latched);
    on_dcc_speed(50, true);
    TEST_ASSERT_EQUAL_INT(motor_calls + 2, g_motor_calls);
}

/* An explicit web stop is a clean stop and must release the brown-out
 * motion latch even though no DCC stop arrived. */
static void test_brownout_clears_on_web_clean_stop(void)
{
    g_reset_reason = ESP_RST_BROWNOUT;
    app_main();
    TEST_ASSERT_TRUE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);

    g_rails = false;                 /* web owns control */
    web_control_notify_clean_stop();
    TEST_ASSERT_FALSE(s_brownout_latched);
    TEST_ASSERT_BITS_LOW(MOTOR_INHIBIT_SAFETY, g_mask);
}

static void run_one_persistence_iteration(void)
{
    g_worker_delays = 0;
    g_bound_worker = true;
    if (setjmp(g_worker_exit) == 0) { persistence_task(NULL); }
    g_bound_worker = false;
}

static void test_persistence_worker_owns_flush_and_deferred_cleanup(void)
{
    s_motor_stall_latched = true;
    s_function_cleanup_requested = true;
    run_one_persistence_iteration();
    TEST_ASSERT_EQUAL_INT(1, g_flush);
    TEST_ASSERT_EQUAL_INT(SETTINGS_FUNC_MAP_COUNT, g_functions);
    TEST_ASSERT_EQUAL_INT(1, g_sound_stops);
    TEST_ASSERT_FALSE(s_function_cleanup_requested);
    TEST_ASSERT_TRUE(s_motor_stall_latched);
}

static void test_persistence_worker_skips_recovered_timeout_cleanup(void)
{
    s_function_cleanup_requested = true;
    g_cv[11] = 1;
    /* Keep packet fresh at the worker's first 100ms wakeup. */
    g_packet = mock_timer_now_us + 100000;
    run_one_persistence_iteration();
    TEST_ASSERT_EQUAL_INT(1, g_flush);
    TEST_ASSERT_EQUAL_INT(0, g_functions);
    TEST_ASSERT_EQUAL_INT(0, g_sound_stops);
    TEST_ASSERT_FALSE(s_function_cleanup_requested);
}

static void test_selected_graph_restores_without_legacy_fallback(void)
{
    /* No selection and no successful seed: boot stays silent. */
    restore_sound_graph();
    TEST_ASSERT_EQUAL(0, g_graph_installs);
    TEST_ASSERT_EQUAL(0, g_graph_faults);
    g_seed_calls = 0;

    /* A saved selection is installed from its own revision. */
    g_graph_selected = true;
    restore_sound_graph();
    TEST_ASSERT_EQUAL(1, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING("saved_graph", g_install_id);
    TEST_ASSERT_EQUAL_UINT32(2, g_install_revision);
    TEST_ASSERT_EQUAL(0, g_graph_faults);

    /* A broken selected project is replaced by the built-in graph, not by
     * legacy F-slot audio. */
    g_seed_err = ESP_OK;
    g_graph_read_err = ESP_ERR_NOT_FOUND;
    restore_sound_graph();
    TEST_ASSERT_EQUAL(2, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, g_install_id);
    TEST_ASSERT_EQUAL_UINT32(7, g_install_revision);
    TEST_ASSERT_EQUAL(0, g_graph_faults);
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(0, g_sound_stops);
    TEST_ASSERT_EQUAL_INT(0, g_sound_requests);
}

static void test_selected_graph_read_failure_restores_builtin(void)
{
    g_graph_selected = true;
    g_seed_err = ESP_OK;
    g_graph_read_err = ESP_ERR_NOT_FOUND;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, g_install_id);
    TEST_ASSERT_EQUAL_UINT32(7, g_install_revision);
    TEST_ASSERT_EQUAL_INT(0, g_graph_faults);
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(1, g_legacy_select_calls);
}

static void test_selected_graph_asset_failure_restores_builtin(void)
{
    g_graph_selected = true;
    g_seed_err = ESP_OK;
    g_graph_assets_err = ESP_FAIL;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, g_install_id);
    TEST_ASSERT_EQUAL_UINT32(7, g_install_revision);
    TEST_ASSERT_EQUAL_INT(0, g_graph_faults);
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(1, g_legacy_select_calls);
}

static void test_selected_graph_and_builtin_failure_fails_closed(void)
{
    g_graph_selected = true;
    g_seed_err = ESP_FAIL;
    g_graph_read_err = ESP_ERR_NOT_FOUND;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_graph_faults);
    TEST_ASSERT_EQUAL_INT(0, g_graph_installs);
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
}

static void test_boot_seeds_builtin_scheme_when_nothing_is_selected(void)
{
    /* No selection and no saved project: the built-in scheme is installed. */
    g_seed_err = ESP_OK;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(1, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, g_install_id);
    TEST_ASSERT_EQUAL_UINT32(7, g_install_revision);
    TEST_ASSERT_EQUAL_INT(0, g_graph_faults);

    /* A selected project always wins over the built-in copy. */
    g_graph_selected = true;
    g_seed_calls = 0;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(0, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(2, g_graph_installs);
    TEST_ASSERT_EQUAL_STRING("saved_graph", g_install_id);
    TEST_ASSERT_EQUAL_UINT32(2, g_install_revision);
}

static void test_boot_without_sounds_stays_silent_not_failed(void)
{
    /* Built-in scheme cannot be installed (e.g. the sound pack is missing):
     * boot stays silent instead of latching a failure. */
    g_seed_err = ESP_ERR_NOT_FOUND;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_seed_calls);
    TEST_ASSERT_EQUAL_INT(0, g_graph_installs);
    TEST_ASSERT_EQUAL_INT(0, g_graph_faults);
}

static void test_corrupt_selection_and_missing_storage_fail_safe(void)
{
    g_selection_err = ESP_FAIL;
    restore_sound_graph();
    TEST_ASSERT_EQUAL(1, g_graph_faults);
    g_storage_mounted = false;
    restore_sound_graph();
    TEST_ASSERT_EQUAL(1, g_graph_faults);
    TEST_ASSERT_EQUAL(0, g_graph_installs);
}

static void test_failed_sound_initialization_never_restores_legacy_audio(void)
{
    g_sound_init_err = ESP_FAIL;
    g_graph_selected = true;
    app_main();
    TEST_ASSERT_EQUAL(1, g_graph_faults);
    TEST_ASSERT_EQUAL(0, g_graph_installs);
}

static void test_emergency_stop_requests_audio_stop_immediately(void)
{
    on_dcc_emergency_stop();
    TEST_ASSERT_EQUAL(1, g_sound_requests);
    bool timed_out = false;
    g_cv[11] = 1;
    g_packet = mock_timer_now_us - 600000; /* > one 0.5 s CV11 unit. */
    safety_step(&timed_out);
    TEST_ASSERT_TRUE(timed_out);
    TEST_ASSERT_TRUE(g_sound_requests >= 2);
}

/* A fatal ESP_ERROR_CHECK stage must abort the boot before admission. */
static void boot_expect_abort(void)
{
    g_error_check_err = ESP_OK;
    g_error_check_armed = 1;
    if (setjmp(g_error_check_exit) == 0) {
        app_main();
        TEST_FAIL_MESSAGE("Fatal init did not abort the boot");
    }
    g_error_check_armed = 0;
    TEST_ASSERT_TRUE(g_error_check_err != ESP_OK);
}

static void assert_boot_never_admitted(void)
{
    TEST_ASSERT_FALSE(g_enabled);
    TEST_ASSERT_FALSE(g_admitted);
    TEST_ASSERT_EQUAL_INT(0, g_confirm);
    TEST_ASSERT_EQUAL_INT(0, g_listener);
    TEST_ASSERT_EQUAL_INT(0, mock_task_create_calls);
}

static void test_boot_storage_init_failure_aborts_before_settings(void)
{
    g_storage_init_err = ESP_FAIL;
    boot_expect_abort();
    TEST_ASSERT_EQUAL_INT(1, g_storage_init_calls);
    TEST_ASSERT_EQUAL_INT(0, g_settings_init_calls);
    TEST_ASSERT_EQUAL_INT(0, g_motor_init_calls);
    assert_boot_never_admitted();
}

static void test_boot_settings_init_failure_aborts_before_motor(void)
{
    g_settings_init_err = ESP_FAIL;
    boot_expect_abort();
    TEST_ASSERT_EQUAL_INT(1, g_storage_init_calls);
    TEST_ASSERT_EQUAL_INT(1, g_settings_init_calls);
    TEST_ASSERT_EQUAL_INT(0, g_motor_init_calls);
    assert_boot_never_admitted();
}

static void test_boot_motor_init_failure_aborts_before_dcc(void)
{
    g_motor_init_err = ESP_FAIL;
    boot_expect_abort();
    TEST_ASSERT_EQUAL_INT(1, g_motor_init_calls);
    TEST_ASSERT_EQUAL_INT(0, g_dcc_init_calls);
    assert_boot_never_admitted();
}

static void test_boot_dcc_init_failure_aborts_before_tasks(void)
{
    g_dcc_init_err = ESP_FAIL;
    boot_expect_abort();
    TEST_ASSERT_EQUAL_INT(1, g_dcc_init_calls);
    TEST_ASSERT_FALSE(g_boot_mode);
    assert_boot_never_admitted();
}

static void test_boot_board_safe_failure_is_nonfatal(void)
{
    g_auxio_boot_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_pinmap_failure_inhibits_motion_but_boots(void)
{
    g_pinmap_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_storage_mount_failure_keeps_running(void)
{
    g_storage_mount_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_provisioning_handled_keeps_running(void)
{
    g_provision_handled = true;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_web_storage_recovery_failure_keeps_running(void)
{
    g_web_recovery_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_audio_init_failure_keeps_running(void)
{
    g_audio_init_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
    TEST_ASSERT_TRUE(g_boot_mode);
}

static void test_boot_ota_confirm_failure_is_logged_not_fatal(void)
{
    g_ota_confirm_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_boot_ota_rollback_invalid_state_is_silent(void)
{
    g_ota_confirm_err = ESP_ERR_OTA_ROLLBACK_INVALID_STATE;
    app_main();
    TEST_ASSERT_TRUE(g_admitted);
    TEST_ASSERT_TRUE(g_enabled);
    TEST_ASSERT_EQUAL_INT(1, g_confirm);
}

static void test_brownout_clear_retains_stall_inhibit(void)
{
    s_brownout_latched = true;
    s_motor_stall_latched = true;
    g_mask |= MOTOR_INHIBIT_SAFETY;
    TEST_ASSERT_FALSE(brownout_clear_if_safe());
    TEST_ASSERT_FALSE(s_brownout_latched);
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
}

static void test_dcc_stop_bypasses_busy_control_lease(void)
{
    /* The control mutex is held by an HTTP handler, so a lease cannot be
     * taken, but the rails still own control: a DCC stop must reach the
     * motor source-independently, while a nonzero speed is dropped. */
    g_rails = true;
    g_control_lock_held = true;
    g_allow_unleased = true;
    int motor = g_motor_calls, motion = g_motion, notes = g_notes, ends = g_lease_ends;

    on_dcc_speed(30, true);
    TEST_ASSERT_EQUAL_INT(motor, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(motion, g_motion);

    on_dcc_speed(0, true);
    TEST_ASSERT_EQUAL_INT(motor + 1, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(motion + 1, g_motion);
    TEST_ASSERT_EQUAL_INT(notes, g_notes);
    TEST_ASSERT_EQUAL_INT(ends, g_lease_ends);
    TEST_ASSERT_EQUAL_INT(0, g_lease_depth);
}

static void test_hard_reset_before_actuation_ready_is_ignored(void)
{
    g_boot_mode = true;
    g_admitted = false;
    on_dcc_hard_reset();
    TEST_ASSERT_EQUAL_INT(0, g_motor_calls);
    TEST_ASSERT_EQUAL_INT(0, g_functions);
    TEST_ASSERT_EQUAL_INT(0, g_hard_reset_calls);
    TEST_ASSERT_EQUAL_INT(0, g_emergency_resets);
}

static void test_cv_read_callback_reports_settings_result(void)
{
    uint8_t value = 0;
    g_cv[1] = 42;
    TEST_ASSERT_TRUE(on_dcc_cv_read(1, &value));
    TEST_ASSERT_EQUAL_UINT8(42, value);
    TEST_ASSERT_FALSE(on_dcc_cv_read(0, &value));
    TEST_ASSERT_FALSE(on_dcc_cv_read(SETTINGS_CV_COUNT + 1, &value));
}

static void test_persistence_wdt_subscription_failure_is_nonfatal(void)
{
    mock_task_wdt_add_err = ESP_FAIL;
    run_one_persistence_iteration();
    TEST_ASSERT_EQUAL_INT(1, g_flush);
    TEST_ASSERT_EQUAL_INT(0, mock_task_wdt_reset_calls);
}

static void test_persistence_flush_deferral_and_resume(void)
{
    g_worker_iterations = 2;

    g_flush_err = ESP_FAIL;
    g_flush_fail_remaining = 1;
    run_one_persistence_iteration();
    TEST_ASSERT_EQUAL_INT(2, g_flush);

    /* ESP_ERR_TIMEOUT is the expected maintenance deferral: no state change. */
    g_flush = 0;
    g_flush_err = ESP_ERR_TIMEOUT;
    g_flush_fail_remaining = 1;
    run_one_persistence_iteration();
    TEST_ASSERT_EQUAL_INT(2, g_flush);
}

static void test_selection_failure_recovers_builtin_project(void)
{
    g_selection_err = ESP_FAIL;
    g_seed_err = ESP_OK;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_graph_installs);
    TEST_ASSERT_EQUAL_INT(0, g_graph_faults);
    TEST_ASSERT_EQUAL_STRING(SG_DEFAULT_PROJECT_ID, g_install_id);
    TEST_ASSERT_EQUAL_UINT32(7, g_install_revision);
    TEST_ASSERT_EQUAL_INT(1, g_legacy_select_calls);
}

static void test_selected_default_project_failure_fails_closed(void)
{
    g_graph_selected = true;
    g_selection_id = SG_DEFAULT_PROJECT_ID;
    g_graph_force_read_err = ESP_ERR_NOT_FOUND;
    restore_sound_graph();
    TEST_ASSERT_EQUAL_INT(1, g_graph_faults);
    TEST_ASSERT_EQUAL_INT(0, g_graph_installs);
    TEST_ASSERT_EQUAL_INT(0, g_legacy_select_calls);
}

static void test_safety_task_reports_stack_high_water(void)
{
    s_safety_ready = xQueueCreate(1, sizeof(esp_err_t));
    TEST_ASSERT_NOT_NULL(s_safety_ready);
    g_bound_safety = true;
    g_safety_iterations = 650;
    if (setjmp(g_safety_exit) == 0) {
        safety_task(NULL);
        TEST_FAIL_MESSAGE("Safety loop unexpectedly returned");
    }
    g_bound_safety = false;
    TEST_ASSERT_EQUAL_UINT32(651, g_safety_delays);
    TEST_ASSERT_EQUAL_INT(650, mock_task_wdt_reset_calls);
    TEST_ASSERT_FALSE(s_motor_stall_latched);
}

static void test_track_recovery_reports_each_outcome(void)
{
    g_track_recover.error = ESP_FAIL;
    g_track_recover.retry_pending = true;
    recover_tracks_from_storage();

    g_track_recover.error = ESP_OK;
    g_track_recover.retry_pending = false;
    g_track_recover.had_nvs = true;
    g_track_recover.count = 5;
    recover_tracks_from_storage();

    g_track_recover.had_nvs = false;
    g_track_recover.from_manifest = true;
    int logs = g_web_logs;
    recover_tracks_from_storage();
    TEST_ASSERT_EQUAL_INT(logs + 1, g_web_logs);

    g_track_recover.from_manifest = false;
    g_track_recover.files_found = 0;
    logs = g_web_logs;
    recover_tracks_from_storage();
    TEST_ASSERT_EQUAL_INT(logs + 1, g_web_logs);

    g_track_recover.files_found = 3;
    g_track_recover.rebuilt = true;
    logs = g_web_logs;
    recover_tracks_from_storage();
    TEST_ASSERT_EQUAL_INT(logs, g_web_logs);

    g_track_recover.rebuilt = false;
    recover_tracks_from_storage();
    TEST_ASSERT_EQUAL_INT(logs, g_web_logs);
}

/* ---- audit 2026-12-24 regressions ---- */

static void test_brownout_clear_retains_layout_inhibit(void)
{
    s_layout_ok = false;
    s_brownout_latched = true;
    g_mask |= MOTOR_INHIBIT_SAFETY;
    (void)brownout_clear_if_safe();
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
}

static void test_pinmap_inhibit_survives_real_motor_init(void)
{
    g_motor_init_resets_mask = true;
    g_pinmap_err = ESP_FAIL;
    app_main();
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
    /* A clean stop after a brownout does not repair the pin map either. */
    s_brownout_latched = true;
    (void)brownout_clear_if_safe();
    TEST_ASSERT_BITS_HIGH(MOTOR_INHIBIT_SAFETY, g_mask);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_selected_graph_restores_without_legacy_fallback);
    RUN_TEST(test_selected_graph_read_failure_restores_builtin);
    RUN_TEST(test_selected_graph_asset_failure_restores_builtin);
    RUN_TEST(test_selected_graph_and_builtin_failure_fails_closed);
    RUN_TEST(test_boot_seeds_builtin_scheme_when_nothing_is_selected);
    RUN_TEST(test_boot_without_sounds_stays_silent_not_failed);
    RUN_TEST(test_corrupt_selection_and_missing_storage_fail_safe);
    RUN_TEST(test_failed_sound_initialization_never_restores_legacy_audio);
    RUN_TEST(test_emergency_stop_requests_audio_stop_immediately);
    RUN_TEST(test_boot_required_consumers_fail_closed);
    RUN_TEST(test_boot_persistence_allocation_fails_closed);
    RUN_TEST(test_boot_safety_allocation_fails_closed);
    RUN_TEST(test_boot_ready_queue_allocation_fails_closed);
    RUN_TEST(test_boot_missing_ack_fails_closed_queue_survives);
    RUN_TEST(test_boot_error_ack_fails_closed);
    RUN_TEST(test_boot_web_admission_fails_closed);
    RUN_TEST(test_boot_success_registers_callbacks_before_admission);
    RUN_TEST(test_safety_start_wdt_registration_failure);
    RUN_TEST(test_safety_start_zero_and_stale_heartbeat_rejected);
    RUN_TEST(test_safety_step_first_tick_latches_without_storage);
    RUN_TEST(test_safety_step_stale_heartbeat_latches);
    RUN_TEST(test_calibration_guard_runs_independently_of_motor_heartbeat);
    RUN_TEST(test_actual_safety_task_checks_calibration_every_ten_ms);
    RUN_TEST(test_cv11_dcc_timeout_recovery_preserves_other_owners);
    RUN_TEST(test_cv11_ignored_in_dc_and_web_modes);
    RUN_TEST(test_cv11_fires_when_dcc_turns_into_forbidden_dc);
    RUN_TEST(test_dcc_timeout_uses_lock_free_source);
    RUN_TEST(test_callbacks_source_leases_and_accepted_motion_only);
    RUN_TEST(test_estop_latch_held_until_dcc_throttle_zero);
    RUN_TEST(test_dcc_speed_ignored_while_bemf_calibration_owns_bridge);
    RUN_TEST(test_dcc_forwards_every_function_key);
    RUN_TEST(test_cv_write_error_prevents_ack_side_effects);
    RUN_TEST(test_cv_write_reset_reload_and_master_alias);
    RUN_TEST(test_hard_reset_delegates_subset_and_error_reload);
    RUN_TEST(test_hard_reset_denied_source_cannot_change_cvs);
    RUN_TEST(test_hard_reset_safety_runs_in_web_mode);
    RUN_TEST(test_task_budget_contract);
    RUN_TEST(test_brownout_reset_latches_until_clean_stop);
    RUN_TEST(test_brownout_latch_ignores_broadcast_stop);
    RUN_TEST(test_brownout_clears_on_web_clean_stop);
    RUN_TEST(test_persistence_worker_owns_flush_and_deferred_cleanup);
    RUN_TEST(test_persistence_worker_skips_recovered_timeout_cleanup);
    RUN_TEST(test_boot_storage_init_failure_aborts_before_settings);
    RUN_TEST(test_boot_settings_init_failure_aborts_before_motor);
    RUN_TEST(test_boot_motor_init_failure_aborts_before_dcc);
    RUN_TEST(test_boot_dcc_init_failure_aborts_before_tasks);
    RUN_TEST(test_boot_board_safe_failure_is_nonfatal);
    RUN_TEST(test_boot_pinmap_failure_inhibits_motion_but_boots);
    RUN_TEST(test_boot_storage_mount_failure_keeps_running);
    RUN_TEST(test_boot_provisioning_handled_keeps_running);
    RUN_TEST(test_boot_web_storage_recovery_failure_keeps_running);
    RUN_TEST(test_boot_audio_init_failure_keeps_running);
    RUN_TEST(test_boot_ota_confirm_failure_is_logged_not_fatal);
    RUN_TEST(test_boot_ota_rollback_invalid_state_is_silent);
    RUN_TEST(test_brownout_clear_retains_stall_inhibit);
    RUN_TEST(test_dcc_stop_bypasses_busy_control_lease);
    RUN_TEST(test_hard_reset_before_actuation_ready_is_ignored);
    RUN_TEST(test_cv_read_callback_reports_settings_result);
    RUN_TEST(test_persistence_wdt_subscription_failure_is_nonfatal);
    RUN_TEST(test_persistence_flush_deferral_and_resume);
    RUN_TEST(test_selection_failure_recovers_builtin_project);
    RUN_TEST(test_selected_default_project_failure_fails_closed);
    RUN_TEST(test_safety_task_reports_stack_high_water);
    RUN_TEST(test_track_recovery_reports_each_outcome);
    RUN_TEST(test_brownout_clear_retains_layout_inhibit);
    RUN_TEST(test_pinmap_inhibit_survives_real_motor_init);
    return UNITY_END();
}
