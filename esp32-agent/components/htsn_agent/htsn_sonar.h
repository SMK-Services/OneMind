#ifndef HTSN_SONAR_H
#define HTSN_SONAR_H

#include <stdint.h>
#include <stdbool.h>

#include "htsn_mqtt.h"

/* Panning sonar (HC-SR04 on a 9g micro servo, SG90) attached to the actor board
 * (esp32-02). A motion event (PIR / WiFi Vision via tsn/fx/data +
 * tsn/sensors/event) arms a sweep: the servo rotates the sensor while each step
 * fires a HC-SR04 echo; range + angle are published over MQTT so the web GUI
 * can draw a sonar/radar map.
 *
 * Pins (esp32-02 board):
 *   TRIG = GPIO13, ECHO = GPIO14 (HC-SR04, ECHO via 1k/2k divider to 3.3V)
 *   PAN  = GPIO18 (SG90 signal, 50 Hz PWM, 1.0-2.0 ms = 0-180 deg, camera sides)
 *   TILT = GPIO19 (SG90 signal, 50 Hz PWM, 1.0-2.0 ms = 0-180 deg, camera up/down)
 */

/* Init sonar + servo. device_id + mq are used for MQTT publish. */
void htsn_sonar_init(const char *device_id, htsn_mqtt *mq);

/* Trigger a sweep. Called from the motion handler when esp32-01 reports motion.
 * Safe to call from any task; debounced internally. */
void htsn_sonar_trigger(void);

/* Arm the full-range test sweep: steps pan+tilt together through the corners
 * and parks home (non-blocking; runs on the sonar task). */
void htsn_sonar_test(void);

/* Latest completed sweep, index = angle (deg) -> range in cm (-1 = none). */
const int16_t *htsn_sonar_map(int *n);

/* Manual servo control helper (0=off, 1=angle sweep). */
void htsn_sonar_motor(int dir, int duty_pct);

/* Set pan servo (sides) to a fixed angle [0..180]. Used for manual testing. */
void htsn_sonar_set_angle(int deg);

/* Set tilt servo (up/down) to a fixed angle [0..180]. Used for manual testing. */
void htsn_sonar_set_tilt(int deg);

/* Current sweep in progress (angle), -1 when idle. */
int htsn_sonar_active_angle(void);

/* Current tilt angle [0..180], -1 until first set. */
int htsn_sonar_tilt_angle(void);

#endif
