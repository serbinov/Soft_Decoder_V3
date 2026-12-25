#include <unity.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_adc/adc_oneshot.h"
#include "driver/ledc.h"
#include "hal/ledc_ll.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pinmap.h"
#include "settings.h"
#include "bemf_cal_base.h"

static void (*g_adc_hook)(int channel);
static void (*g_delay_hook)(TickType_t ticks);
static void (*g_create_hook)(void (*task)(void *), void *arg);

static esp_err_t test_adc_read(adc_oneshot_unit_handle_t unit, adc_channel_t channel,
                               int *raw);
static void test_coast_delay(uint32_t us);
static void test_task_delay(TickType_t ticks);
static void test_delay_until(TickType_t *last, TickType_t period);
static TickType_t test_tick_count(void);
static BaseType_t test_task_create(void (*task)(void *), const char *name, uint32_t stack,
                                   void *arg, UBaseType_t priority, TaskHandle_t *handle);
static SemaphoreHandle_t test_mutex_create(void);

/* Track critical-section nesting so that settings stubs can detect flash
 * writes made with interrupts disabled (deadlock / interrupt WDT on target). */
static int g_critical_depth;
static unsigned g_nvs_writes, g_nvs_in_critical;
static void note_nvs_write(void)
{
    ++g_nvs_writes;
    if (g_critical_depth > 0) ++g_nvs_in_critical;
}
#undef portENTER_CRITICAL
#undef portEXIT_CRITICAL
#define portENTER_CRITICAL(mux) do { (void)(mux); ++g_critical_depth; } while (0)
#define portEXIT_CRITICAL(mux)  do { (void)(mux); --g_critical_depth; } while (0)

#define static
#define adc_oneshot_read test_adc_read
#define esp_rom_delay_us test_coast_delay
#define vTaskDelay test_task_delay
#define vTaskDelayUntil test_delay_until
#define xTaskGetTickCount test_tick_count
#define xTaskCreate test_task_create
#define xSemaphoreCreateMutex test_mutex_create
#include "../../components/motor/src/motor.c"
#undef static
#undef adc_oneshot_read
#undef esp_rom_delay_us
#undef vTaskDelay
#undef vTaskDelayUntil
#undef xTaskGetTickCount
#undef xTaskCreate
#undef xSemaphoreCreateMutex

#include "../../test_libs/teststubs/stubs.c"

static uint32_t g_coast_calls;
/* Optional simulated extra coast time (e.g. ADC conversion) added to the mock
 * clock per esp_rom_delay_us call; zero keeps the legacy no-advance behavior. */
static uint32_t g_coast_advance_us;
static int g_mutex_create_calls;
static int g_mutex_create_fail_at = -1;

static SemaphoreHandle_t test_mutex_create(void)
{
    ++g_mutex_create_calls;
    if (g_mutex_create_fail_at >= 0 && g_mutex_create_calls >= g_mutex_create_fail_at) {
        return NULL;
    }
    return xSemaphoreCreateMutex();
}

static esp_err_t test_adc_read(adc_oneshot_unit_handle_t unit, adc_channel_t channel,
                               int *raw)
{
    if (g_adc_hook != NULL) g_adc_hook((int)channel);
    return adc_oneshot_read(unit, channel, raw);
}

static void test_coast_delay(uint32_t us)
{
    ++g_coast_calls;
    esp_rom_delay_us(us);
    if (g_coast_advance_us != 0U) mock_timer_now_us += (int64_t)g_coast_advance_us;
}

static void test_task_delay(TickType_t ticks)
{
    vTaskDelay(ticks);
    if (g_delay_hook != NULL) g_delay_hook(ticks);
}

static TickType_t test_tick_count(void)
{
    return (TickType_t)(mock_timer_now_us / 1000);
}

static void test_delay_until(TickType_t *last, TickType_t period)
{
    *last += period;
    mock_timer_now_us += (int64_t)period * 1000;
    if (g_delay_hook != NULL) g_delay_hook(period);
}

static BaseType_t test_task_create(void (*task)(void *), const char *name, uint32_t stack,
                                   void *arg, UBaseType_t priority, TaskHandle_t *handle)
{
    BaseType_t result = xTaskCreate(task, name, stack, arg, priority, handle);
    if (result == pdPASS && g_create_hook != NULL) g_create_hook(task, arg);
    return result;
}

/* ---- settings substitute ------------------------------------------- */
static uint8_t g_cv[SETTINGS_CV_COUNT + 1];
static settings_bemf_cal_t g_cal;
static bool g_cal_valid;
static bool g_bemf_use = true;
static uint16_t g_bemf_window = SETTINGS_BEMF_WINDOW_DEFAULT_US;
static esp_err_t g_save_error;
static esp_err_t g_cv_write_error;
static esp_err_t g_snapshot_error;
static esp_err_t g_bemf_use_save_error;
static esp_err_t g_bemf_duty_clear_error;

esp_err_t settings_cv_write(uint16_t index, uint8_t value)
{
    if (index == 0U || index > SETTINGS_CV_COUNT) return ESP_ERR_INVALID_ARG;
    if (g_cv_write_error != ESP_OK) return g_cv_write_error;
    g_cv[index] = value;
    return ESP_OK;
}

esp_err_t settings_cv_commit(void)
{
    return ESP_OK;
}

esp_err_t settings_cv_snapshot(uint8_t out[SETTINGS_CV_COUNT + 1])
{
    if (g_snapshot_error != ESP_OK) return g_snapshot_error;
    memcpy(out, g_cv, sizeof(g_cv));
    return ESP_OK;
}

esp_err_t settings_cv_read(uint16_t idx, uint8_t *out)
{
    if (out == NULL || idx < 1 || idx > SETTINGS_CV_COUNT) return ESP_ERR_INVALID_ARG;
    *out = g_cv[idx];
    return ESP_OK;
}

bool settings_bemf_cal_validate(const settings_bemf_cal_t *cal)
{
    if (cal == NULL || cal->count < 2U || cal->count > SETTINGS_BEMF_CAL_MAX_POINTS) {
        return false;
    }
    if (cal->speed[0] == 0U && cal->frac[0] != 0U) return false;
    for (uint8_t i = 0; i < cal->count; ++i) {
        if (cal->speed[i] > 126U || cal->frac[i] > 1024U ||
            (i > 0U && (cal->speed[i] <= cal->speed[i - 1U] ||
                        cal->frac[i] < cal->frac[i - 1U]))) {
            return false;
        }
    }
    return cal->frac[cal->count - 1U] >= SETTINGS_BEMF_CAL_MIN_END_FRAC;
}

esp_err_t settings_bemf_cal_load(settings_bemf_cal_t *cal)
{
    if (cal == NULL) return ESP_ERR_INVALID_ARG;
    if (!g_cal_valid) return ESP_ERR_NOT_FOUND;
    *cal = g_cal;
    return ESP_OK;
}

esp_err_t settings_bemf_cal_save(const settings_bemf_cal_t *cal)
{
    note_nvs_write();
    if (cal == NULL) return ESP_ERR_INVALID_ARG;
    if (g_save_error != ESP_OK) return g_save_error;
    g_cal = *cal;
    g_cal_valid = true;
    return ESP_OK;
}

esp_err_t settings_bemf_cal_save_guarded(const settings_bemf_cal_t *cal,
                                         settings_bemf_cal_authorize_t authorize,
                                         void *context)
{
    if (!settings_bemf_cal_validate(cal)) return ESP_ERR_INVALID_ARG;
    if (authorize != NULL && !authorize(context)) return ESP_ERR_INVALID_STATE;
    return settings_bemf_cal_save(cal);
}

esp_err_t settings_bemf_cal_clear(void)
{
    g_cal_valid = false;
    memset(&g_cal, 0, sizeof(g_cal));
    return ESP_OK;
}

/* ---- calibrated feed-forward duty curve ---------------------------- */
static settings_bemf_duty_t g_bemf_duty;
static bool g_bemf_duty_valid;

bool settings_bemf_duty_validate(const settings_bemf_duty_t *cal)
{
    if (cal == NULL || cal->version != SETTINGS_BEMF_DUTY_VERSION) return false;
    if (cal->count < 2U || cal->count > SETTINGS_BEMF_CAL_MAX_POINTS) return false;
    for (uint8_t i = 0; i < cal->count; ++i) {
        if (cal->speed[i] == 0U || cal->speed[i] > 126U) return false;
        if (cal->duty[i] == 0U || cal->duty[i] > 1023U) return false;
        if (i > 0U && (cal->speed[i] <= cal->speed[i - 1U] ||
                       cal->duty[i] < cal->duty[i - 1U])) {
            return false;
        }
    }
    return cal->duty[cal->count - 1U] > cal->duty[0];
}

esp_err_t settings_bemf_duty_load(settings_bemf_duty_t *cal)
{
    if (cal == NULL) return ESP_ERR_INVALID_ARG;
    if (!g_bemf_duty_valid) return ESP_ERR_NOT_FOUND;
    *cal = g_bemf_duty;
    return ESP_OK;
}

esp_err_t settings_bemf_duty_save(const settings_bemf_duty_t *cal)
{
    note_nvs_write();
    if (!settings_bemf_duty_validate(cal)) return ESP_ERR_INVALID_ARG;
    g_bemf_duty = *cal;
    g_bemf_duty_valid = true;
    return ESP_OK;
}

esp_err_t settings_bemf_duty_clear(void)
{
    if (g_bemf_duty_clear_error != ESP_OK) return g_bemf_duty_clear_error;
    g_bemf_duty_valid = false;
    memset(&g_bemf_duty, 0, sizeof(g_bemf_duty));
    return ESP_OK;
}

esp_err_t settings_bemf_use_load(bool *out)
{
    if (out == NULL) return ESP_ERR_INVALID_ARG;
    *out = g_bemf_use;
    return ESP_OK;
}

esp_err_t settings_bemf_use_save(bool enabled)
{
    note_nvs_write();
    if (g_bemf_use_save_error != ESP_OK) return g_bemf_use_save_error;
    g_bemf_use = enabled;
    return ESP_OK;
}

esp_err_t settings_bemf_window_load(uint16_t *out_us)
{
    if (out_us == NULL) return ESP_ERR_INVALID_ARG;
    *out_us = g_bemf_window;
    return ESP_OK;
}

esp_err_t settings_bemf_window_save(uint16_t us)
{
    note_nvs_write();
    if (us < SETTINGS_BEMF_WINDOW_MIN_US || us > SETTINGS_BEMF_WINDOW_MAX_US) {
        return ESP_ERR_INVALID_ARG;
    }
    g_bemf_window = us;
    return ESP_OK;
}

/* ---- helpers -------------------------------------------------------- */

static int mv_to_raw(int mv)
{
    if (mv < 0) mv = 0;
    long raw = (long)mv * 4095L / 3100L;
    if (raw > 4094L) raw = 4094L;
    return (int)raw;
}

static void refresh_rail(TickType_t ticks)
{
    (void)ticks;
    motor_set_rail_voltage_mv(1000);
}

static void zero_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1) || channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void duty_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        uint32_t mv = s_last_duty * 800U / 1023U;
        mock_adc_raw[channel] = mv_to_raw((int)mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void constant_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        mock_adc_raw[channel] = mv_to_raw(60);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static uint32_t g_sweep_max_duty;

static void sweep_rail_refresh(TickType_t ticks)
{
    (void)ticks;
    motor_set_rail_voltage_mv(2500);
    /* The real motor task calls the watchdog every 10 ms. Driving it from the
     * delay hook reproduces the sample-gap lease check that used to cancel a
     * healthy sweep (the old code slept 100 ms with a 100 ms lease). */
    motor_bemf_cal_watchdog();
}

static void sweep_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        uint32_t duty = s_last_duty;
        if (duty > g_sweep_max_duty) g_sweep_max_duty = duty;
        uint32_t mv = duty > 200U ? (duty - 200U) * 2300U / 823U : 0U;
        mock_adc_raw[channel] = mv_to_raw((int)mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void zero_sweep_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        if (s_last_duty > g_sweep_max_duty) g_sweep_max_duty = s_last_duty;
        mock_adc_raw[channel] = 0;
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void flat_when_spinning_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        mock_adc_raw[channel] = s_last_duty > 0U ? mv_to_raw(400) : 0;
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void static_error_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        mock_adc_raw[channel] = mv_to_raw(100);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static unsigned g_median_idx;

static void median_probe_bemf_adc(int channel)
{
    static const int raw_values[3] = { 300, 100, 200 };
    if (channel == (int)(PIN_BEMF1 - 1)) {
        if (g_median_idx < 3U) mock_adc_raw[channel] = raw_values[g_median_idx++];
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void rising_sweep_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        uint32_t duty = s_last_duty;
        uint32_t mv = duty > 0U ? 200U + (duty * 3U) / 2U : 0U;
        mock_adc_raw[channel] = mv_to_raw((int)mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void slow_failing_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        mock_timer_now_us += 5000;
    }
}

static void window_specific_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        int mv = s_bemf_settle_us < 500U ? 100 : 500;
        mock_adc_raw[channel] = mv_to_raw(mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static unsigned g_check_reads;

/* Each bemf_sample_window() now reads 3 ADC pairs, so the three static
 * windows consume 9 BEMF1 reads before the spin phases start. */
#define CHECK_STATIC_READS 9U

static void spin_ceiling_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        ++g_check_reads;
        mock_adc_raw[channel] = g_check_reads <= CHECK_STATIC_READS ? 0 : mv_to_raw(950);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void spin_same_polarity_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        ++g_check_reads;
        mock_adc_raw[channel] = g_check_reads <= CHECK_STATIC_READS ? 0 : mv_to_raw(300);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void sweep_ceiling_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        uint32_t mv = s_last_duty > 300U ? 950U : s_last_duty * 800U / 1023U;
        mock_adc_raw[channel] = mv_to_raw((int)mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static void ceiling_after_two_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        uint32_t mv = s_target_speed < 50U ? s_last_duty * 800U / 1023U : 950U;
        mock_adc_raw[channel] = mv_to_raw((int)mv);
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        mock_adc_raw[channel] = 0;
    }
}

static unsigned g_delay_count;

static void rail_zero_after_first_delays(TickType_t ticks)
{
    (void)ticks;
    ++g_delay_count;
    motor_set_rail_voltage_mv(g_delay_count >= 2U ? 0U : 1000U);
}

static void adc_fail_after_first_delays(TickType_t ticks)
{
    (void)ticks;
    ++g_delay_count;
    if (g_delay_count >= 2U) mock_adc_ok = 0;
    motor_set_rail_voltage_mv(1000);
}

static void adc_fail_after_five_delays(TickType_t ticks)
{
    (void)ticks;
    ++g_delay_count;
    if (g_delay_count >= 5U) mock_adc_ok = 0;
    motor_set_rail_voltage_mv(1000);
}

static void check_bemf_adc(int channel)
{
    if (channel == (int)(PIN_BEMF1 - 1)) {
        ++g_check_reads;
        if (g_check_reads <= CHECK_STATIC_READS) {
            mock_adc_raw[channel] = 0;                       /* static */
        } else if (g_check_reads <= CHECK_STATIC_READS + 3U) {
            mock_adc_raw[channel] = mv_to_raw(300);          /* forward */
        } else {
            mock_adc_raw[channel] = 0;                       /* reverse */
        }
    } else if (channel == (int)(PIN_BEMF2 - 1)) {
        /* Reverse window has BEMF2 high; forward and static are zero. */
        mock_adc_raw[channel] = (g_check_reads > CHECK_STATIC_READS + 3U &&
                                 g_check_reads <= CHECK_STATIC_READS + 6U)
                                    ? mv_to_raw(300) : 0;
    }
}

static void cv_defaults(void)
{
    memset(g_cv, 0, sizeof(g_cv));
    g_cv[1] = 3;
    g_cv[2] = 0;
    g_cv[5] = 255;
    g_cv[6] = 128;
    g_cv[7] = 12;
    g_cv[29] = 0x02;
    g_cv[54] = 128;
    g_cv[55] = 60;
    g_cv[56] = 32;
    g_cv[66] = 128;
    g_cv[95] = 128;
    for (int i = 0; i < 28; ++i) {
        g_cv[67 + i] = (uint8_t)((i * 255) / 27);
    }
}

static void set_stored_curve(void)
{
    memset(&g_cal, 0, sizeof(g_cal));
    g_cal.count = 2;
    g_cal.speed[0] = 12;
    g_cal.speed[1] = 126;
    g_cal.frac[0] = 100;
    g_cal.frac[1] = 800;
    g_cal_valid = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_reload());
    TEST_ASSERT_TRUE(s_cal_valid);
}

static void run_task_now(void (*task)(void *), void *arg)
{
    task(arg);
}

static void capture_task(void (*task)(void *), void *arg)
{
    (void)task;
    (void)arg;
}

static void tick_speed(uint8_t speed, bool forward, unsigned ticks)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(speed, forward));
    for (unsigned i = 0; i < ticks; ++i) motor_tick();
}

