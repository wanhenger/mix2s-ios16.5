/* SPDX-License-Identifier: MIT
 * Read-only kern.hakios.slpi_samples ABI. The DSP clock is 19.2 MHz.
 * IEEE754 float bits: gyro rad/s, magnetic field uT, acceleration m/s^2.
 * These are sensor-frame vectors; display/application transforms are separate.
 */
#ifndef HAKIOS_SLPI_SAMPLES_H
#define HAKIOS_SLPI_SAMPLES_H
#include <stdint.h>
struct slpi_vector_v1 {uint64_t count, ticks; uint32_t axis[3], accuracy;};
struct slpi_samples_v1 {uint32_t version, valid; uint64_t reserved; struct slpi_vector_v1 gyro, mag, accel;};
_Static_assert(sizeof(struct slpi_samples_v1) == 112, "SLPI sample ABI");
/* Separate endpoint keeps existing v1 clients byte-for-byte compatible. */
struct slpi_light_v1 {uint64_t count, ticks; uint32_t lux, accuracy;};
struct slpi_environment_v1 {uint32_t version, valid; struct slpi_light_v1 light;};
_Static_assert(sizeof(struct slpi_environment_v1) == 32, "SLPI environment ABI");
#endif
