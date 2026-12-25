#ifndef MOTOR_H
#define MOTOR_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t motor_init(void);
/* Drive the H-bridge inputs into a non-driving state (coast) as early as
 * possible — before the slow storage/NVS init. From reset until motor_init()
 * IN1/IN2 are inputs, so a DRV8870 without external pull-downs can briefly
 * drive the motor; calling this at the start of app_main prevents that. */
void motor_boot_safe(void);
esp_err_t motor_set_speed(uint8_t speed128, bool forward);
/* Fail-safe stop: drive the bridge off immediately from any task, even if the
 * motor task is stuck. Use for resets / emergency stops instead of motor_set_speed(0)
 * when the stop must not depend on the motor task running. */
void motor_emergency_stop(void);
/* Persistent startup/maintenance gate. Boot defaults to inhibited. Setting
 * true immediately coasts, clears the command and cancels calibration without
 * waiting for the control task. Release only after safety is ready; false never
 * restores an old command. Nonzero speed/calibration requests are rejected. */
esp_err_t motor_set_inhibited(bool inhibited);
typedef enum {
    MOTOR_INHIBIT_CONTROL = 1U,
    MOTOR_INHIBIT_SAFETY = 2U,
    MOTOR_INHIBIT_DCC_TIMEOUT = 4U,
    /* Emergency stop from the web page. Held until the active throttle is set
     * to zero; kept in RAM only, so a power cycle clears it. */
    MOTOR_INHIBIT_ESTOP = 8U,
} motor_inhibit_reason_t;
/* Independent owners cannot clear another owner's inhibit. */
esp_err_t motor_set_inhibit_reason(motor_inhibit_reason_t reason, bool inhibited);
/* Bench test: drive a raw PWM duty for a bounded time. The motor task applies
 * it open-loop (bypassing the speed curve and PID), keeps sampling BEMF for
 * diagnostics, and stops automatically at the deadline. Returns
 * ESP_ERR_INVALID_ARG for out-of-range values and ESP_ERR_INVALID_STATE when
 * inhibited, calibrating, or the sensor check owns the bridge. */
#define MOTOR_TEST_MAX_MS 5000U
esp_err_t motor_test_duty(uint16_t duty, bool forward, uint32_t duration_ms);
bool motor_test_info(uint16_t *out_duty, bool *out_forward, uint32_t *out_left_ms);

/* True while any inhibit owner (CONTROL, SAFETY, DCC_TIMEOUT, ESTOP) is active.
 * BEMF feedback is advisory: losing it disables the correction but never sets
 * an inhibit and never coasts a moving motor. */
bool motor_is_inhibited(void);
/* True while MOTOR_INHIBIT_ESTOP is held. */
bool motor_estop_latched(void);
/* Timestamp (us) of the last completed motor tick (0 before the first tick). */
int64_t motor_last_tick_us(void);
void motor_get_status(uint8_t *out_speed128, bool *out_forward);
/* Actual ramped output (not the target): what the motor is doing right now.
 * The sound engine follows this so transitions match the real motion. */
void motor_get_applied_speed(uint8_t *out_speed128, bool *out_forward);
/* True when the motor is commanded to move (target), still moving (applied),
 * or an active bench test owns the bridge (target/applied stay zero then).
 * Used by web write gates so a decelerating loco or a bench drive is not
 * reconfigured. */
bool motor_is_moving(void);

/* Rail sense voltage (divider mV) fed by the track task; used for the BEMF
 * speed target and freewheel-clamp rejection. Closed-loop/calibration accepts
 * only adequate publications younger than 100 ms. */
esp_err_t motor_set_rail_voltage_mv(uint32_t rail_mv);

/* Serialize ADC1 between the track task (rail sense) and the motor task
 * (BEMF sampling window). Call unlock ONLY when lock returned true. */
bool motor_bemf_lock(void);
void motor_bemf_unlock(void);