static void cleanup_abandoned_calibration(void)
{
    s_cal_active = false;
    s_cal_cancelled = false;
    s_cal_task = NULL;
    s_cal_drive_active = false;
    s_cal_drive_deadline_us = 0;
    s_stop_requested = false;
}

static void drop_motor_mutexes(void)
{
    if (s_control_mutex != NULL) {
        vSemaphoreDelete(s_control_mutex);
        s_control_mutex = NULL;
    }
    if (s_adc_mutex != NULL) {
        vSemaphoreDelete(s_adc_mutex);
        s_adc_mutex = NULL;
    }
}

static void nudge_clock_forward(TickType_t ticks)
{
    (void)ticks;
    mock_timer_now_us += 50000;
}

void setUp(void)
{
    g_critical_depth = 0;
    g_nvs_writes = g_nvs_in_critical = 0;
    g_adc_hook = NULL;
    g_delay_hook = refresh_rail;
    g_create_hook = NULL;
    g_coast_calls = 0;
    g_coast_advance_us = 0;
    g_check_reads = 0;
    g_delay_count = 0;
    g_save_error = ESP_OK;
    g_cv_write_error = ESP_OK;
    g_snapshot_error = ESP_OK;
    g_bemf_use_save_error = ESP_OK;
    g_bemf_duty_clear_error = ESP_OK;
    g_mutex_create_calls = 0;
    g_mutex_create_fail_at = -1;
    g_median_idx = 0;
    g_cal_valid = false;
    g_bemf_use = true;
    g_bemf_window = SETTINGS_BEMF_WINDOW_DEFAULT_US;
    memset(&g_cal, 0, sizeof(g_cal));
    g_bemf_duty_valid = false;
    memset(&g_bemf_duty, 0, sizeof(g_bemf_duty));
    mock_timer_now_us = 0;
    mock_adc_ok = 1;
    mock_adc_config_ok = 1;
    mock_task_create_ok = 1;
    mock_task_create_fail_after = -1;
    mock_task_create_calls = 0;
    mock_mutex_create_fail = 0;
    mock_sem_take_fail = 0;
    mock_ledc_update_count = 0;
    memset(mock_ledc_duty, 0, sizeof(mock_ledc_duty));
    memset(mock_adc_raw, 0, sizeof(mock_adc_raw));
    mock_rom_delay_us_total = 0;
    cv_defaults();

    TEST_ASSERT_EQUAL(ESP_OK, motor_init());
    TEST_ASSERT_TRUE(motor_is_inhibited());
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(false));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_rail_voltage_mv(1000));
}

void tearDown(void)
{
    if (s_control_mutex != NULL) {
        vSemaphoreDelete(s_control_mutex);
        s_control_mutex = NULL;
    }
    if (s_adc_mutex != NULL) {
        vSemaphoreDelete(s_adc_mutex);
        s_adc_mutex = NULL;
    }
}

/* ---- speed curve ---------------------------------------------------- */

static void test_speed_duty_zero(void)
{
    TEST_ASSERT_EQUAL_UINT32(0, speed_duty(0));
}

static void test_speed_duty_low_end_is_monotonic(void)
{
    uint32_t previous = speed_duty(0);
    for (uint8_t speed = 1; speed <= 126U; ++speed) {
        uint32_t duty = speed_duty(speed);
        TEST_ASSERT_TRUE(duty >= previous);
        previous = duty;
    }
    TEST_ASSERT_EQUAL_UINT32(MOTOR_CREEP_MIN_DUTY, speed_duty(1));
    TEST_ASSERT_EQUAL_UINT32(MOTOR_CREEP_MIN_DUTY, speed_duty(3));
    TEST_ASSERT_EQUAL_UINT32(MOTOR_CREEP_MIN_DUTY, speed_duty(5));
    TEST_ASSERT_TRUE(speed_duty(6) >= MOTOR_CREEP_MIN_DUTY);
}

static void test_speed_duty_linear_curve(void)
{
    TEST_ASSERT_EQUAL_UINT32(74, speed_duty(10));
    TEST_ASSERT_EQUAL_UINT32(512, speed_duty(63));
    TEST_ASSERT_EQUAL_UINT32(1020, speed_duty(126));
}

static void test_speed_duty_table_branch(void)
{
    g_cv[29] = 0x12U;
    TEST_ASSERT_EQUAL_UINT32(curve_duty(1), speed_duty(1));
    TEST_ASSERT_EQUAL_UINT32((uint32_t)g_cv[94] * 4U, speed_duty(126));
}

/* Step s of the 28-step mode (notch s * 126 / 28) uses exactly CV(66 + s). */
static void test_speed_table_steps_match_their_cvs(void)
{
    g_cv[29] = 0x12U;
    for (uint8_t i = 0; i < 28U; ++i) g_cv[67U + i] = (uint8_t)(20U + i * 7U);
    for (uint8_t step = 1U; step <= 28U; ++step) {
        TEST_ASSERT_EQUAL_UINT32((uint32_t)g_cv[66U + step] * 4U,
                                 speed_duty((uint8_t)(step * 126U / 28U)));
    }
    TEST_ASSERT_EQUAL_UINT32((uint32_t)g_cv[67] * 4U, speed_duty(1));
    uint32_t previous = 0;
    for (uint8_t speed = 1U; speed <= 126U; ++speed) {
        TEST_ASSERT_TRUE(speed_duty(speed) >= previous);
        previous = speed_duty(speed);
    }
}

/* S-9.2.2: 1 means "not used" for CV5 and CV6, like 0. */
static void test_cv5_cv6_one_is_not_used(void)
{
    g_cv[5] = 0;
    g_cv[6] = 0;
    uint32_t mid = speed_duty(63), high = speed_duty(126);
    g_cv[5] = 1;
    g_cv[6] = 1;
    TEST_ASSERT_EQUAL_UINT32(mid, speed_duty(63));
    TEST_ASSERT_EQUAL_UINT32(high, speed_duty(126));
    TEST_ASSERT_EQUAL_UINT32(LEDC_MAX, high);
}

static void test_speed_duty_table_non_monotonic_no_wrap(void)
{
    g_cv[29] = 0x12U;
    g_cv[67] = 200;
    g_cv[68] = 10;
    uint32_t duty = speed_duty(3);
    TEST_ASSERT_TRUE(duty <= LEDC_MAX);
}

static void test_speed_duty_vhigh_zero(void)
{
    g_cv[5] = 0;
    TEST_ASSERT_EQUAL_UINT32(LEDC_MAX, speed_duty(126));
}

/* ---- init, inhibit, safe stop --------------------------------------- */

static void test_boot_safe_drives_both_inputs_low(void)
{
    mock_gpio_set_level_count = 0;
    motor_boot_safe();
    TEST_ASSERT_TRUE(mock_gpio_set_level_count >= 2);
}

static void test_estop_latch_blocks_motion_until_released(void)
{
    TEST_ASSERT_FALSE(motor_estop_latched());
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(60, true));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibit_reason(MOTOR_INHIBIT_ESTOP, true));
    TEST_ASSERT_TRUE(motor_estop_latched());
    uint8_t target = 99;
    motor_get_status(&target, NULL);
    TEST_ASSERT_EQUAL_UINT8(0, target);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_set_speed(20, true));
    /* Internal stops, e.g. the dead-man, must not release it. */
    (void)motor_set_speed(0, true);
    TEST_ASSERT_TRUE(motor_estop_latched());
    /* Neither do the other owners. */
    (void)motor_set_inhibited(true);
    (void)motor_set_inhibited(false);
    (void)motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, false);
    TEST_ASSERT_TRUE(motor_estop_latched());
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibit_reason(MOTOR_INHIBIT_ESTOP, false));
    TEST_ASSERT_FALSE(motor_is_inhibited());
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(20, true));
}

static void test_inhibit_owners_are_independent(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, true));
    TEST_ASSERT_TRUE(motor_is_inhibited());
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(false));
    TEST_ASSERT_TRUE(motor_is_inhibited());
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_set_speed(20, true));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibit_reason(MOTOR_INHIBIT_SAFETY, false));
    TEST_ASSERT_FALSE(motor_is_inhibited());
}

static void test_emergency_stop_coasts_and_rejects_stale_output(void)
{
    tick_speed(60, true, 1);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
    motor_emergency_stop();
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_1]);
    uint8_t applied = 255;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(0, applied);
    uint8_t target = 255;
    motor_get_status(&target, NULL);
    TEST_ASSERT_EQUAL_UINT8(0, target);
}

static void test_inhibit_coasts_immediately(void)
{
    tick_speed(60, true, 1);
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(true));
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_new_command_after_estop_restarts_motion(void)
{
    tick_speed(50, true, 1);
    motor_emergency_stop();
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(30, true));
    motor_tick();
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(30, applied);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
}

static void test_new_command_after_inhibit_release_restarts_motion(void)
{
    tick_speed(50, true, 1);
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(true));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(false));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(30, true));
    motor_tick();
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(30, applied);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
}

/* ---- ramp, direction, kickstart ------------------------------------- */

static void test_ramp_no_inertia(void)
{
    tick_speed(80, true, 1);
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(80, applied);
}

static void test_ramp_uses_cv3_and_cv4(void)
{
    g_cv[3] = 1;
    g_cv[4] = 1;
    tick_speed(20, true, 5);
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_TRUE(applied > 0U && applied < 20U);
    tick_speed(0, true, 5);
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_TRUE(applied < 20U);
}

static void test_reverse_uses_other_channel(void)
{
    g_cv[4] = 0;
    tick_speed(50, true, 1);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
    /* The bridge coasts for MOTOR_REVERSE_DEAD_TICKS before reversing. */
    tick_speed(50, false, 2);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_1]);
    tick_speed(50, false, 10);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_1] > 0U);
}

static void test_kickstart_boosts_and_releases(void)
{
    g_cv[65] = 255;
    tick_speed(50, true, 1);
    TEST_ASSERT_EQUAL_UINT32(1020U, mock_ledc_duty[LEDC_CHANNEL_0]);
    tick_speed(50, true, KICK_TICKS + 1U);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50), mock_ledc_duty[LEDC_CHANNEL_0]);
}

/* ---- BEMF validity and open-loop fallback --------------------------- */

static void test_zero_bemf_is_invalid_but_motor_keeps_running(void)
{
    g_adc_hook = zero_bemf_adc;
    tick_speed(50, true, 40);
    TEST_ASSERT_FALSE(s_bemf_valid);
    TEST_ASSERT_FALSE(s_bemf_acquired);
    TEST_ASSERT_TRUE(s_open_loop_fallback);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50), mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_FALSE(motor_is_inhibited());
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(50, applied);
}

static void test_factory_base_enables_bemf_sampling(void)
{
    /* With no stored curve the compiled factory base is active, so sampling
     * must run instead of silently falling back to open loop. */
    g_adc_hook = duty_bemf_adc;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_reload());
    tick_speed(50, true, 5);
    TEST_ASSERT_TRUE(g_coast_calls > 0U);
    TEST_ASSERT_TRUE(s_cal_valid);
}

static void test_valid_bemf_acquires_and_regulates(void)
{
    set_stored_curve();
    g_adc_hook = duty_bemf_adc;
    tick_speed(63, true, 6);
    TEST_ASSERT_TRUE(s_bemf_valid);
    TEST_ASSERT_TRUE(s_bemf_acquired);
    TEST_ASSERT_TRUE(s_last_pid_ok);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] >= speed_duty(63));
    TEST_ASSERT_FALSE(motor_is_inhibited());
}

