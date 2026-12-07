/* SPDX-License-Identifier: MIT
 *
 * internal.h — Internal freestanding helpers shared by asi_acpi table builders.
 */
#ifndef ASI_ACPI_INTERNAL_H
#define ASI_ACPI_INTERNAL_H

#include "asi_acpi.h"

void   asi_memset(void *dst, uint8_t val, size_t n);
void   asi_memcpy(void *dst, const void *src, size_t n);
size_t asi_strlen(const char *s);
int    asi_strcmp(const char *a, const char *b);

/* Finalize an ACPI SDT header at buf[0..35] and populate its checksum byte. */
void asi_finish_sdt(uint8_t *buf, size_t len, const char sig[4], uint8_t rev,
                    const asi_acpi_oem *oem);

#endif /* ASI_ACPI_INTERNAL_H */