/* Shared ADC1 (adc_oneshot) used by the BEMF sampling and the track rail
 * sense. Configure a channel (12-bit, 12 dB) before reading. Reads return -1
 * when the ADC unit or channel is unavailable. */
esp_err_t motor_adc_config_channel(int gpio_num);
int motor_adc_read_raw(int gpio_num);

/* BEMF calibration: runs the motor without load through a PWM sweep,
 * measures the back-EMF (as a fraction of the rail voltage) at each step and
 * stores the curve in NVS. Afterwards the PID targets the calibrated curve so
 * the no-load RPM is held even under load. */
#define MOTOR_BEMF_CAL_MAX_POINTS 16
#define MOTOR_BEMF_CAL_WINDOW_STEPS 7

typedef enum {
    MOTOR_BEMF_CAL_IDLE,
    MOTOR_BEMF_CAL_RUNNING,
    MOTOR_BEMF_CAL_SAVING,
    MOTOR_BEMF_CAL_SUCCEEDED,
    MOTOR_BEMF_CAL_CANCELLED,
    MOTOR_BEMF_CAL_FAILED,
} motor_bemf_cal_state_t;

/* Calibration is a single PWM sweep from the CV2 crawl duty (at least 5%)
 * to 95% in 5% steps, 2 s per step; first valid BEMF is the low anchor
 * (speed 1) and 95% is the top. The stored curve is a smoothed, monotonic
 * multi-point curve (up to 16 points), anchored at speeds 1 and 126. */
typedef enum {
    MOTOR_BEMF_MODE_AUTO = 0,
} motor_bemf_cal_mode_t;

typedef struct {
    bool apply_pid;          /* apply the recommended Kp/Ki/Kd after success */
} motor_bemf_cal_config_t;

typedef enum {
    MOTOR_BEMF_CAL_ERR_NONE,
    MOTOR_BEMF_CAL_ERR_ADC,
    MOTOR_BEMF_CAL_ERR_RAIL,
    MOTOR_BEMF_CAL_ERR_TIMEOUT,
    MOTOR_BEMF_CAL_ERR_CONTROL,
    MOTOR_BEMF_CAL_ERR_CURVE,
    MOTOR_BEMF_CAL_ERR_STORAGE,
    MOTOR_BEMF_CAL_ERR_START,
    MOTOR_BEMF_CAL_ERR_SENSOR,   /* static sensor / window / polarity preflight */
    MOTOR_BEMF_CAL_ERR_NO_RISE,  /* no movement found up to the probe ceiling */
} motor_bemf_cal_error_t;

/* Calibration phases. The run executes PREFLIGHT (rest check), CURVE (the PWM
 * sweep) and SAVING. A failure keeps the phase where it stopped. */
typedef enum {
    MOTOR_BEMF_CAL_PHASE_IDLE = 0,
    MOTOR_BEMF_CAL_PHASE_PREFLIGHT,
    MOTOR_BEMF_CAL_PHASE_WINDOW,
    MOTOR_BEMF_CAL_PHASE_CURVE,
    MOTOR_BEMF_CAL_PHASE_SAVING,
} motor_bemf_cal_phase_t;

/* Result of the last calibration run. The suggested PID gains are derived
 * from the measured plant slope and settle time; they are informational
 * unless motor_bemf_cal_config_t.apply_pid was set. */