static void test_feedback_loss_falls_back_without_stopping(void)
{
    set_stored_curve();
    g_adc_hook = duty_bemf_adc;
    tick_speed(63, true, 6);
    TEST_ASSERT_TRUE(s_bemf_acquired);
    g_adc_hook = zero_bemf_adc;
    for (unsigned i = 0; i < BEMF_LOSS_TICKS + 5U; ++i) motor_tick();
    TEST_ASSERT_FALSE(s_bemf_acquired);
    TEST_ASSERT_TRUE(s_open_loop_fallback);
    TEST_ASSERT_FALSE(motor_is_inhibited());
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(63, applied);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(63), mock_ledc_duty[LEDC_CHANNEL_0]);
}

/* The old "|| !s_bemf_valid" clause sampled every tick whenever BEMF was
 * invalid, doubling the coast loss with a 2 ms window. Sampling must stay on
 * the settle-window cadence and the reported average must show the real
 * effective duty. */
static void test_motor_runtime_invalid_bemf_keeps_sample_cadence(void)
{
    set_stored_curve();
    s_bemf_settle_us = 2000U;
    bemf_reset_tracking();
    g_adc_hook = zero_bemf_adc;
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(50U, true));
    uint32_t coast_before = g_coast_calls;
    for (unsigned i = 0U; i < 20U; ++i) motor_tick();
    uint32_t samples = g_coast_calls - coast_before;
    g_adc_hook = NULL;
    s_bemf_settle_us = BEMF_SETTLE_US;

    /* One 2 ms window per 20 ms, not per 10 ms tick. */
    TEST_ASSERT_EQUAL_UINT32(10U, samples);
    TEST_ASSERT_FALSE(s_bemf_acquired);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50U), s_last_duty_req);
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    /* 10 * 2 ms coast over 200 ms -> 90 % effective duty (404 -> 363.6). */
    TEST_ASSERT_EQUAL_UINT32(364U, d.duty_avg);
}

/* BEMF loss is declared in ticks, not samples: the 2 ms window samples every
 * 20 ms, so a sample-based counter would stretch the fallback to ~400 ms and
 * a 20 ms window to seconds. */
static void test_motor_bemf_loss_times_out_in_ticks(void)
{
    set_stored_curve();
    s_bemf_settle_us = 2000U;
    bemf_reset_tracking();
    g_adc_hook = duty_bemf_adc;
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(63U, true));
    for (unsigned i = 0U; i < 8U; ++i) motor_tick();
    TEST_ASSERT_TRUE(s_bemf_acquired);
    TEST_ASSERT_TRUE(s_bemf_valid);

    g_adc_hook = zero_bemf_adc;
    uint32_t coast_before = g_coast_calls;
    for (unsigned i = 0U; i < 5U; ++i) motor_tick();
    TEST_ASSERT_TRUE(s_bemf_acquired);
    unsigned ticks = 5U;
    while (s_bemf_acquired && ticks < BEMF_LOSS_TICKS + 10U) {
        motor_tick();
        ++ticks;
    }
    uint32_t samples = g_coast_calls - coast_before;
    g_adc_hook = NULL;
    s_bemf_settle_us = BEMF_SETTLE_US;

    TEST_ASSERT_FALSE(s_bemf_acquired);
    TEST_ASSERT_TRUE(ticks >= BEMF_LOSS_TICKS);
    TEST_ASSERT_TRUE(ticks <= BEMF_LOSS_TICKS + 2U);
    /* While invalid the cadence stays at half the tick rate (10 of 21), not
     * one window per tick. */
    TEST_ASSERT_TRUE(samples > 0U);
    TEST_ASSERT_TRUE(samples * 2U <= ticks + 1U);
    TEST_ASSERT_TRUE(samples * 2U + 2U >= ticks);
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_TRUE(d.open_loop_fallback);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(63U), d.duty);
}

static void test_bemf_above_ceiling_is_rejected(void)
{
    set_stored_curve();
    g_adc_hook = zero_bemf_adc;
    tick_speed(63, true, 5);
    g_adc_hook = NULL;
    mock_adc_raw[PIN_BEMF1 - 1] = 4090;
    mock_adc_raw[PIN_BEMF2 - 1] = 0;
    motor_tick();
    TEST_ASSERT_FALSE(s_bemf_valid);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(63), mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_saturated_rail_disables_correction_but_motor_runs(void)
{
    set_stored_curve();
    g_adc_hook = duty_bemf_adc;
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_rail_voltage_mv(3001));
    tick_speed(63, true, 6);
    TEST_ASSERT_FALSE(s_bemf_valid);
    TEST_ASSERT_TRUE(s_open_loop_fallback);
    TEST_ASSERT_FALSE(motor_is_inhibited());
    TEST_ASSERT_EQUAL_UINT32(speed_duty(63), mock_ledc_duty[LEDC_CHANNEL_0]);
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(63, applied);
}

static void test_diag_reports_terminal_voltages(void)
{
    set_stored_curve();
    g_adc_hook = NULL;
    mock_adc_raw[PIN_BEMF1 - 1] = mv_to_raw(100);
    mock_adc_raw[PIN_BEMF2 - 1] = 0;
    tick_speed(40, true, 2);
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(1000, d.rail_mv);
    TEST_ASSERT_EQUAL_UINT32(7296, d.rail_motor_mv);
    TEST_ASSERT_EQUAL_UINT32(d.bemf1_mv * 11820U / 1620U, d.bemf1_motor_mv);
    TEST_ASSERT_EQUAL_UINT32(0, d.bemf2_motor_mv);
}

/* ---- calibration ---------------------------------------------------- */

static void start_calibration_and_run(void)
{
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
}

static void test_auto_calibration_pwm_sweep(void)
{
    motor_set_rail_voltage_mv(2500);
    g_sweep_max_duty = 0;
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_FALSE(info.active);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_TRUE(info.count >= 2U);
    TEST_ASSERT_TRUE(info.count <= SETTINGS_BEMF_CAL_MAX_POINTS);
    TEST_ASSERT_EQUAL_UINT8(1, info.speed[0]);
    TEST_ASSERT_EQUAL_UINT8(126, info.speed[info.count - 1U]);
    for (uint8_t i = 1U; i < info.count; ++i) {
        TEST_ASSERT_TRUE(info.speed[i] > info.speed[i - 1U]);
        TEST_ASSERT_TRUE(info.frac[i] >= info.frac[i - 1U]);
    }
    TEST_ASSERT_TRUE(info.frac[info.count - 1U] >= 51U);
    TEST_ASSERT_TRUE(info.frac[info.count - 1U] > info.frac[0]);
    TEST_ASSERT_EQUAL_UINT8(25, info.profile.pwm_min_pct);
    TEST_ASSERT_EQUAL_UINT8(25, info.profile.pwm_start_pct);
    TEST_ASSERT_EQUAL_UINT8(95, info.profile.pwm_max_pct);
    TEST_ASSERT_EQUAL_UINT8(0, info.profile.ceiling_speed);
    TEST_ASSERT_TRUE(g_sweep_max_duty >= 970U);

    TEST_ASSERT_TRUE(g_cal.count >= 2U);
    TEST_ASSERT_EQUAL_UINT8(1, g_cal.speed[0]);
    TEST_ASSERT_EQUAL_UINT8(126, g_cal.speed[g_cal.count - 1U]);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_reload());
    motor_bemf_cal_info(&info);
    TEST_ASSERT_TRUE(info.valid);
    TEST_ASSERT_TRUE(info.count >= 2U);
}

/* CV5, CV6 and CV94 limit the drive, not the measured curve. */
static settings_bemf_duty_t calibrate_now(void)
{
    s_cal_task = NULL; /* the mock ran the previous task inside xTaskCreate() */
    motor_tick();
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    return s_cal_duty_last;
}

static void test_calibration_does_not_depend_on_speed_limits(void)
{
    settings_bemf_duty_t full = calibrate_now();
    g_cv[5] = 100;
    g_cv[6] = 50;
    settings_bemf_duty_t limited = calibrate_now();
    TEST_ASSERT_EQUAL_MEMORY(&full, &limited, sizeof(full));
    g_cv[5] = 255;
    g_cv[6] = 128;

    /* Nor does a 28-point table. */
    g_cv[29] |= 0x10U;
    for (uint8_t i = 0; i < 28U; ++i) g_cv[67U + i] = (uint8_t)(30U + i * 90U / 27U);
    settings_bemf_duty_t table = calibrate_now();
    TEST_ASSERT_EQUAL_MEMORY(&full, &table, sizeof(full));

    /* After the calibration the table still drives what it asks for, and the
     * PID target is the BEMF measured at that duty. */
    cal_duty_reload();
    TEST_ASSERT_TRUE(s_bemf_duty_valid);
    for (uint8_t speed = 4U; speed <= 126U; ++speed) {
        uint32_t asked = speed_duty(speed);
        TEST_ASSERT_UINT32_WITHIN(1U, asked,
            calibrated_duty_locked(speed, speed_duty(126U), 128U, (int32_t)asked));
        TEST_ASSERT_TRUE(s_bemf_target_scale <= 1.001f);
    }
}

static void test_auto_sweep_without_signal_fails(void)
{
    motor_set_rail_voltage_mv(2500);
    g_sweep_max_duty = 0;
    g_adc_hook = zero_sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_NO_RISE, info.reason);
    TEST_ASSERT_FALSE(info.stored);
    /* The sweep always runs to 95%, even with no BEMF. */
    TEST_ASSERT_TRUE(g_sweep_max_duty >= 970U);
}

static void test_zero_bemf_calibration_fails_but_keeps_old_curve(void)
{
    set_stored_curve();
    settings_bemf_cal_t before = g_cal;
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = zero_sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_NO_RISE, info.reason);
    TEST_ASSERT_EQUAL_UINT8(before.count, g_cal.count);
    TEST_ASSERT_TRUE(s_cal_valid);

    g_adc_hook = zero_bemf_adc;
    tick_speed(50, true, 5);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50), mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_FALSE(motor_is_inhibited());
}

static void test_calibration_rejects_coasting_motor(void)
{
    g_adc_hook = constant_bemf_adc;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_CURVE, info.reason);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_calibration_admission_requires_rest(void)
{
    tick_speed(40, true, 1);
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_cal_start_ex(&cfg));
    motor_emergency_stop();
    motor_tick();
    g_create_hook = capture_task;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    TEST_ASSERT_TRUE(motor_bemf_cal_active());
    cleanup_abandoned_calibration();
}

static void test_stop_cancels_calibration_and_coasts(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    TEST_ASSERT_TRUE(motor_bemf_cal_active());
    motor_set_speed(0, true);
    TEST_ASSERT_TRUE(s_cal_cancelled);
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_CANCELLED, info.result);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    cleanup_abandoned_calibration();
}

static void test_calibration_clear_restores_factory_curve(void)
{
    set_stored_curve();
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_clear());
    TEST_ASSERT_TRUE(s_cal_valid);
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_TRUE(info.valid);
    TEST_ASSERT_EQUAL_UINT8(BEMF_CAL_BASE.count, info.count);
    TEST_ASSERT_EQUAL_UINT8(BEMF_CAL_BASE.speed[0], info.speed[0]);
    TEST_ASSERT_EQUAL_UINT16(BEMF_CAL_BASE.frac[0], info.frac[0]);
}

static void test_flat_stored_curve_does_not_enable_closed_loop(void)
{
    memset(&g_cal, 0, sizeof(g_cal));
    g_cal.count = 2;
    g_cal.speed[0] = 12;
    g_cal.speed[1] = 126;
    g_cal.frac[0] = 400;
    g_cal.frac[1] = 410;
    g_cal_valid = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_reload());
    TEST_ASSERT_FALSE(s_cal_valid);
}

static void test_flat_sensor_calibration_fails_without_stopping_motor(void)
{
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = flat_when_spinning_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_CURVE, info.reason);
    /* A failed run must not destroy the active (factory) curve. */
    TEST_ASSERT_TRUE(s_cal_valid);

    tick_speed(50, true, 5);
    /* The factory curve stays active, so the PID may add a correction; the
     * important invariant is that a failed run never coasts the motor. */
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
    TEST_ASSERT_FALSE(motor_is_inhibited());
}

/* ---- BEMF check, diagnostics ---------------------------------------- */

static void test_bemf_check_static_only(void)
{
    g_adc_hook = zero_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_check(&out, false));
    TEST_ASSERT_TRUE(out.ok);
    TEST_ASSERT_TRUE(out.static_ok);
    TEST_ASSERT_FALSE(out.spin_ok);
}

static void test_bemf_check_detects_stuck_high(void)
{
    g_adc_hook = NULL;
    mock_adc_raw[PIN_BEMF1 - 1] = mv_to_raw(900);
    mock_adc_raw[PIN_BEMF2 - 1] = mv_to_raw(900);
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_STUCK_HIGH, out.reason);
}

static void test_bemf_check_spin_polarity(void)
{
    g_check_reads = 0;
    g_adc_hook = check_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_check(&out, true));
    TEST_ASSERT_TRUE(out.ok);
    TEST_ASSERT_TRUE(out.static_ok);
    TEST_ASSERT_TRUE(out.spin_ok);
    TEST_ASSERT_TRUE(out.polarity_ok);
}

/* The check ends in reverse, so a forward drive right after it waits. */
static void test_drive_after_bemf_check_waits(void)
{
    g_check_reads = 0;
    g_adc_hook = check_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_check(&out, true));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(100, true));
    for (unsigned i = 0; i <= MOTOR_REVERSE_DEAD_TICKS; ++i) {
        motor_tick();
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    }
    motor_tick();
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
}

static void test_bemf_check_inhibited(void)
{
    motor_set_inhibited(true);
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_INHIBITED, out.reason);
}

static void test_bemf_diagnostics_and_base_info(void)
{
    g_adc_hook = zero_bemf_adc;
    tick_speed(40, true, 2);
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(1000, d.rail_mv);
    TEST_ASSERT_TRUE(d.open_loop_fallback);

    motor_bemf_base_info_t base;
    motor_bemf_base_info(&base);
    TEST_ASSERT_EQUAL_UINT8(BEMF_CAL_BASE.count, base.count);

    uint16_t b1 = 0, b2 = 0, rail = 0;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_adc_dump_checked(&b1, &b2, &rail));
}

