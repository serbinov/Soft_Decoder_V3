#ifndef DCC_H
#define DCC_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef void (*dcc_speed_cb_t)(uint8_t speed128, bool forward);

/* Linear DCC speed-step maps shared by the decoder and the sound layer.
 * step is the 1-based running notch (1..14 or 1..28); 0 = stop. The 28-step
 * map uses 28 equal intervals from 1/28 to 28/28 so it matches the sound
 * editor's percentage bands (step 8 = 28.6%, step 16 = 57.1%, ...). */
uint8_t dcc_speed_from_14step(uint8_t step);
uint8_t dcc_speed_from_28step(uint8_t step);

/* Last decoded speed command: 0..126, 1-based running notch (14/28 mode),
 * direction, and the packet speed mode (14, 28 or 128). Safe for polling. */
void dcc_get_speed_status(uint8_t *speed128, uint8_t *step, bool *forward,
                          uint8_t *mode);
typedef void (*dcc_function_cb_t)(uint8_t fn, bool state);
typedef esp_err_t (*dcc_cv_write_cb_t)(uint16_t cv, uint8_t value, bool service_mode);
typedef bool (*dcc_cv_read_cb_t)(uint16_t cv, uint8_t *out_value);
typedef void (*dcc_reset_cb_t)(void);

esp_err_t dcc_init(void);

/* Re-read CV1/17/18/19/21/22/29 through the registered CV read callback and
 * apply address, speed mode, consist function masks and direction. Call after
 * writes to those CVs or CV8 reset, from DCC or the web UI. */
void dcc_reload_config(void);

void dcc_register_speed_cb(dcc_speed_cb_t cb);
/* Valid inside the speed callback only: the command was a broadcast stop, not
 * a speed sent to this locomotive or its consist. */
bool dcc_speed_is_broadcast(void);
void dcc_register_function_cb(dcc_function_cb_t cb);
void dcc_register_cv_write_cb(dcc_cv_write_cb_t cb);
void dcc_register_cv_read_cb(dcc_cv_read_cb_t cb);
void dcc_register_reset_cb(dcc_reset_cb_t cb);
void dcc_register_emergency_stop_cb(void (*cb)(void));
/* Reset CV29/31/32 to defaults and CV19 to zero, NOT a factory reset. The
 * decoder then invokes the ordinary digital-reset callback. */
void dcc_register_hard_reset_cb(void (*cb)(void));
/* Disabled at boot: enable only after application callbacks/outputs are ready.
 * Reception and signal detection continue while control is disabled. */
void dcc_set_control_enabled(bool enabled);

/* Timestamp (us, esp_timer) of the last valid packet addressed to this
 * decoder (or broadcast/service). Used for the CV11 packet timeout. */
int64_t dcc_last_packet_us(void);
/* All checksum-valid digital packets, including idle/accessory/other addresses. */
int64_t dcc_last_signal_packet_us(void);
bool dcc_signal_is_static(uint32_t min_us);
/* Cumulative half-period samples dropped by the receiver queue. Any increase
 * means the DCC task did not keep up (flash stall, long callback, CPU load). */
uint32_t dcc_get_isr_overruns(void);

/* Service-mode acknowledgement (NMRA ~6 ms current pulse on ACK_LOAD). */
esp_err_t dcc_service_ack(void);

#endif