typedef struct {
    uint8_t mode;             /* motor_bemf_cal_mode_t */
    uint8_t phase;            /* motor_bemf_cal_phase_t */
    uint8_t planned_points;   /* points the planner aimed for */
    uint8_t measured_points;  /* successful rotating points */
    uint8_t stalled_points;   /* points that did not rotate */
    uint8_t ceiling_speed;     /* first speed above the measurement ceiling, 0=none */
    uint8_t first_move_speed;  /* lowest successful ladder speed */
    uint16_t first_frac;       /* BEMF at first_move_speed, x1024 */
    uint16_t optimal_us;       /* active PWM-off sample window */
    uint16_t dwell_ms;         /* configured dwell per measured point */
    bool sensor_ok;            /* at least one point produced a valid BEMF */
    uint16_t settle_ms_avg;    /* average accepted settle time */
    uint16_t plant_gain_x1000; /* mV per duty count (x1000) */
    uint16_t kp_x100;          /* suggested Kp x100 */
    uint16_t ki_x1000;         /* suggested Ki x1000 */
    uint16_t kd_x100;          /* suggested Kd x100 */
    uint8_t quality;           /* average sample quality, 0..100 */
    bool pid_applied;          /* suggested gains were written to CV54..56 */
    uint8_t pwm_min_pct;       /* AUTO sweep: first PWM step with BEMF signal */
    uint8_t pwm_start_pct;     /* AUTO sweep: open-loop speed-1 PWM (min - 10%) */
    uint8_t pwm_max_pct;       /* AUTO sweep: highest PWM step with BEMF signal */
    /* Adaptive settle-window probe: BEMF measured at CAL probe duty for each
     * candidate PWM-off delay. The smallest stable delay is selected and
     * persisted as the runtime sampling window. */
    uint8_t window_count;
    uint16_t window_us[MOTOR_BEMF_CAL_WINDOW_STEPS];
    uint16_t window_frac[MOTOR_BEMF_CAL_WINDOW_STEPS]; /* rail fraction * 1024 */
} motor_bemf_profile_t;

typedef struct {
    bool active;      /* calibration running */
    uint8_t phase;    /* motor_bemf_cal_phase_t */
    uint8_t step;     /* current step while active (1-based) */
    uint8_t total;    /* total steps for this run */
    uint8_t count;    /* measured points (current run or stored) */
    uint8_t speed[MOTOR_BEMF_CAL_MAX_POINTS];
    uint16_t frac[MOTOR_BEMF_CAL_MAX_POINTS]; /* rail fraction * 1024 */
    bool valid;       /* a usable calibrated curve is loaded */
    bool stored;      /* the curve came from a stored calibration, not the base */
    uint32_t run_id;  /* nonzero per admitted run; clear preserves this ID */
    motor_bemf_cal_state_t result;
    motor_bemf_cal_error_t reason;
    esp_err_t error_code;
    motor_bemf_profile_t profile;
} motor_bemf_cal_info_t;

/* Per-step calibration log (one entry per sweep step). */
#define MOTOR_BEMF_CAL_LOG_MAX 24
#define MOTOR_BEMF_CAL_STEP_OK 0
#define MOTOR_BEMF_CAL_STEP_NO_SIGNAL 1
#define MOTOR_BEMF_CAL_STEP_CEILING 2

typedef struct {
    uint8_t step;       /* 1-based sweep step */
    uint8_t speed;      /* curve notch whose base duty is closest */
    uint8_t quality;    /* 0..100 spread-based */
    uint8_t state;      /* MOTOR_BEMF_CAL_STEP_* */
    uint16_t duty;      /* raw PWM 0..1023 */
    uint16_t rail_mv;   /* motor-domain rail */
    uint16_t b1_mv;     /* divider-domain BEMF1 */
    uint16_t b2_mv;     /* divider-domain BEMF2 */
    uint16_t diff_mv;   /* divider-domain |B1-B2| */
    uint16_t frac;      /* diff / rail * 1024 */
} motor_bemf_cal_step_log_t;

/* Copy the log (oldest first). Returns the number of entries copied. */
size_t motor_bemf_cal_log_copy(motor_bemf_cal_step_log_t *out, size_t max);

esp_err_t motor_bemf_cal_start(void);
/* Fill a configuration with AUTO defaults (5% PWM sweep, 2 s per step). */
void motor_bemf_cal_default_config(motor_bemf_cal_config_t *cfg);
/* Start a calibration. The PWM sweep is the only algorithm; `apply_pid`
 * optionally writes the recommended Kp/Ki/Kd. */
