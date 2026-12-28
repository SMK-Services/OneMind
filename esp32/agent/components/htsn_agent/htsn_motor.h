#ifndef HTSN_MOTOR_H
#define HTSN_MOTOR_H

#include <stdint.h>
#include <stdbool.h>

#include "htsn_mqtt.h"

/* DC motor drive + speed feedback for the actor board (esp32-02).
 *
 * Drives HTSN_MOTOR_MAX DC motors through dual H-bridge L298N boards. Each
 * motor is steered by IN1/IN2 direction pins and sped by an EN pin fed with
 * LEDC PWM on LEDC_TIMER_2 (channels 4..7), distinct from the pan/tilt servo
 * (LEDC_TIMER_1). Per-motor speed comes from an LM393 comparator (rotary-tach,
 * 20-hole encoder wheel, open-collector output pulled high): a negative-edge
 * GPIO ISR counts pulses and the motor task converts them to RPM using PPR.
 *
 * SAFE BY DEFAULT: at init every EN is 0% duty and both IN pins are LOW, so
 * nothing moves until a command arrives. No auto-run.
 *
 * Pins (esp32-02) -- this board has NO OLED / buttons / relay; the 20-hole
 * encoder wheels give PPR = 20. Overridable (-D) to match the wiring.
 *
 * Wiring notes (verified on the bench):
 *  - L298N logic rail (+5V terminal, 5V jumper REMOVED) must be fed from
 *    ESP32 3V3, not 5V: with a 5V rail the board's ~70% input threshold
 *    sits above our 3.3V signals and the H-bridge ignores them.
 *  - All four tach inputs sit on pull-up capable pins (14, 32, 33, 12): the
 *    firmware enables the ESP32 internal pull-up, so no external resistor is
 *    needed for the open-collector LM393 D0 output.
 *  - GPIO34/35/39 (input-only, NO pull-up) are left unused by the motors.
 *  - Strapping pins used (safe: high-Z L298N inputs / open-collector tach):
 *    GPIO5/15 pull-up at reset (IN pins), GPIO2 pull-down (EN, LED removed),
 *    GPIO12 pull-down (tach; 3.3V flash default).
 */

#define HTSN_MOTOR_MAX 4

/* Per-motor direction invert (1 = flip, same as swapping the OUT wires).
 * Useful if a motor is mounted mirrored. Overridable at build time. */
#ifndef HTSN_MOTOR_M0_INVERT
#define HTSN_MOTOR_M0_INVERT 0
#endif
#ifndef HTSN_MOTOR_M1_INVERT
#define HTSN_MOTOR_M1_INVERT 0
#endif
#ifndef HTSN_MOTOR_M2_INVERT
#define HTSN_MOTOR_M2_INVERT 0
#endif
#ifndef HTSN_MOTOR_M3_INVERT
#define HTSN_MOTOR_M3_INVERT 0
#endif

/* ---- Motor 0 (left, L298N #1 channel A) ----
 * IN pins deliberately NOT on GPIO1/GPIO3: those are UART0 TX/RX (flash +
 * console). Reconfiguring them as GPIOs mid-boot steals the pads and kills
 * the serial console (and breaks re-flashing). */
#ifndef HTSN_MOTOR_M0_IN1
#define HTSN_MOTOR_M0_IN1 26
#endif
#ifndef HTSN_MOTOR_M0_IN2
#define HTSN_MOTOR_M0_IN2 27
#endif
#ifndef HTSN_MOTOR_M0_EN
#define HTSN_MOTOR_M0_EN 21
#endif
/* Tach on a pull-up capable pin (firmware enables the internal pull-up, no
 * external resistor needed). GPIO14 came from the sonar ECHO (now GPIO36). */
#ifndef HTSN_MOTOR_M0_SPD
#define HTSN_MOTOR_M0_SPD 14
#endif
#ifndef HTSN_MOTOR_M0_PPR
#define HTSN_MOTOR_M0_PPR 20
#endif