static void test_adc_dump_failure_is_reported(void)
{
    mock_adc_ok = 0;
    uint16_t b1 = 1, b2 = 1, rail = 1;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_adc_dump_checked(&b1, &b2, &rail));
    TEST_ASSERT_EQUAL_UINT16(0, b1);
}

static void test_heartbeat_not_updated_when_control_mutex_busy(void)
{
    int64_t before = motor_last_tick_us();
    mock_timer_now_us += 50000;
    mock_sem_take_fail = 1;
    motor_tick();
    mock_sem_take_fail = 0;
    /* A failed control-mutex take must leave the watchdog timestamp stale
     * so the safety task can still detect a stalled motor loop. */
    TEST_ASSERT_EQUAL_INT64(before, motor_last_tick_us());
}

static void test_bemf_toggle_resets_tracking(void)
{
    set_stored_curve();
    g_adc_hook = duty_bemf_adc;
    tick_speed(63, true, 6);
    TEST_ASSERT_TRUE(s_bemf_acquired);
    motor_set_bemf_enabled(false);
    motor_tick();
    TEST_ASSERT_FALSE(s_bemf_acquired);
    TEST_ASSERT_FALSE(motor_get_bemf_enabled());
    motor_set_bemf_enabled(true);
    TEST_ASSERT_TRUE(motor_get_bemf_enabled());
}

static void test_motor_task_runs_one_iteration(void)
{
    s_motor_iter_cap = 1;
    motor_task(NULL);
    s_motor_iter_cap = 0;
    TEST_ASSERT_TRUE(motor_last_tick_us() > 0);
}

static void test_motor_stop_helper(void)
{
    tick_speed(20, true, 1);
    (void)motor_set_speed(0, true);
    motor_tick();
    uint8_t applied = 255;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(0, applied);
}

static void test_consist_accel_decel_offsets(void)
{
    g_cv[19] = 1;
    g_cv[3] = 0;
    g_cv[4] = 0;
    g_cv[23] = 3;
    g_cv[24] = 4;
    tick_speed(30, true, 2);
    uint8_t applied = 0;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_TRUE(applied < 30U);
}

/* S-9.2.2: bit 7 of CV23/CV24 is a sign. */
static void test_consist_rate_is_signed(void)
{
    TEST_ASSERT_EQUAL_UINT8(5, consist_rate(10, 0x85));
    TEST_ASSERT_EQUAL_UINT8(15, consist_rate(10, 5));
    TEST_ASSERT_EQUAL_UINT8(0, consist_rate(3, 0x85));
    TEST_ASSERT_EQUAL_UINT8(255, consist_rate(200, 0x7F));
    g_cv[19] = 1;
    g_cv[4] = 5;
    g_cv[24] = 0x85; /* 5 - 5: stop at once */
    tick_speed(50, true, 1);
    tick_speed(0, true, 1);
    TEST_ASSERT_EQUAL_UINT8(0, s_applied_speed);
}

/* The rotor may still turn when a stop resets the control state. */
static void assert_reverse_waits(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(40, true));
    uint8_t idle = 0;
    while (idle < 20U) {
        motor_tick();
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_1]);
        if (mock_ledc_duty[LEDC_CHANNEL_0] != 0U) break;
        ++idle;
    }
    TEST_ASSERT_TRUE(idle >= MOTOR_REVERSE_DEAD_TICKS && idle < 20U);
}

static void test_reverse_pause_survives_stop_and_bench_test(void)
{
    tick_speed(40, false, MOTOR_REVERSE_DEAD_TICKS + 3U);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_1] > 0U);
    motor_emergency_stop();
    assert_reverse_waits();

    motor_emergency_stop();
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, false, 1000U));
    for (uint8_t i = 0; i <= MOTOR_REVERSE_DEAD_TICKS; ++i) motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_1]);
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(0U, true, 1U));
    assert_reverse_waits();
}

/* A stopped bench test restarted the other way: same pause. */
static void test_bench_restart_in_other_direction_waits(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, false, 1000U));
    for (uint8_t i = 0; i <= MOTOR_REVERSE_DEAD_TICKS; ++i) motor_tick();
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(0U, false, 1U));
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    for (uint8_t i = 0; i < MOTOR_REVERSE_DEAD_TICKS; ++i) {
        motor_tick();
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    }
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_reverse_ramp_finishes_on_other_channel(void)
{
    g_cv[4] = 1;
    tick_speed(20, true, 1);
    tick_speed(20, false, 30);
    uint8_t applied = 0;
    bool forward = true;
    motor_get_applied_speed(&applied, &forward);
    TEST_ASSERT_EQUAL_UINT8(20, applied);
    TEST_ASSERT_FALSE(forward);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_1] > 0U);
}

static void test_trim_cv66_and_zero(void)
{
    g_cv[66] = 64;
    tick_speed(50, true, 1);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50) * 64U / 128U,
                             mock_ledc_duty[LEDC_CHANNEL_0]);
    g_cv[66] = 0;
    tick_speed(50, true, 2);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_kickstart_table_base(void)
{
    g_cv[29] = 0x12U;
    g_cv[65] = 255;
    g_cv[94] = 200;
    tick_speed(50, true, 1);
    TEST_ASSERT_EQUAL_UINT32(800, mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_coast_read(void)
{
    g_adc_hook = zero_bemf_adc;
    uint16_t b1 = 99, b2 = 99;
    motor_bemf_coast_read(&b1, &b2);
    TEST_ASSERT_EQUAL_UINT16(0, b1);
    TEST_ASSERT_EQUAL_UINT16(0, b2);
}

static void test_coast_read_busy_is_ignored(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    uint16_t b1 = 99, b2 = 99;
    motor_bemf_coast_read(&b1, &b2);
    TEST_ASSERT_EQUAL_UINT16(0, b1);
    TEST_ASSERT_EQUAL_UINT16(0, b2);
    cleanup_abandoned_calibration();
}

static void test_curve_with_zero_and_flat_fill(void)
{
    memset(&g_cal, 0, sizeof(g_cal));
    g_cal.count = 3;
    g_cal.speed[0] = 0;
    g_cal.speed[1] = 12;
    g_cal.speed[2] = 100;
    g_cal.frac[0] = 0;
    g_cal.frac[1] = 100;
    g_cal.frac[2] = 700;
    g_cal_valid = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_reload());
    TEST_ASSERT_TRUE(s_cal_valid);
    TEST_ASSERT_EQUAL_UINT16(700, s_cal_frac_table[126]);
}

static void test_legacy_cal_start_uses_sweep(void)
{
    g_create_hook = capture_task;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start());
    g_create_hook = NULL;
    TEST_ASSERT_EQUAL_UINT8(19, s_cal_total);
    cleanup_abandoned_calibration();
}

static void test_cal_cancel_api(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_cancel());
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_CANCELLED, info.result);
    cleanup_abandoned_calibration();
}

static void test_cal_watchdog_timeout(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    s_cal_drive_active = true;
    s_cal_drive_deadline_us = esp_timer_get_time() - 1;
    motor_bemf_cal_watchdog();
    TEST_ASSERT_TRUE(s_cal_cancelled);
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_TIMEOUT, info.reason);
    cleanup_abandoned_calibration();
}

static void test_cal_clear_is_rejected_while_active(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_cal_clear());
    cleanup_abandoned_calibration();
}

static void test_cal_task_create_failure(void)
{
    mock_task_create_fail_after = mock_task_create_calls;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, motor_bemf_cal_start_ex(&cfg));
    mock_task_create_fail_after = -1;
    TEST_ASSERT_FALSE(motor_bemf_cal_active());
}

static void test_cal_sample_rail_failure(void)
{
    g_adc_hook = zero_bemf_adc;
    g_delay_hook = rail_zero_after_first_delays;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = refresh_rail;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_RAIL, info.reason);
}

static void test_cal_rest_check_low_rail(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_rail_voltage_mv(0));
    g_adc_hook = zero_bemf_adc;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_RAIL, info.reason);
}

static void test_cal_rest_check_adc_failure(void)
{
    mock_adc_ok = 0;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_ADC, info.reason);
}

static void test_cal_sample_adc_failure(void)
{
    g_adc_hook = zero_bemf_adc;
    g_delay_hook = adc_fail_after_first_delays;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = refresh_rail;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_ADC, info.reason);
}

static void test_cal_ceiling_saves_partial_curve(void)
{
    motor_set_rail_voltage_mv(1000);
    g_adc_hook = sweep_ceiling_adc;
    g_delay_hook = refresh_rail;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_TRUE(info.count >= 2U);
    TEST_ASSERT_EQUAL_UINT8(1, info.speed[0]);
    TEST_ASSERT_EQUAL_UINT8(126, info.speed[info.count - 1U]);
    for (uint8_t i = 1U; i < info.count; ++i) {
        TEST_ASSERT_TRUE(info.speed[i] > info.speed[i - 1U]);
        TEST_ASSERT_TRUE(info.frac[i] >= info.frac[i - 1U]);
    }
    TEST_ASSERT_EQUAL_UINT8(25, info.profile.pwm_max_pct);
    TEST_ASSERT_TRUE(info.profile.ceiling_speed > 0U);
}

static void test_cal_storage_failure(void)
{
    g_save_error = ESP_FAIL;
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_STORAGE, info.reason);
}

static void test_cal_apply_pid_writes_cv54_56(void)
{
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    cfg.apply_pid = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_TRUE(info.profile.pid_applied);
    TEST_ASSERT_TRUE(g_cv[54] != 128 || g_cv[55] != 60 || g_cv[56] != 32);
}

static void test_bemf_check_not_initialized(void)
{
    bool saved = s_init;
    s_init = false;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_BUSY, out.reason);
    s_init = saved;
}

static void test_bemf_check_control_timeout(void)
{
    mock_sem_take_fail = 1;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_CONTROL, out.reason);
    mock_sem_take_fail = 0;
}

static void test_bemf_check_low_rail_and_moving(void)
{
    motor_set_rail_voltage_mv(0);
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_RAIL, out.reason);
    motor_set_rail_voltage_mv(1000);
    tick_speed(40, true, 1);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_BUSY, out.reason);
}

static void test_bemf_check_static_differential(void)
{
    g_adc_hook = static_error_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_STATIC, out.reason);
}

static void test_bemf_check_spin_stuck_low(void)
{
    g_adc_hook = zero_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, true));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_STUCK_LOW, out.reason);
}

static void test_bemf_check_spin_ceiling(void)
{
    g_check_reads = 0;
    g_adc_hook = spin_ceiling_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, true));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_CEILING, out.reason);
}

static void test_bemf_check_spin_same_polarity(void)
{
    g_check_reads = 0;
    g_adc_hook = spin_same_polarity_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, true));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_POLARITY, out.reason);
}

static void test_bemf_check_adc_failure(void)
{
    mock_adc_ok = 0;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_ADC, out.reason);
}

static void test_motor_tick_during_calibration_does_not_drive(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    s_target_speed = 20;
    s_applied_speed = 10;
    s_kick_left = 3;
    s_kick_duty = 100;
    motor_tick();
    TEST_ASSERT_EQUAL_UINT8(20, s_applied_speed);
    TEST_ASSERT_EQUAL_UINT8(0, s_kick_left);
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    cleanup_abandoned_calibration();
}

static void test_kickstart_cancelled_by_stop(void)
{
    g_cv[65] = 255;
    tick_speed(50, true, 1);
    TEST_ASSERT_TRUE(s_kick_left > 0U);
    motor_set_speed(0, true);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT8(0, s_kick_left);
}

static void test_motor_task_two_iterations(void)
{
    s_motor_iter_cap = 2;
    motor_task(NULL);
    s_motor_iter_cap = 0;
    TEST_ASSERT_TRUE(motor_last_tick_us() > 0);
}

static void test_invalid_inhibit_reason(void)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_set_inhibit_reason((motor_inhibit_reason_t)99, true));
}

static void test_cal_info_and_diag_accept_null(void)
{
    motor_bemf_cal_info(NULL);
    motor_bemf_diag(NULL);
}

static void test_coast_read_without_adc(void)
{
    bool saved = s_bemf_adc_ready;
    s_bemf_adc_ready = false;
    uint16_t b1 = 9, b2 = 9;
    motor_bemf_coast_read(&b1, &b2);
    TEST_ASSERT_EQUAL_UINT16(0, b1);
    TEST_ASSERT_EQUAL_UINT16(0, b2);
    s_bemf_adc_ready = saved;
}

static void test_bemf_check_requires_adc(void)
{
    bool saved = s_bemf_adc_ready;
    s_bemf_adc_ready = false;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_ADC, out.reason);
    s_bemf_adc_ready = saved;
}

static void test_bemf_check_busy_during_calibration(void)
{
    g_create_hook = capture_task;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_check(&out, false));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_BUSY, out.reason);
    cleanup_abandoned_calibration();
}

static void test_bemf_check_spin_adc_failure(void)
{
    g_delay_hook = adc_fail_after_five_delays;
    g_adc_hook = zero_bemf_adc;
    motor_bemf_check_t out;
    TEST_ASSERT_EQUAL(ESP_FAIL, motor_bemf_check(&out, true));
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CHECK_ERR_ADC, out.reason);
    g_delay_hook = refresh_rail;
}

static void test_cal_apply_pid_write_failure_is_reported(void)
{
    g_cv_write_error = ESP_FAIL;
    motor_set_rail_voltage_mv(2500);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    cfg.apply_pid = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_start_ex(&cfg));
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_FALSE(info.profile.pid_applied);
}

/* Below the 20 kHz driver floor the timer drops to 10 kHz and the calibrated
 * duty is applied continuously (no more packets, no 8.2 % clamp). */
/* Below the 20 kHz driver floor the tick emits 8.2 % packets; the packet
 * density over time must match the requested average. */