esp_err_t motor_bemf_cal_start_ex(const motor_bemf_cal_config_t *cfg);
/* Independent 10 ms safety caller: no mutex, ADC, NVS, allocation or waits.
 * Coasts when the worker-only 100 ms drive lease expires. */
void motor_bemf_cal_watchdog(void);
/* Nonblocking, idempotent; inactive cancellation never stops normal motion.
 * The active reservation survives cancellation/failure until worker cleanup. */
esp_err_t motor_bemf_cal_cancel(void);
/* True while an admitted calibration owns the bridge (including the bounded
 * cleanup window after a cancel/failure). DCC speed packets must not be
 * forwarded to motor_set_speed() during this time: a repeating speed-0 packet
 * would otherwise cancel the calibration immediately. */
bool motor_bemf_cal_active(void);
void motor_bemf_cal_info(motor_bemf_cal_info_t *info);
esp_err_t motor_bemf_cal_clear(void);
/* Re-read the stored calibration and apply it. If none is stored, the
 * compiled factory base curve is applied. */
esp_err_t motor_bemf_cal_reload(void);

/* Enable/disable closed-loop BEMF regulation. When disabled the motor runs
 * open-loop on the speed-curve PWM only: no coast sampling window and no PID
 * correction. Useful when the back-EMF measurement is unreliable or the motor
 * is not the one the calibration curve was taken with. The value is loaded
 * from settings at motor_init(); the caller persists changes with
 * settings_bemf_use_save(). */
void motor_set_bemf_enabled(bool enabled);
bool motor_get_bemf_enabled(void);
/* Measurement acceptance ceiling, fraction of rail. Default is the 0.85
 * rail-clamp heuristic, not a physical freewheel detector. Targets never exceed
 * this ceiling and are additionally bounded by the per-step open-loop duty.
 * The value is fixed at build time; increase it only from measured hardware
 * data. */


/* Raw BEMF measurement diagnostics for debugging the calibration / PID. */
typedef struct {
    uint32_t rail_mv;              /* divider-domain (ADC pin) mV */
    uint32_t bemf1_mv;             /* divider-domain (ADC pin) mV */
    uint32_t bemf2_mv;             /* divider-domain (ADC pin) mV */
    uint32_t bemf_filtered_mv;     /* divider-domain (ADC pin) mV */
    uint32_t bemf_mag_mv;          /* divider-domain differential |B1-B2| */
    uint32_t rail_motor_mv;        /* actual rail, reconstructed with 10.2k/1.62k */
    uint32_t bemf1_motor_mv;       /* actual MOTOR+ voltage at BEMF1 */
    uint32_t bemf2_motor_mv;       /* actual MOTOR- voltage at BEMF2 */
    uint32_t bemf_mag_motor_mv;    /* actual differential BEMF at the sensor */
    uint32_t bemf_filtered_motor_mv;
    bool sample_ok;                /* last coast sample read succeeded */
    bool bemf_valid;
    bool cal_valid;
    bool cal_active;
    uint8_t cal_step;
    uint8_t applied_speed;
    uint32_t duty;
    uint32_t duty_avg;        /* effective applied average (~1 s, includes coast/packet) */
    int32_t error;
    int32_t integral;
    int32_t corr;
    bool pid_ok;
    bool bemf_acquired;       /* valid feedback was seen during this motion */
    bool open_loop_fallback;  /* driving from the speed curve, not the PID */
    uint16_t window_us;       /* active PWM-off settle window */
    int32_t target;
    bool low_packet;          /* duty below 8 % is emitted as packets */
} motor_bemf_diag_t;
void motor_bemf_diag(motor_bemf_diag_t *d);