/* ---- Motor 1 (right, L298N #1 channel B) ---- */
#ifndef HTSN_MOTOR_M1_IN1
#define HTSN_MOTOR_M1_IN1 4
#endif
#ifndef HTSN_MOTOR_M1_IN2
#define HTSN_MOTOR_M1_IN2 16
#endif
#ifndef HTSN_MOTOR_M1_EN
#define HTSN_MOTOR_M1_EN 17
#endif
/* M1 tach: the first LM393 module is mounted on the right wheel and its D0
 * is wired to GPIO32. */
#ifndef HTSN_MOTOR_M1_SPD
#define HTSN_MOTOR_M1_SPD 32
#endif
#ifndef HTSN_MOTOR_M1_PPR
#define HTSN_MOTOR_M1_PPR 20
#endif

/* ---- Motor 2 (L298N #2 channel A) ---- */
#ifndef HTSN_MOTOR_M2_IN1
#define HTSN_MOTOR_M2_IN1 22
#endif
#ifndef HTSN_MOTOR_M2_IN2
#define HTSN_MOTOR_M2_IN2 23
#endif
#ifndef HTSN_MOTOR_M2_EN
#define HTSN_MOTOR_M2_EN 25
#endif
/* Tach on a pull-up capable pin (internal pull-up, no external resistor). */
#ifndef HTSN_MOTOR_M2_SPD
#define HTSN_MOTOR_M2_SPD 33
#endif
#ifndef HTSN_MOTOR_M2_PPR
#define HTSN_MOTOR_M2_PPR 20
#endif

/* ---- Motor 3 (L298N #2 channel B) ----
 * GPIO5/15 are boot strapping pins (internal pull-ups -> both IN high at
 * reset = brake; EN=GPIO2 has a pull-down at reset -> disabled, safe).
 * EN is the devkit's onboard LED pin: the status LED task is disabled on
 * esp32-02 (HTSN_LED_GPIO=-1) so this pin is free for the motor.
 * SPD=GPIO12: strapping pin with internal pull-down at reset (3.3V flash,
 * safe), and the firmware enables its internal pull-up at runtime. */
#ifndef HTSN_MOTOR_M3_IN1
#define HTSN_MOTOR_M3_IN1 5
#endif
#ifndef HTSN_MOTOR_M3_IN2
#define HTSN_MOTOR_M3_IN2 15
#endif
#ifndef HTSN_MOTOR_M3_EN
#define HTSN_MOTOR_M3_EN 2
#endif
/* Tach on a pull-up capable pin (internal pull-up, no external resistor). */
#ifndef HTSN_MOTOR_M3_SPD
#define HTSN_MOTOR_M3_SPD 12
#endif
#ifndef HTSN_MOTOR_M3_PPR
#define HTSN_MOTOR_M3_PPR 20
#endif

/* PID tuning for closed-loop speed regulation (per-mille duty / rpm error). */
#ifndef HTSN_MOTOR_KP
#define HTSN_MOTOR_KP 6
#endif
#ifndef HTSN_MOTOR_KI
#define HTSN_MOTOR_KI 3
#endif

/* Init the L298N drives + LM393 tach inputs and start the motor task.
 * device_id + mq are used for the periodic tsn/motor/<id> telemetry publish.
 * Idempotent (no-op if called twice). Call on esp32-02 after MQTT is up. */
void htsn_motor_init(const char *device_id, htsn_mqtt *mq);

/* Open-loop drive: dir -1 (rev) / 0 (stop) / 1 (fwd), speed_pct 0..100.
 * Clears any closed-loop target for that motor. idx out of range = no-op. */
void htsn_motor_set(int idx, int dir, int speed_pct);

/* Closed-loop speed: regulate to target_rpm (signed; 0 = drop back to
 * open-loop). Uses the LM393 tach as feedback. idx out of range = no-op. */
void htsn_motor_set_rpm(int idx, int target_rpm);

/* Stop one motor (coast): EN=0, IN low, clear targets. */
void htsn_motor_stop(int idx);

/* Stop every enabled motor. */
void htsn_motor_stop_all(void);

/* Latest measured signed RPM for a motor (0 if no sensor / not yet sampled). */
int  htsn_motor_rpm(int idx);

/* Number of enabled motors. */
int  htsn_motor_count(void);

#endif