static void test_low_duty_emits_packets(void)
{
    g_cv[2] = 10;  /* speed 2 base duty < MOTOR_PACKET_DUTY */
    const uint32_t base = speed_duty(2);
    TEST_ASSERT_TRUE(base > 0U);
    TEST_ASSERT_TRUE(base < MOTOR_PACKET_DUTY);
    tick_speed(2, true, 1);

    uint32_t sum = 0;
    uint32_t packets = 0;
    uint32_t other = 0;
    for (uint32_t i = 0; i < MOTOR_PACKET_DUTY; ++i) {
        motor_tick();
        uint32_t d = mock_ledc_duty[LEDC_CHANNEL_0];
        sum += d;
        if (d == MOTOR_PACKET_DUTY) {
            ++packets;
        } else if (d != 0U) {
            ++other;
        }
    }
    TEST_ASSERT_EQUAL_UINT32(0, other);
    TEST_ASSERT_EQUAL_UINT32(base * MOTOR_PACKET_DUTY, sum);
    TEST_ASSERT_EQUAL_UINT32(base, packets);

    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_TRUE(d.low_packet);
}

static void test_low_packets_reset_on_stop(void)
{
    g_cv[2] = 10;
    tick_speed(2, true, 2);
    (void)motor_set_speed(0, true);
    motor_tick();  /* applied == 0: accumulator reset */
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);

    motor_set_speed(2, true);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(MOTOR_PACKET_DUTY, mock_ledc_duty[LEDC_CHANNEL_0]);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0, mock_ledc_duty[LEDC_CHANNEL_0]);

    (void)motor_set_speed(0, true);
    motor_tick();
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_FALSE(d.low_packet);
}

/* MOTOR_PACKET_DUTY=84 is a measured value, not a tuned constant. Pin it and
 * its ~4.1 us high time so a casual edit cannot silently drop below the
 * DRV8870 input filter or change the verified crawl behaviour. Raising it
 * requires bench validation and updated comments in motor.c. */
static void test_packet_duty_margin_is_pinned(void)
{
    TEST_ASSERT_EQUAL_UINT32(84U, MOTOR_PACKET_DUTY);
    const uint32_t period_ns = 1000000000U / LEDC_FREQ_HZ;
    const uint32_t pulse_ns =
        (uint32_t)(((uint64_t)MOTOR_PACKET_DUTY * period_ns) / LEDC_MAX);
    /* Above the observed ~4.05 us turn-on threshold, below any unvalidated
     * increase. */
    TEST_ASSERT_TRUE(pulse_ns >= 4050U);
    TEST_ASSERT_TRUE(pulse_ns <= 4200U);
    /* One packet decision per 10 ms tick -> 100 Hz pulse bursts. */
    TEST_ASSERT_EQUAL_UINT32(10U, MOTOR_TICK_MS);
    TEST_ASSERT_EQUAL_UINT32(100U, 1000U / MOTOR_TICK_MS);
}

/* ---- added coverage tests ------------------------------------------- */

static void test_adc_config_channel_rejects_bad_gpio(void)
{
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, motor_adc_config_channel(0));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, motor_adc_config_channel(ADC1_GPIO_MAX + 1));
    TEST_ASSERT_EQUAL(ESP_OK, motor_adc_config_channel(ADC1_GPIO_MIN));
}

static void test_bemf_lock_without_mutex_fails(void)
{
    SemaphoreHandle_t saved = s_adc_mutex;
    s_adc_mutex = NULL;
    TEST_ASSERT_FALSE(motor_bemf_lock());
    motor_bemf_unlock();
    s_adc_mutex = saved;
}

static void test_bemf_sample_window_lock_timeout(void)
{
    s_bemf_adc_ready = true;
    mock_sem_take_fail = 1;
    TEST_ASSERT_FALSE(bemf_sample_window());
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, s_bemf_sample_error);
    mock_sem_take_fail = 0;
}

static void test_bemf_sample_window_settle_fallback(void)
{
    s_bemf_adc_ready = true;
    s_bemf_settle_us = 0;
    TEST_ASSERT_TRUE(bemf_sample_window());
    TEST_ASSERT_TRUE(mock_rom_delay_us_total >= BEMF_SETTLE_US);
    s_bemf_settle_us = BEMF_SETTLE_US;
}

static void test_bemf_sample_window_median_sort(void)
{
    g_median_idx = 0;
    g_adc_hook = median_probe_bemf_adc;
    TEST_ASSERT_TRUE(bemf_sample_window());
    g_adc_hook = NULL;
    TEST_ASSERT_EQUAL_UINT32((uint32_t)200U * MOTOR_ADC_FULL_SCALE_MV / MOTOR_ADC_MAX_RAW,
                             s_bemf1_mv);
    TEST_ASSERT_EQUAL_UINT32(s_bemf1_mv, s_bemf_mag_mv);
}

static void test_bemf_regulate_low_speed_warmup(void)
{
    set_stored_curve();
    s_bemf_acquired = true;
    s_bemf_valid = true;
    s_low_speed_warmup_ticks = 0;
    bool closed = true;
    uint32_t duty = bemf_regulate(200U, 10U, 1000U, &closed);
    TEST_ASSERT_EQUAL_UINT32(200U, duty);
    TEST_ASSERT_FALSE(closed);
    TEST_ASSERT_EQUAL_UINT16(1U, s_low_speed_warmup_ticks);
}

static void test_bemf_regulate_dt_clamp(void)
{
    set_stored_curve();
    s_bemf_acquired = true;
    s_bemf_valid = true;
    s_bemf_filtered = 0.0f;
    s_pid_integral = 0.0f;
    s_pid_prev_error = 0.0f;
    s_last_pid_us = 1000;
    mock_timer_now_us = 6000;
    bool closed = false;
    (void)bemf_regulate(512U, 63U, 1000U, &closed);
    TEST_ASSERT_TRUE(closed);
    TEST_ASSERT_EQUAL_INT64(6000, s_last_pid_us);
}

static void test_bemf_regulate_negative_integral_backcalc(void)
{
    set_stored_curve();
    s_bemf_acquired = true;
    s_bemf_valid = true;
    s_bemf_filtered = 2000.0f;
    s_pid_integral = -4000.0f;
    s_pid_prev_error = 0.0f;
    s_last_pid_us = 0;
    mock_timer_now_us = 0;
    bool closed = false;
    uint32_t duty = bemf_regulate(260U, 63U, 1000U, &closed);
    TEST_ASSERT_TRUE(closed);
    TEST_ASSERT_TRUE(s_pid_integral > -4000.0f);
    TEST_ASSERT_TRUE(s_pid_integral < 0.0f);
    TEST_ASSERT_TRUE(duty < 260U);
}

/* CV54..56 take effect while running; a new Ki keeps the output steady. */
static void test_pid_cvs_apply_without_reboot(void)
{
    tick_speed(63U, true, 1);
    float kp = s_pid_kp, kd = s_pid_kd;
    s_pid_integral = 1000.0f;
    float held = s_pid_ki * s_pid_integral;
    g_cv[54] = 255;
    g_cv[55] = 200;
    g_cv[56] = 255;
    refresh_pid();
    TEST_ASSERT_TRUE(s_pid_kp > kp);
    TEST_ASSERT_TRUE(s_pid_kd > kd);
    TEST_ASSERT_FLOAT_WITHIN(0.01f, held, s_pid_ki * s_pid_integral);

    g_cv[54] = 0;
    g_cv[55] = 0;
    tick_speed(63U, true, 1); /* the motor tick picks it up by itself */
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.10f, s_pid_kp);
    TEST_ASSERT_TRUE(s_pid_ki == 0.0f);
    TEST_ASSERT_TRUE(s_pid_integral == 0.0f);
}

static void test_calibrated_duty_curve_used_as_base(void)
{
    settings_bemf_duty_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.version = SETTINGS_BEMF_DUTY_VERSION;
    dc.count = 2U;
    dc.speed[0] = 1U;
    dc.speed[1] = 126U;
    dc.duty[0] = 100U;
    dc.duty[1] = 900U;
    TEST_ASSERT_EQUAL(ESP_OK, settings_bemf_duty_save(&dc));
    cal_duty_reload();
    TEST_ASSERT_TRUE(s_bemf_duty_valid);
    tick_speed(50U, true, 1);
    TEST_ASSERT_EQUAL_UINT32(s_bemf_duty_table[50], mock_ledc_duty[LEDC_CHANNEL_0]);
}

static void test_bemf_sample_failure_notes_loss(void)
{
    set_stored_curve();
    g_adc_hook = duty_bemf_adc;
    tick_speed(63U, true, 6);
    TEST_ASSERT_TRUE(s_bemf_acquired);
    s_bemf_valid = false;
    mock_adc_ok = 0;
    motor_tick();
    mock_adc_ok = 1;
    g_adc_hook = NULL;
    TEST_ASSERT_FALSE(s_bemf_valid);
    TEST_ASSERT_TRUE(s_bemf_loss_ticks >= 1U);
}

static void test_motor_task_realigns_after_long_tick(void)
{
    g_delay_hook = nudge_clock_forward;
    s_motor_iter_cap = 2U;
    motor_task(NULL);
    s_motor_iter_cap = 0U;
    g_delay_hook = refresh_rail;
    TEST_ASSERT_TRUE(motor_last_tick_us() > 0);
}

static void test_motor_init_control_mutex_failure(void)
{
    drop_motor_mutexes();
    g_mutex_create_calls = 0;
    g_mutex_create_fail_at = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, motor_init());
    g_mutex_create_fail_at = -1;
    TEST_ASSERT_FALSE(s_init);
    TEST_ASSERT_NULL(s_control_mutex);
    TEST_ASSERT_NULL(s_adc_mutex);
}

static void test_motor_init_adc_mutex_failure(void)
{
    drop_motor_mutexes();
    g_mutex_create_calls = 0;
    g_mutex_create_fail_at = 2;
    TEST_ASSERT_EQUAL(ESP_OK, motor_init());
    g_mutex_create_fail_at = -1;
    TEST_ASSERT_NOT_NULL(s_control_mutex);
    TEST_ASSERT_NULL(s_adc_mutex);
    TEST_ASSERT_FALSE(s_bemf_adc_ready);
    TEST_ASSERT_TRUE(s_init);
}

static void test_motor_init_adc_config_failure(void)
{
    drop_motor_mutexes();
    mock_adc_config_ok = 0;
    TEST_ASSERT_EQUAL(ESP_OK, motor_init());
    mock_adc_config_ok = 1;
    TEST_ASSERT_FALSE(s_bemf_adc_ready);
    TEST_ASSERT_TRUE(s_init);
}

static void test_motor_init_window_fallback(void)
{
    drop_motor_mutexes();
    g_bemf_window = 0;
    TEST_ASSERT_EQUAL(ESP_OK, motor_init());
    TEST_ASSERT_EQUAL_UINT16(BEMF_SETTLE_US, s_bemf_settle_us);
    TEST_ASSERT_TRUE(s_init);
}

static void test_motor_init_task_failure(void)
{
    drop_motor_mutexes();
    mock_task_create_ok = 0;
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, motor_init());
    mock_task_create_ok = 1;
    TEST_ASSERT_FALSE(s_init);
    TEST_ASSERT_NOT_NULL(s_control_mutex);
    TEST_ASSERT_NOT_NULL(s_adc_mutex);
}

static void test_motor_set_speed_clears_test_mode(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    TEST_ASSERT_TRUE(s_test_active);
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(20U, true));
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_EQUAL_UINT16(0U, s_test_duty);
    TEST_ASSERT_EQUAL_UINT8(20U, s_target_speed);
}

static void test_motor_is_moving_reports_target_or_applied(void)
{
    TEST_ASSERT_FALSE(motor_is_moving());
    tick_speed(10U, true, 1);
    TEST_ASSERT_TRUE(motor_is_moving());
    (void)motor_set_speed(0, true);
    motor_tick();
    TEST_ASSERT_FALSE(motor_is_moving());
}

/* A bench test drives the bridge while target/applied speed stay 0 (sound/UI
 * stay idle); motor_is_moving() must still report it so stopped-motor gates
 * reject conflicting config writes. */
static void test_motor_is_moving_covers_bench_test(void)
{
    TEST_ASSERT_FALSE(motor_is_moving());
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    TEST_ASSERT_TRUE(motor_is_moving());
    motor_tick();
    TEST_ASSERT_TRUE(motor_is_moving());
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);
    motor_emergency_stop();
    motor_tick();
    TEST_ASSERT_FALSE(motor_is_moving());
    TEST_ASSERT_FALSE(motor_test_info(NULL, NULL, NULL));
}

/* With BEMF control off, only the slow diagnostic window coasts the bridge
 * (5 x 1 ms per second). The reported average must include that 0.5 % loss
 * instead of echoing the requested duty. */
static void test_motor_runtime_duty_avg_includes_diag_coast(void)
{
    motor_set_bemf_enabled(false);
    s_bemf_diag_div = 0U;
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_speed(50U, true));
    for (unsigned i = 0U; i < 100U; ++i) motor_tick();
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(404U, d.duty);
    TEST_ASSERT_EQUAL_UINT32(402U, d.duty_avg); /* 404 * 0.995 = 401.98 -> 402 */
    TEST_ASSERT_EQUAL_UINT32(404U, s_last_duty_req);
    (void)motor_set_speed(0, true);
    motor_tick();
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(0U, d.duty_avg);
    motor_set_bemf_enabled(true);
}

static void test_motor_test_duty_validation(void)
{
    bool saved_init = s_init;
    s_init = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, motor_test_duty(100U, true, 100U));
    s_init = saved_init;

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, motor_test_duty(LEDC_MAX + 1U, true, 100U));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, motor_test_duty(100U, true, 0U));

    SemaphoreHandle_t saved_mutex = s_control_mutex;
    s_control_mutex = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_test_duty(100U, true, 100U));
    s_control_mutex = saved_mutex;

    mock_sem_take_fail = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_test_duty(100U, true, 100U));
    mock_sem_take_fail = 0;

    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_test_duty(100U, true, 100U));
    cleanup_abandoned_calibration();

    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(true));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_test_duty(100U, true, 100U));
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(false));

    s_sample_active = true;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_test_duty(100U, true, 100U));
    s_sample_active = false;

    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(0U, true, 100U));
    TEST_ASSERT_FALSE(s_test_active);
}