/* BEMF sensor verification.
 *
 * The static part coasts the bridge and samples both terminals three times,
 * verifying a near-zero differential and rejecting stuck/high or saturated
 * nodes. With spin=true it additionally drives the motor open-loop for 200 ms
 * forward and 200 ms reverse, coasts and samples each direction to verify a
 * rising signal and opposite polarity. `optimal_us` reports the active
 * PWM-off settle window; the check does not sweep or store it.
 *
 * The spin check is explicit and bounded; the caller must release the motor
 * inhibit first. Returns ESP_OK only when out->ok is true, ESP_ERR_INVALID_ARG
 * for a NULL result, ESP_ERR_INVALID_STATE when the motor is busy/inhibited/
 * not at rest, and ESP_FAIL when the check completed but failed
 * (out->reason explains it). A static-only success leaves spin_ok false. */
typedef enum {
    MOTOR_BEMF_CHECK_OK = 0,
    MOTOR_BEMF_CHECK_ERR_BUSY,
    MOTOR_BEMF_CHECK_ERR_INHIBITED,
    MOTOR_BEMF_CHECK_ERR_CONTROL,
    MOTOR_BEMF_CHECK_ERR_RAIL,
    MOTOR_BEMF_CHECK_ERR_ADC,
    MOTOR_BEMF_CHECK_ERR_STUCK_LOW,
    MOTOR_BEMF_CHECK_ERR_STUCK_HIGH,
    MOTOR_BEMF_CHECK_ERR_STATIC,
    MOTOR_BEMF_CHECK_ERR_NOISE,
    MOTOR_BEMF_CHECK_ERR_NO_RISE,
    MOTOR_BEMF_CHECK_ERR_CEILING,
    MOTOR_BEMF_CHECK_ERR_NO_PLATEAU,
    MOTOR_BEMF_CHECK_ERR_TOO_LATE,
    MOTOR_BEMF_CHECK_ERR_POLARITY,
    MOTOR_BEMF_CHECK_ERR_STOPPED,
    MOTOR_BEMF_CHECK_ERR_MOTOR,
} motor_bemf_check_reason_t;

typedef struct {
    bool ok;
    bool static_ok;
    bool spin_ok;
    bool polarity_ok;
    uint16_t optimal_us;
    uint16_t rise_us;
    uint16_t offset_mv;
    uint16_t noise_mv;
    uint16_t bemf_mv;
    uint16_t rail_mv;
    uint16_t duty;
    uint8_t reason;   /* motor_bemf_check_reason_t */
} motor_bemf_check_t;
esp_err_t motor_bemf_check(motor_bemf_check_t *out, bool spin);

/* Direct raw ADC read of the BEMF and rail sense pins (diagnostics). */
esp_err_t motor_bemf_adc_dump_checked(uint16_t *b1_raw, uint16_t *b2_raw, uint16_t *rail_raw);
/* Force a coast window and read the BEMF terminals in mV (diagnostics). */
void motor_bemf_coast_read(uint16_t *b1_mv, uint16_t *b2_mv);

/* Diagnostic waveform: coast the running motor and sample both BEMF terminals
 * across the whole window. Used to find the real settling/plateau moment
 * instead of trusting one fixed settle time. */
#define MOTOR_BEMF_WAVE_MAX 256
typedef struct {
    uint16_t us;
    uint16_t b1_mv;
    uint16_t b2_mv;
} motor_bemf_wave_point_t;

esp_err_t motor_bemf_wave_capture(uint16_t step_us, uint16_t duration_ms,
                                  motor_bemf_wave_point_t *points,
                                  uint16_t max_points, uint16_t *out_count,
                                  uint32_t *duty, bool *forward);

/* Firmware base (factory-default) BEMF settings. */
#define MOTOR_BEMF_BASE_MAX_POINTS 16

typedef struct {
    uint8_t count;
    uint8_t speed[MOTOR_BEMF_BASE_MAX_POINTS];
    uint16_t frac[MOTOR_BEMF_BASE_MAX_POINTS];   /* rail fraction * 1024 */
    uint16_t start_frac;                          /* linear target start * 1024 */
    uint16_t full_frac;                           /* linear target full * 1024 */
} motor_bemf_base_info_t;
void motor_bemf_base_info(motor_bemf_base_info_t *info);

#endif
