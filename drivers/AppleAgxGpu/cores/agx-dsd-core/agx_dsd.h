/* SPDX-License-Identifier: MIT */
#ifndef NTASI_AGX_DSD_H
#define NTASI_AGX_DSD_H

#include <stddef.h>
#include <stdint.h>

/* Portable mirror of the ACPI_METHOD_ARGUMENT_V1 wire types used by
 * IOCTL_ACPI_EVAL_METHOD.  The Windows adapter owns the IOCTL; this core
 * validates the untrusted, variable-length package before the KMD consumes
 * any firmware-supplied value. */
#define NTASI_ACPI_ARGUMENT_INTEGER 0u
#define NTASI_ACPI_ARGUMENT_STRING 1u
#define NTASI_ACPI_ARGUMENT_BUFFER 2u
#define NTASI_ACPI_ARGUMENT_PACKAGE 3u

#define NTASI_AGX_DSD_MAX_FREQUENCY_KHZ 10000000u

enum ntasi_agx_dsd_status {
    NTASI_AGX_DSD_OK = 0,
    NTASI_AGX_DSD_INVALID = -1,
    NTASI_AGX_DSD_MISSING = -2,
    NTASI_AGX_DSD_DUPLICATE = -3,
    NTASI_AGX_DSD_RANGE = -4,
};

/* `arguments` starts at ACPI_EVAL_OUTPUT_BUFFER.Argument and
 * `argument_count` is its Count field. Both the normal flattened package
 * representation (Count == 2) and a single explicit outer-package argument
 * are accepted; every other shape fails closed. */
int ntasi_agx_dsd_parse_max_frequency(const void *arguments,
                                      size_t arguments_size,
                                      uint32_t argument_count,
                                      uint32_t *max_frequency_khz);

/*
 * `ntasp,preboot-handoff-present`, the property Mu's AcpiPlatformDxe calls
 * "THE property that makes this publication honest": 1 means _CRS resources
 * 5-7 (hw_data_a / hw_data_b / globals) are real m1n1 calibration data
 * resolved from the live ADT, 0 means they are firmware-owned zero-filled
 * EfiReservedMemoryType placeholders whose CONTENTS must not be treated as
 * calibration.
 *
 * This is diagnostic only. It is deliberately NOT a gate: the driver's own
 * calibration validator inspects the bytes, and a firmware that lied would
 * still be caught. Returns NTASI_AGX_DSD_MISSING on an older firmware that
 * does not publish it, which callers must treat as "unknown", not as zero.
 * Any value other than 0 or 1 is NTASI_AGX_DSD_RANGE.
 */
int ntasi_agx_dsd_parse_preboot_handoff_present(const void *arguments,
                                                size_t arguments_size,
                                                uint32_t argument_count,
                                                uint32_t *present);

/*
 * The generic form of the two parsers above: unwrap _DSD, verify the standard
 * device-properties UUID, and return the integer value of `name`.
 *
 * Named `agx` only because this file is where the ACPI package walker was
 * first written; there is nothing GPU-specific in it, and
 * drivers/AppleMcaAudio links this same translation unit rather than growing a
 * second copy of a parser whose whole job is to fail closed on malformed
 * firmware input.  The precedent is AppleIsp reusing AppleDartCore.c.
 *
 * Returns NTASI_AGX_DSD_MISSING when the property is absent, which callers
 * must treat as "unknown" rather than as zero -- except where absence is
 * itself the safe answer, which is a decision for the caller and not for this
 * function.
 */
int ntasi_agx_dsd_parse_named_u32(const void *arguments, size_t arguments_size,
                                  uint32_t argument_count, const char *name,
                                  uint32_t *value);

/*
 * The string value of `name`, copied NUL-terminated into `buffer`
 * (`buffer_size` bytes, terminator included).  A value that is not exactly
 * one ACPI string -- empty data, an embedded NUL, no terminator -- is
 * NTASI_AGX_DSD_INVALID; one that does not fit is NTASI_AGX_DSD_RANGE.  On any
 * failure `buffer` holds the empty string.  MISSING as for the integer form.
 */
int ntasi_agx_dsd_parse_named_string(const void *arguments,
                                     size_t arguments_size,
                                     uint32_t argument_count, const char *name,
                                     char *buffer, size_t buffer_size);

#endif