static void test_motor_test_mode_tick_drives_open_loop(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, false, 1000U));
    uint16_t duty = 0U;
    bool fwd = true;
    uint32_t left = 0U;
    TEST_ASSERT_TRUE(motor_test_info(&duty, &fwd, &left));
    TEST_ASSERT_EQUAL_UINT16(300U, duty);
    TEST_ASSERT_FALSE(fwd);
    TEST_ASSERT_TRUE(left > 0U && left <= 1000U);

    /* The other direction starts after the reversal dead time. */
    for (uint8_t i = 0; i < MOTOR_REVERSE_DEAD_TICKS; ++i) {
        motor_tick();
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_1]);
    }
    drive_telemetry_reset_locked();
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_1]);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT8(0U, s_applied_speed);
    TEST_ASSERT_EQUAL_UINT32(300U, s_last_duty_req);
    TEST_ASSERT_EQUAL_UINT32(300U, s_duty_avg_out);
    TEST_ASSERT_FALSE(s_low_packet_active);
    TEST_ASSERT_TRUE(motor_test_info(NULL, NULL, NULL));

    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 6000U));
    left = 0U;
    TEST_ASSERT_TRUE(motor_test_info(NULL, NULL, &left));
    TEST_ASSERT_TRUE(left <= MOTOR_TEST_MAX_MS);

    motor_emergency_stop();
    TEST_ASSERT_FALSE(s_test_active);
}

static void test_motor_test_duty_low_packets(void)
{
    motor_emergency_stop();
    motor_tick();
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(40U, true, 1000U));

    uint32_t sum = 0U;
    uint32_t packets = 0U;
    for (uint32_t i = 0U; i < MOTOR_PACKET_DUTY; ++i) {
        motor_tick();
        uint32_t d = mock_ledc_duty[LEDC_CHANNEL_0];
        sum += d;
        if (d == MOTOR_PACKET_DUTY) {
            ++packets;
        } else {
            TEST_ASSERT_EQUAL_UINT32(0U, d);
        }
    }
    TEST_ASSERT_EQUAL_UINT32(40U * MOTOR_PACKET_DUTY, sum);
    TEST_ASSERT_EQUAL_UINT32(40U, packets);
    TEST_ASSERT_TRUE(s_low_packet_active);
    motor_emergency_stop();
}

static void test_motor_test_mode_deadline_and_inhibit_stop(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    mock_timer_now_us = 100000;
    s_test_deadline_us = esp_timer_get_time() - 1;
    motor_tick();
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT8(0U, s_applied_speed);
    TEST_ASSERT_EQUAL_UINT8(0U, s_target_speed);

    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    s_inhibited = true;
    motor_tick();
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    s_inhibited = false;
}

/* dutyAvg must report the effective applied duty: the 200 ms BEMF sample
 * window costs real coast time while s_last_duty_req keeps the requested
 * value used by the BEMF plausibility envelope. */
static void test_motor_test_duty_average_reports_coast_loss(void)
{
    /* Default 1 ms window: 5 windows/s -> 0.5 % loss (300 -> 298.5 -> 299). */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 5000U));
    for (unsigned i = 0U; i < 100U; ++i) motor_tick();
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(300U, s_last_duty_req);
    TEST_ASSERT_EQUAL_UINT32(300U, d.duty);
    TEST_ASSERT_EQUAL_UINT32(299U, d.duty_avg);

    /* 5 ms window every 200 ms: 25 ms coast/s -> 2.5 % loss (300 -> 292.5). */
    s_bemf_settle_us = 5000U;
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 5000U));
    for (unsigned i = 0U; i < 100U; ++i) motor_tick();
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(300U, d.duty);
    TEST_ASSERT_EQUAL_UINT32(293U, d.duty_avg);
    TEST_ASSERT_EQUAL_UINT32(300U, s_last_duty_req);
    s_bemf_settle_us = BEMF_SETTLE_US;

    motor_emergency_stop();
    motor_tick();
    motor_bemf_diag(&d);
    TEST_ASSERT_EQUAL_UINT32(0U, d.duty_avg);
}

/* The coast is measured, not assumed: extra ADC/processing time beyond the
 * configured settle is charged against the effective duty as well. */
static void test_motor_test_duty_average_uses_measured_coast(void)
{
    g_coast_advance_us = 1500U; /* 1 ms settle + 0.5 ms ADC overhead */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 5000U));
    for (unsigned i = 0U; i < 100U; ++i) motor_tick();
    g_coast_advance_us = 0U;
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    /* 5 x 1.5 ms = 7.5 ms coast per second -> 300 * 0.9925 = 297.75 -> 298. */
    TEST_ASSERT_EQUAL_UINT32(298U, d.duty_avg);
    TEST_ASSERT_EQUAL_UINT32(300U, s_last_duty_req);
    motor_emergency_stop();
}

/* Expiry, duty=0, emergency and inhibit must drop both the low-packet active
 * flag and the partial accumulator, so the next drive starts clean. */
static void test_motor_test_duty_low_packet_state_cleared(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(40U, true, 1000U));
    motor_tick();
    TEST_ASSERT_TRUE(s_low_packet_active);
    TEST_ASSERT_EQUAL_UINT16(40U, s_low_packet_acc);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);

    s_test_deadline_us = esp_timer_get_time() - 1;
    motor_tick();
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_FALSE(s_low_packet_active);
    TEST_ASSERT_EQUAL_UINT16(0U, s_low_packet_acc);
    motor_bemf_diag_t d;
    motor_bemf_diag(&d);
    TEST_ASSERT_FALSE(d.low_packet);
    TEST_ASSERT_EQUAL_UINT32(0U, d.duty_avg);

    /* A fresh low-duty test starts with an empty accumulator: 40+40 < 84,
     * so the first two ticks emit nothing and the third emits the packet. */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(40U, true, 1000U));
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT16(40U, s_low_packet_acc);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT16(80U, s_low_packet_acc);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(MOTOR_PACKET_DUTY, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT16(36U, s_low_packet_acc);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT16(76U, s_low_packet_acc);
    TEST_ASSERT_TRUE(s_low_packet_active);

    /* duty=0 clears the state immediately, before the tick runs. */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(0U, true, 100U));
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_FALSE(s_low_packet_active);
    TEST_ASSERT_EQUAL_UINT16(0U, s_low_packet_acc);
    motor_bemf_diag(&d);
    TEST_ASSERT_FALSE(d.low_packet);
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);

    /* Emergency stop clears the packet telemetry before the next tick. */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(40U, true, 1000U));
    motor_tick();
    TEST_ASSERT_TRUE(s_low_packet_active);
    motor_emergency_stop();
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_FALSE(s_low_packet_active);
    TEST_ASSERT_EQUAL_UINT16(0U, s_low_packet_acc);

    /* Inhibit clears it too. */
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(40U, true, 1000U));
    motor_tick();
    TEST_ASSERT_TRUE(s_low_packet_active);
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(true));
    TEST_ASSERT_FALSE(s_test_active);
    TEST_ASSERT_FALSE(s_low_packet_active);
    TEST_ASSERT_EQUAL_UINT16(0U, s_low_packet_acc);
    TEST_ASSERT_EQUAL(ESP_OK, motor_set_inhibited(false));
    motor_tick();
}

/* Starting a bench test must not swallow a queued stop that the tick has not
 * consumed yet: the tick still performs control_reset() and then drives the
 * test. */
static void test_motor_test_duty_preserves_pending_stop(void)
{
    set_stored_curve();
    s_pid_integral = 1234.0f;
    s_applied_speed = 40U;
    s_stop_requested = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    TEST_ASSERT_TRUE(s_stop_requested);
    TEST_ASSERT_TRUE(s_test_active);
    motor_tick();
    TEST_ASSERT_FALSE(s_stop_requested);
    TEST_ASSERT_TRUE(s_test_active);
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL_UINT8(0U, s_applied_speed);
    TEST_ASSERT_TRUE(s_pid_integral == 0.0f);
    TEST_ASSERT_EQUAL_UINT32(300U, s_last_duty_req);

    /* duty=0 keeps a queued stop as well and consumes it on the next tick. */
    s_pid_integral = 777.0f;
    s_stop_requested = true;
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(0U, true, 100U));
    TEST_ASSERT_TRUE(s_stop_requested);
    motor_tick();
    TEST_ASSERT_FALSE(s_stop_requested);
    TEST_ASSERT_TRUE(s_pid_integral == 0.0f);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    motor_emergency_stop();
}

static void test_motor_tick_snapshot_failure_stops(void)
{
    g_snapshot_error = ESP_FAIL;
    motor_tick();
    g_snapshot_error = ESP_OK;
    uint8_t applied = 9U;
    motor_get_applied_speed(&applied, NULL);
    TEST_ASSERT_EQUAL_UINT8(0U, applied);
    TEST_ASSERT_EQUAL_UINT8(0U, s_target_speed);
    TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_TRUE(s_stop_requested);
}

static void test_cal_drive_control_timeout(void)
{
    mock_sem_take_fail = 1;
    TEST_ASSERT_FALSE(cal_drive(s_output_generation, 100U, true));
    mock_sem_take_fail = 0;
}

static void test_cal_sample_limit_control_error(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    uint32_t gen = s_output_generation;
    uint16_t frac = 0U;
    mock_sem_take_fail = 1;
    TEST_ASSERT_EQUAL(CAL_SAMPLE_FAIL,
                      cal_sample_limit(gen, 200U, true, BEMF_CEILING, &frac));
    mock_sem_take_fail = 0;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_CONTROL, info.reason);
    cleanup_abandoned_calibration();
}

static void test_cal_sample_limit_adc_error(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    uint32_t gen = s_output_generation;
    uint16_t frac = 0U;
    mock_adc_ok = 0;
    TEST_ASSERT_EQUAL(CAL_SAMPLE_FAIL,
                      cal_sample_limit(gen, 200U, true, BEMF_CEILING, &frac));
    mock_adc_ok = 1;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_ADC, info.reason);
    cleanup_abandoned_calibration();
}

static void test_cal_window_probe_drive_failure(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    motor_bemf_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    mock_sem_take_fail = 1;
    TEST_ASSERT_FALSE(cal_window_probe(s_output_generation, &prof));
    mock_sem_take_fail = 0;
    cleanup_abandoned_calibration();
}

static void test_cal_window_probe_picks_stable_plateau(void)
{
    motor_set_rail_voltage_mv(1000U);
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    motor_bemf_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    g_adc_hook = window_specific_bemf_adc;
    TEST_ASSERT_TRUE(cal_window_probe(s_output_generation, &prof));
    g_adc_hook = NULL;
    TEST_ASSERT_EQUAL_UINT8(MOTOR_BEMF_CAL_WINDOW_STEPS, prof.window_count);
    TEST_ASSERT_TRUE(prof.window_frac[0] < prof.window_frac[1]);
    TEST_ASSERT_EQUAL_UINT16(500U, prof.optimal_us);
    cleanup_abandoned_calibration();
}

static void test_cal_sweep_starts_from_cv2_hint(void)
{
    g_cv[2] = 220U;
    motor_set_rail_voltage_mv(2500U);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = refresh_rail;
    g_adc_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_EQUAL_UINT8(86U, info.profile.pwm_start_pct);
    TEST_ASSERT_TRUE(info.count >= 2U);
}

static void test_cal_sweep_curve_ends_at_full_speed(void)
{
    g_cv[5] = 200U;
    motor_set_rail_voltage_mv(2500U);
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = refresh_rail;
    g_adc_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_EQUAL_UINT8(126U, info.speed[info.count - 1U]);
}

static void test_cal_sweep_downsamples_to_max_points(void)
{
    motor_set_rail_voltage_mv(2500U);
    g_adc_hook = rising_sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = refresh_rail;
    g_adc_hook = NULL;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_EQUAL_UINT8(SETTINGS_BEMF_CAL_MAX_POINTS, info.count);
    TEST_ASSERT_EQUAL_UINT8(126U, info.speed[info.count - 1U]);
}

static void test_cal_finish_rejects_invalid_curve(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    uint32_t gen = s_output_generation;
    settings_bemf_cal_t cal;
    memset(&cal, 0, sizeof(cal));
    cal.count = 1U;
    cal.speed[0] = 1U;
    cal.frac[0] = 100U;
    motor_bemf_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    cal_finish(gen, &cal, true, &prof, false);

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_FAILED, info.result);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_CURVE, info.reason);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, info.error_code);
    cleanup_abandoned_calibration();
}

static void test_cal_finish_incomplete_reason(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    uint32_t gen = s_output_generation;
    settings_bemf_cal_t cal;
    memset(&cal, 0, sizeof(cal));
    motor_bemf_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    cal_finish(gen, &cal, false, &prof, false);
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_NO_RISE, info.reason);
    cleanup_abandoned_calibration();

    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    gen = s_output_generation;
    cal.count = 2U;
    cal.speed[0] = 1U;
    cal.speed[1] = 126U;
    cal.frac[0] = 100U;
    cal.frac[1] = 800U;
    cal_finish(gen, &cal, false, &prof, false);
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_ERR_CURVE, info.reason);
    cleanup_abandoned_calibration();
}

static void test_cal_finish_missing_duty_and_use_save_error(void)
{
    set_stored_curve();
    settings_bemf_cal_t cal = g_cal;
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    uint32_t gen = s_output_generation;
    s_cal_duty_last_valid = false;
    g_bemf_use_save_error = ESP_FAIL;
    motor_bemf_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    cal_finish(gen, &cal, true, &prof, false);
    g_bemf_use_save_error = ESP_OK;

    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_TRUE(s_cal_valid);
    cleanup_abandoned_calibration();
}

static void test_cal_start_control_timeout(void)
{
    motor_bemf_cal_config_t cfg;
    motor_bemf_cal_default_config(&cfg);
    mock_sem_take_fail = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, motor_bemf_cal_start_ex(&cfg));
    mock_sem_take_fail = 0;
}

static void test_cal_log_copy_limits(void)
{
    s_cal_log_count = 3U;
    for (unsigned i = 0U; i < 3U; ++i) {
        memset(&s_cal_log[i], 0, sizeof(s_cal_log[i]));
        s_cal_log[i].step = (uint8_t)(i + 1U);
    }
    motor_bemf_cal_step_log_t out[4];
    memset(out, 0, sizeof(out));
    TEST_ASSERT_EQUAL_UINT32(2U, (uint32_t)motor_bemf_cal_log_copy(out, 2U));
    TEST_ASSERT_EQUAL_UINT8(2U, out[1].step);
    TEST_ASSERT_EQUAL_UINT32(3U, (uint32_t)motor_bemf_cal_log_copy(out, 4U));
    TEST_ASSERT_EQUAL_UINT8(3U, out[2].step);
    TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)motor_bemf_cal_log_copy(NULL, 4U));
    TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)motor_bemf_cal_log_copy(out, 0U));
    s_cal_log_count = 0U;
}

static void test_cal_clear_duty_error_is_logged(void)
{
    g_bemf_duty_clear_error = ESP_FAIL;
    TEST_ASSERT_EQUAL(ESP_OK, motor_bemf_cal_clear());
    g_bemf_duty_clear_error = ESP_OK;
    TEST_ASSERT_TRUE(s_cal_valid);
}

static void test_bemf_diag_control_timeout(void)
{
    motor_bemf_diag_t d;
    memset(&d, 0xAA, sizeof(d));
    mock_sem_take_fail = 1;
    motor_bemf_diag(&d);
    mock_sem_take_fail = 0;
    TEST_ASSERT_EQUAL_UINT32(0U, d.rail_mv);
    TEST_ASSERT_EQUAL_UINT32(0U, d.duty);
}

static void test_wave_capture_argument_validation(void)
{
    motor_bemf_wave_point_t pts[4];
    uint16_t count = 7U;
    uint32_t duty = 0U;
    bool fwd = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_bemf_wave_capture(20U, 1U, NULL, 4U, &count, &duty, &fwd));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_bemf_wave_capture(20U, 1U, pts, 4U, NULL, &duty, &fwd));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_bemf_wave_capture(20U, 1U, pts, 0U, &count, &duty, &fwd));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_bemf_wave_capture(19U, 1U, pts, 4U, &count, &duty, &fwd));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      motor_bemf_wave_capture(20U, 0U, pts, 4U, &count, &duty, &fwd));

    bool saved_ready = s_bemf_adc_ready;
    s_bemf_adc_ready = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      motor_bemf_wave_capture(20U, 1U, pts, 4U, &count, &duty, &fwd));
    s_bemf_adc_ready = saved_ready;

    SemaphoreHandle_t saved_mutex = s_control_mutex;
    s_control_mutex = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      motor_bemf_wave_capture(20U, 1U, pts, 4U, &count, &duty, &fwd));
    s_control_mutex = saved_mutex;

    mock_sem_take_fail = 1;
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT,
                      motor_bemf_wave_capture(20U, 1U, pts, 4U, &count, &duty, &fwd));
    mock_sem_take_fail = 0;
}

static void test_wave_capture_busy_during_calibration(void)
{
    g_create_hook = capture_task;
    start_calibration_and_run();
    g_create_hook = NULL;
    motor_bemf_wave_point_t pts[2];
    uint16_t count = 0U;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      motor_bemf_wave_capture(20U, 1U, pts, 2U, &count, NULL, NULL));
    TEST_ASSERT_EQUAL_UINT16(0U, count);
    cleanup_abandoned_calibration();
}

static void test_wave_capture_samples_and_restores_drive(void)
{
    tick_speed(30U, true, 1);
    uint32_t expected_duty = s_last_duty;
    g_adc_hook = NULL;
    mock_adc_raw[PIN_BEMF1 - 1] = 2048;
    mock_adc_raw[PIN_BEMF2 - 1] = 0;

    motor_bemf_wave_point_t pts[6];
    uint16_t count = 0U;
    uint32_t duty = 0U;
    bool fwd = false;
    TEST_ASSERT_EQUAL(ESP_OK,
                      motor_bemf_wave_capture(20U, 1U, pts, 5U, &count, &duty, &fwd));
    TEST_ASSERT_EQUAL_UINT16(5U, count);
    TEST_ASSERT_EQUAL_UINT32(expected_duty, duty);
    TEST_ASSERT_TRUE(fwd);
    TEST_ASSERT_FALSE(s_sample_active);
    TEST_ASSERT_EQUAL_UINT32(expected_duty, mock_ledc_duty[LEDC_CHANNEL_0]);
    for (uint16_t i = 0U; i < count; ++i) {
        TEST_ASSERT_EQUAL_UINT16((uint16_t)((uint32_t)2048U * MOTOR_ADC_FULL_SCALE_MV /
                                            MOTOR_ADC_MAX_RAW),
                                 pts[i].b1_mv);
        TEST_ASSERT_EQUAL_UINT16(0U, pts[i].b2_mv);
    }
}

static void test_wave_capture_reports_no_samples(void)
{
    g_adc_hook = slow_failing_adc;
    mock_adc_ok = 0;
    motor_bemf_wave_point_t pts[4];
    uint16_t count = 7U;
    uint32_t duty = 0U;
    bool fwd = false;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      motor_bemf_wave_capture(20U, 1U, pts, 4U, &count, &duty, &fwd));
    mock_adc_ok = 1;
    g_adc_hook = NULL;
    TEST_ASSERT_EQUAL_UINT16(0U, count);
    TEST_ASSERT_FALSE(s_sample_active);
}

/* Diagnostic bridge capture must not steal the bridge from an active bench
 * test (web_bemf_api also rejects it via motor_is_moving()). */
static void test_bridge_capture_busy_during_bench_test(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 1000U));
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);

    uint16_t b1 = 99U, b2 = 99U;
    motor_bemf_coast_read(&b1, &b2);
    TEST_ASSERT_EQUAL_UINT16(0U, b1);
    TEST_ASSERT_EQUAL_UINT16(0U, b2);
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);

    motor_bemf_wave_point_t pts[2];
    uint16_t count = 7U;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      motor_bemf_wave_capture(20U, 1U, pts, 2U, &count, NULL, NULL));
    TEST_ASSERT_EQUAL_UINT16(0U, count);
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_TRUE(s_test_active);
    motor_emergency_stop();
}

/* ---- audit 2026-12-24 regressions ----------------------------------- */

static void test_no_nvs_write_inside_critical_section(void)
{
    motor_set_rail_voltage_mv(2500);
    g_sweep_max_duty = 0;
    g_adc_hook = sweep_bemf_adc;
    g_delay_hook = sweep_rail_refresh;
    g_create_hook = run_task_now;
    start_calibration_and_run();
    g_create_hook = NULL;
    g_delay_hook = NULL;
    motor_bemf_cal_info_t info;
    motor_bemf_cal_info(&info);
    TEST_ASSERT_EQUAL(MOTOR_BEMF_CAL_SUCCEEDED, info.result);
    TEST_ASSERT_TRUE(g_nvs_writes > 0U);
    TEST_ASSERT_EQUAL_INT(0, g_critical_depth);
    TEST_ASSERT_EQUAL_UINT32(0, g_nvs_in_critical);
}

/* The sweep table replaces the speed curve, but must not lift user limits. */
static void load_full_range_duty_table(void)
{
    settings_bemf_duty_t dc;
    memset(&dc, 0, sizeof(dc));
    dc.version = SETTINGS_BEMF_DUTY_VERSION;
    dc.count = 2U;
    dc.speed[0] = 1U;
    dc.speed[1] = 126U;
    dc.duty[0] = 100U;
    dc.duty[1] = 970U;
    TEST_ASSERT_EQUAL(ESP_OK, settings_bemf_duty_save(&dc));
    cal_duty_reload();
    TEST_ASSERT_TRUE(s_bemf_duty_valid);
}

static void test_calibrated_duty_respects_cv5_limit(void)
{
    g_cv[5] = 100;
    load_full_range_duty_table();
    tick_speed(126U, true, 1);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] > 0U);
    TEST_ASSERT_TRUE(mock_ledc_duty[LEDC_CHANNEL_0] <= speed_duty(126U));
}

static void test_calibrated_duty_respects_cv66_trim(void)
{
    load_full_range_duty_table();
    g_cv[66] = 64;
    tick_speed(50U, true, 1);
    TEST_ASSERT_UINT32_WITHIN(1U, s_bemf_duty_table[50] / 2U,
                              mock_ledc_duty[LEDC_CHANNEL_0]);
}

/* CV5 rescales the throttle: every step still changes the speed. */
static void test_calibrated_cv5_keeps_full_throttle_range(void)
{
    load_full_range_duty_table();
    tick_speed(63U, true, 1);
    TEST_ASSERT_EQUAL_UINT32(s_bemf_duty_table[63], mock_ledc_duty[LEDC_CHANNEL_0]);
    g_cv[5] = 150;
    g_cv[6] = 75;
    uint32_t previous = 0;
    for (uint8_t speed = 1U; speed <= 126U; ++speed) {
        uint32_t duty = calibrated_duty_locked(speed, speed_duty(126U), 128U, -1);
        TEST_ASSERT_TRUE(duty > previous);
        previous = duty;
    }
    TEST_ASSERT_EQUAL_UINT32(600U, previous);
    /* A limit below the calibrated minimum still wins. */
    TEST_ASSERT_EQUAL_UINT32(60U, calibrated_duty_locked(126U, 60U, 128U, -1));
}

static void test_calibrated_duty_respects_cv95_trim(void)
{
    load_full_range_duty_table();
    g_cv[95] = 64;
    tick_speed(50U, false, MOTOR_REVERSE_DEAD_TICKS + 3U);
    TEST_ASSERT_UINT32_WITHIN(1U, s_bemf_duty_table[50] / 2U,
                              mock_ledc_duty[LEDC_CHANNEL_1]);
    tick_speed(0U, false, 1);
    tick_speed(50U, true, MOTOR_REVERSE_DEAD_TICKS + 3U);
    TEST_ASSERT_EQUAL_UINT32(s_bemf_duty_table[50], mock_ledc_duty[LEDC_CHANNEL_0]);
}

/* A motor that reaches exactly the BEMF belonging to the new duty is on target:
 * the regulator must not push it back to the untrimmed or unlimited speed. */
static void test_calibrated_pid_target_follows_cv5_and_trim(void)
{
    load_full_range_duty_table();
    s_bemf_enabled = true;
    s_bemf_acquired = true;
    s_bemf_valid = true;
    for (unsigned i = 0; i < 2U; ++i) {
        uint32_t vmax = i == 0U ? 600U : LEDC_MAX;
        uint8_t trim = i == 0U ? 128U : 80U;
        uint32_t base = calibrated_duty_locked(126U, vmax, trim, -1);
        float frac = notch_lerp(s_cal_frac_table, duty_table_pos((float)base)) / 1024.0f;
        TEST_ASSERT_TRUE(frac < (float)s_cal_frac_table[126] / 1024.0f * 0.9f);
        s_bemf_filtered = frac * 1000.0f;
        s_pid_integral = s_last_corr = s_pid_prev_error = 0.0f;
        s_bemf_deadband = false;
        bool closed = false;
        TEST_ASSERT_UINT32_WITHIN(1U, base, bemf_regulate(base, 126U, 1000U, &closed));
        TEST_ASSERT_TRUE(closed);
    }
    /* Above 100 % the target rises too, but never past the measurable ceiling. */
    (void)calibrated_duty_locked(50U, LEDC_MAX, 160U, -1);
    TEST_ASSERT_TRUE(s_bemf_target_scale > 1.0f);
    TEST_ASSERT_EQUAL_UINT32(LEDC_MAX, calibrated_duty_locked(126U, LEDC_MAX, 255U, -1));
    TEST_ASSERT_TRUE(s_bemf_target_scale * (float)s_cal_frac_table[126] <= 1024.0f);
    TEST_ASSERT_EQUAL_UINT32(0U, calibrated_duty_locked(50U, LEDC_MAX, 0U, -1));
}

/* Same rule with the built-in BEMF curve, i.e. without a stored calibration. */
static void test_builtin_curve_pid_target_follows_cv5_and_trim(void)
{
    TEST_ASSERT_FALSE(s_bemf_duty_valid);
    tick_speed(100U, true, 1);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, s_bemf_target_scale);
    uint32_t full = speed_duty(100U);

    g_cv[66] = 96;
    tick_speed(100U, true, 1);
    TEST_ASSERT_EQUAL_FLOAT(0.75f, s_bemf_target_scale);
    g_cv[66] = 128;

    g_cv[5] = 150;
    tick_speed(100U, true, 1);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, (float)speed_duty(100U) / (float)full,
                             s_bemf_target_scale);
    TEST_ASSERT_TRUE(s_bemf_target_scale < 0.95f);

    /* On target at the reduced speed: the regulator adds nothing. */
    uint32_t base = speed_duty(100U);
    s_bemf_enabled = s_bemf_acquired = s_bemf_valid = true;
    s_bemf_filtered = (float)s_cal_frac_table[100] / 1024.0f * s_bemf_target_scale * 1000.0f;
    s_pid_integral = s_last_corr = s_pid_prev_error = 0.0f;
    s_bemf_deadband = false;
    bool closed = false;
    TEST_ASSERT_EQUAL_UINT32(base, bemf_regulate(base, 100U, 1000U, &closed));
    TEST_ASSERT_TRUE(closed);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, s_bemf_filtered, s_last_target);
    g_cv[5] = 255;

    g_cv[95] = 64;
    tick_speed(100U, false, MOTOR_REVERSE_DEAD_TICKS + 3U);
    TEST_ASSERT_EQUAL_FLOAT(0.5f, s_bemf_target_scale);
}

static void test_builtin_curve_target_limits(void)
{
    /* CV2/CV6 shape the open-loop curve only, as before. */
    g_cv[2] = 60;
    g_cv[6] = 90;
    TEST_ASSERT_EQUAL_FLOAT(1.0f, curve_target_scale(40U, 128U));
    TEST_ASSERT_EQUAL_FLOAT(1.0f, curve_target_scale(126U, 128U));
    /* More than 100 %: the target stays measurable. */
    TEST_ASSERT_TRUE(curve_target_scale(50U, 160U) > 1.0f);
    TEST_ASSERT_TRUE(curve_target_scale(126U, 255U) * (float)s_cal_frac_table[126] <=
                     fmaxf((float)s_cal_frac_table[126], BEMF_CEILING * 1024.0f) + 0.5f);
    /* 28-point table: its top entry CV94 is the speed limit. */
    g_cv[29] |= 0x10U;
    g_cv[94] = 51;
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 0.2f, curve_target_scale(60U, 128U));
    g_cv[94] = 0;
    TEST_ASSERT_EQUAL_FLOAT(1.0f, curve_target_scale(60U, 128U));
}

static void test_no_kickstart_on_reversal(void)
{
    g_cv[65] = 255;
    tick_speed(50, true, KICK_TICKS + 2U);
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50), mock_ledc_duty[LEDC_CHANNEL_0]);
    uint32_t peak = 0;
    for (unsigned i = 0; i < 20U; ++i) {
        tick_speed(50, false, 1);
        if (mock_ledc_duty[LEDC_CHANNEL_1] > peak) peak = mock_ledc_duty[LEDC_CHANNEL_1];
    }
    TEST_ASSERT_EQUAL_UINT32(speed_duty(50), peak);
}

/* A slow CV3 ramp keeps speed 0 for several ticks after the dead time. */
static void test_no_kickstart_on_reversal_with_ramp(void)
{
    g_cv[65] = 255;
    tick_speed(50, true, KICK_TICKS + 2U);
    g_cv[3] = 5;
    uint32_t peak = 0;
    for (unsigned i = 0; i < 60U; ++i) {
        tick_speed(50, false, 1);
        if (mock_ledc_duty[LEDC_CHANNEL_1] > peak) peak = mock_ledc_duty[LEDC_CHANNEL_1];
    }
    TEST_ASSERT_TRUE(peak > 0U);
    TEST_ASSERT_TRUE(peak <= speed_duty(50));
}

/* From a real standstill the kick still works in either direction. */
static void test_kickstart_kept_when_starting_backwards_from_rest(void)
{
    g_cv[65] = 255;
    tick_speed(50, true, KICK_TICKS + 2U);
    tick_speed(0, true, 5);
    uint32_t peak = 0;
    for (unsigned i = 0; i < 20U; ++i) {
        tick_speed(50, false, 1);
        if (mock_ledc_duty[LEDC_CHANNEL_1] > peak) peak = mock_ledc_duty[LEDC_CHANNEL_1];
    }
    TEST_ASSERT_TRUE(peak > speed_duty(50));
}

static void test_bench_reversal_has_dead_time(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, true, 5000U));
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_0]);
    TEST_ASSERT_EQUAL(ESP_OK, motor_test_duty(300U, false, 5000U));
    for (unsigned i = 0; i < MOTOR_REVERSE_DEAD_TICKS; ++i) {
        motor_tick();
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_0]);
        TEST_ASSERT_EQUAL_UINT32(0U, mock_ledc_duty[LEDC_CHANNEL_1]);
    }
    motor_tick();
    TEST_ASSERT_EQUAL_UINT32(300U, mock_ledc_duty[LEDC_CHANNEL_1]);
}

static unsigned g_adc_reads;
static void count_adc_reads(int ch) { (void)ch; ++g_adc_reads; }

/* motor_bemf_check() owns the ADC and the bridge between its own windows. */
static void test_tick_does_not_sample_during_bemf_check(void)
{
    g_adc_reads = 0;
    g_adc_hook = count_adc_reads;
    s_bemf_check_active = true;
    for (unsigned i = 0; i < 120U; ++i) motor_tick();
    s_bemf_check_active = false;
    TEST_ASSERT_EQUAL_UINT32(0, g_adc_reads);
    for (unsigned i = 0; i < 120U; ++i) motor_tick();
    TEST_ASSERT_TRUE(g_adc_reads > 0U);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_speed_duty_zero);
    RUN_TEST(test_speed_duty_low_end_is_monotonic);
    RUN_TEST(test_speed_duty_linear_curve);
    RUN_TEST(test_speed_duty_table_branch);
    RUN_TEST(test_speed_duty_table_non_monotonic_no_wrap);
    RUN_TEST(test_speed_duty_vhigh_zero);
    RUN_TEST(test_boot_safe_drives_both_inputs_low);
    RUN_TEST(test_estop_latch_blocks_motion_until_released);
    RUN_TEST(test_inhibit_owners_are_independent);
    RUN_TEST(test_emergency_stop_coasts_and_rejects_stale_output);
    RUN_TEST(test_inhibit_coasts_immediately);
    RUN_TEST(test_new_command_after_estop_restarts_motion);
    RUN_TEST(test_new_command_after_inhibit_release_restarts_motion);
    RUN_TEST(test_ramp_no_inertia);
    RUN_TEST(test_ramp_uses_cv3_and_cv4);
    RUN_TEST(test_reverse_uses_other_channel);
    RUN_TEST(test_kickstart_boosts_and_releases);
    RUN_TEST(test_zero_bemf_is_invalid_but_motor_keeps_running);
    RUN_TEST(test_factory_base_enables_bemf_sampling);
    RUN_TEST(test_valid_bemf_acquires_and_regulates);
    RUN_TEST(test_feedback_loss_falls_back_without_stopping);
    RUN_TEST(test_motor_runtime_invalid_bemf_keeps_sample_cadence);
    RUN_TEST(test_motor_bemf_loss_times_out_in_ticks);
    RUN_TEST(test_bemf_above_ceiling_is_rejected);
    RUN_TEST(test_saturated_rail_disables_correction_but_motor_runs);
    RUN_TEST(test_diag_reports_terminal_voltages);
    RUN_TEST(test_auto_calibration_pwm_sweep);
    RUN_TEST(test_auto_sweep_without_signal_fails);
    RUN_TEST(test_zero_bemf_calibration_fails_but_keeps_old_curve);
    RUN_TEST(test_calibration_rejects_coasting_motor);
    RUN_TEST(test_calibration_admission_requires_rest);
    RUN_TEST(test_stop_cancels_calibration_and_coasts);
    RUN_TEST(test_calibration_clear_restores_factory_curve);
    RUN_TEST(test_flat_stored_curve_does_not_enable_closed_loop);
    RUN_TEST(test_flat_sensor_calibration_fails_without_stopping_motor);
    RUN_TEST(test_bemf_check_static_only);
    RUN_TEST(test_bemf_check_detects_stuck_high);
    RUN_TEST(test_bemf_check_spin_polarity);
    RUN_TEST(test_drive_after_bemf_check_waits);
    RUN_TEST(test_bemf_check_inhibited);
    RUN_TEST(test_bemf_diagnostics_and_base_info);
    RUN_TEST(test_adc_dump_failure_is_reported);
    RUN_TEST(test_heartbeat_not_updated_when_control_mutex_busy);
    RUN_TEST(test_bemf_toggle_resets_tracking);
    RUN_TEST(test_motor_task_runs_one_iteration);
    RUN_TEST(test_motor_stop_helper);
    RUN_TEST(test_consist_accel_decel_offsets);
    RUN_TEST(test_reverse_ramp_finishes_on_other_channel);
    RUN_TEST(test_consist_rate_is_signed);
    RUN_TEST(test_reverse_pause_survives_stop_and_bench_test);
    RUN_TEST(test_bench_restart_in_other_direction_waits);
    RUN_TEST(test_speed_table_steps_match_their_cvs);
    RUN_TEST(test_cv5_cv6_one_is_not_used);
    RUN_TEST(test_calibration_does_not_depend_on_speed_limits);
    RUN_TEST(test_trim_cv66_and_zero);
    RUN_TEST(test_kickstart_table_base);
    RUN_TEST(test_coast_read);
    RUN_TEST(test_coast_read_busy_is_ignored);
    RUN_TEST(test_curve_with_zero_and_flat_fill);
    RUN_TEST(test_legacy_cal_start_uses_sweep);
    RUN_TEST(test_cal_cancel_api);
    RUN_TEST(test_cal_watchdog_timeout);
    RUN_TEST(test_cal_clear_is_rejected_while_active);
    RUN_TEST(test_cal_task_create_failure);
    RUN_TEST(test_cal_sample_rail_failure);
    RUN_TEST(test_cal_rest_check_low_rail);
    RUN_TEST(test_cal_rest_check_adc_failure);
    RUN_TEST(test_cal_sample_adc_failure);
    RUN_TEST(test_cal_ceiling_saves_partial_curve);
    RUN_TEST(test_cal_storage_failure);
    RUN_TEST(test_cal_apply_pid_writes_cv54_56);
    RUN_TEST(test_bemf_check_not_initialized);
    RUN_TEST(test_bemf_check_control_timeout);
    RUN_TEST(test_bemf_check_low_rail_and_moving);
    RUN_TEST(test_bemf_check_static_differential);
    RUN_TEST(test_bemf_check_spin_stuck_low);
    RUN_TEST(test_bemf_check_spin_ceiling);
    RUN_TEST(test_bemf_check_spin_same_polarity);
    RUN_TEST(test_bemf_check_adc_failure);
    RUN_TEST(test_motor_tick_during_calibration_does_not_drive);
    RUN_TEST(test_kickstart_cancelled_by_stop);
    RUN_TEST(test_motor_task_two_iterations);
    RUN_TEST(test_invalid_inhibit_reason);
    RUN_TEST(test_cal_info_and_diag_accept_null);
    RUN_TEST(test_coast_read_without_adc);
    RUN_TEST(test_bemf_check_requires_adc);
    RUN_TEST(test_bemf_check_busy_during_calibration);
    RUN_TEST(test_bemf_check_spin_adc_failure);
    RUN_TEST(test_cal_apply_pid_write_failure_is_reported);
    RUN_TEST(test_low_duty_emits_packets);
    RUN_TEST(test_low_packets_reset_on_stop);
    RUN_TEST(test_packet_duty_margin_is_pinned);
    RUN_TEST(test_adc_config_channel_rejects_bad_gpio);
    RUN_TEST(test_bemf_lock_without_mutex_fails);
    RUN_TEST(test_bemf_sample_window_lock_timeout);
    RUN_TEST(test_bemf_sample_window_settle_fallback);
    RUN_TEST(test_bemf_sample_window_median_sort);
    RUN_TEST(test_bemf_regulate_low_speed_warmup);
    RUN_TEST(test_bemf_regulate_dt_clamp);
    RUN_TEST(test_bemf_regulate_negative_integral_backcalc);
    RUN_TEST(test_pid_cvs_apply_without_reboot);
    RUN_TEST(test_calibrated_duty_curve_used_as_base);
    RUN_TEST(test_bemf_sample_failure_notes_loss);
    RUN_TEST(test_motor_task_realigns_after_long_tick);
    RUN_TEST(test_motor_init_control_mutex_failure);
    RUN_TEST(test_motor_init_adc_mutex_failure);
    RUN_TEST(test_motor_init_adc_config_failure);
    RUN_TEST(test_motor_init_window_fallback);
    RUN_TEST(test_motor_init_task_failure);
    RUN_TEST(test_motor_set_speed_clears_test_mode);
    RUN_TEST(test_motor_is_moving_reports_target_or_applied);
    RUN_TEST(test_motor_is_moving_covers_bench_test);
    RUN_TEST(test_motor_runtime_duty_avg_includes_diag_coast);
    RUN_TEST(test_motor_test_duty_validation);
    RUN_TEST(test_motor_test_mode_tick_drives_open_loop);
    RUN_TEST(test_motor_test_duty_low_packets);
    RUN_TEST(test_motor_test_mode_deadline_and_inhibit_stop);
    RUN_TEST(test_motor_test_duty_average_reports_coast_loss);
    RUN_TEST(test_motor_test_duty_average_uses_measured_coast);
    RUN_TEST(test_motor_test_duty_low_packet_state_cleared);
    RUN_TEST(test_motor_test_duty_preserves_pending_stop);
    RUN_TEST(test_motor_tick_snapshot_failure_stops);
    RUN_TEST(test_cal_drive_control_timeout);
    RUN_TEST(test_cal_sample_limit_control_error);
    RUN_TEST(test_cal_sample_limit_adc_error);
    RUN_TEST(test_cal_window_probe_drive_failure);
    RUN_TEST(test_cal_window_probe_picks_stable_plateau);
    RUN_TEST(test_cal_sweep_starts_from_cv2_hint);
    RUN_TEST(test_cal_sweep_curve_ends_at_full_speed);
    RUN_TEST(test_cal_sweep_downsamples_to_max_points);
    RUN_TEST(test_cal_finish_rejects_invalid_curve);
    RUN_TEST(test_cal_finish_incomplete_reason);
    RUN_TEST(test_cal_finish_missing_duty_and_use_save_error);
    RUN_TEST(test_cal_start_control_timeout);
    RUN_TEST(test_cal_log_copy_limits);
    RUN_TEST(test_cal_clear_duty_error_is_logged);
    RUN_TEST(test_bemf_diag_control_timeout);
    RUN_TEST(test_wave_capture_argument_validation);
    RUN_TEST(test_wave_capture_busy_during_calibration);
    RUN_TEST(test_wave_capture_samples_and_restores_drive);
    RUN_TEST(test_wave_capture_reports_no_samples);
    RUN_TEST(test_bridge_capture_busy_during_bench_test);
    RUN_TEST(test_no_nvs_write_inside_critical_section);
    RUN_TEST(test_calibrated_duty_respects_cv5_limit);
    RUN_TEST(test_calibrated_duty_respects_cv66_trim);
    RUN_TEST(test_calibrated_cv5_keeps_full_throttle_range);
    RUN_TEST(test_calibrated_duty_respects_cv95_trim);
    RUN_TEST(test_calibrated_pid_target_follows_cv5_and_trim);
    RUN_TEST(test_builtin_curve_pid_target_follows_cv5_and_trim);
    RUN_TEST(test_builtin_curve_target_limits);
    RUN_TEST(test_no_kickstart_on_reversal);
    RUN_TEST(test_no_kickstart_on_reversal_with_ramp);
    RUN_TEST(test_kickstart_kept_when_starting_backwards_from_rest);
    RUN_TEST(test_bench_reversal_has_dead_time);
    RUN_TEST(test_tick_does_not_sample_during_bemf_check);
    return UNITY_END();
}
