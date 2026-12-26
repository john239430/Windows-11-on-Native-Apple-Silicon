/* SPDX-License-Identifier: MIT */
#include "aic3_csrt_table.h"
#include "aic3_platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Emit an AIC3 CSRT for one named platform.
 *
 * The profile argument is mandatory rather than defaulted. This program's
 * output is transcribed verbatim into a Project Mu .aslc and then shipped in
 * firmware, so "which machine is this table for" must be stated by the caller
 * and visible in the build log -- a defaulted profile is how a T6050 register
 * map ends up described as an M5 Air's.
 */
int main(int argc, char **argv)
{
    struct ntasi_aic3_csrt_v1 payload;
    const struct ntasi_csrt_alias_entry_v1 *aliases = NULL;
    size_t alias_count = 0;
    uint8_t table[NTASI_AIC3_CSRT_TABLE_MAX_SIZE];
    size_t table_length;
    const char *profile;
    FILE *file;

    if (argc != 3) {
        fprintf(stderr, "usage: %s PROFILE OUTPUT.bin\n"
                        "  PROFILE: t6050 | t6050-j714s | t8122-j613 | t8132-j713 | t6040-j616s | t6041-j616c | t8142-j813 | t8152-j804 | t6030-j514s | t6031-j516c\n", argv[0]);
        return EXIT_FAILURE;
    }
    profile = argv[1];

    if (strcmp(profile, "t6050") == 0) {
        payload = ntasi_aic3_t6050_fixture();
    } else if (strcmp(profile, "t6050-j714s") == 0) {
        payload = ntasi_aic3_t6050_j714s_fixture();
        aliases = ntasi_aic3_t6050_aliases(&alias_count);
    } else if (strcmp(profile, "t8122-j613") == 0) {
        payload = ntasi_aic3_t8122_fixture();
        aliases = ntasi_aic3_t8122_aliases(&alias_count);
    } else if (strcmp(profile, "t8132-j713") == 0) {
        payload = ntasi_aic3_t8132_fixture();
        aliases = ntasi_aic3_t8132_aliases(&alias_count);
    } else if (strcmp(profile, "t6040-j616s") == 0) {
        payload = ntasi_aic3_t6040_fixture();
        aliases = ntasi_aic3_t6040_aliases(&alias_count);
    } else if (strcmp(profile, "t6041-j616c") == 0) {
        payload = ntasi_aic3_t6041_fixture();
        aliases = ntasi_aic3_t6040_aliases(&alias_count);
    } else if (strcmp(profile, "t8142-j813") == 0) {
        payload = ntasi_aic3_t8142_fixture();
        aliases = ntasi_aic3_t8142_aliases(&alias_count);
    } else if (strcmp(profile, "t8152-j804") == 0) {
        payload = ntasi_aic3_t8152_fixture();
        aliases = ntasi_aic3_t8152_aliases(&alias_count);
    } else if (strcmp(profile, "t6030-j514s") == 0) {
        payload = ntasi_aic3_t6030_fixture();
        aliases = ntasi_aic3_t6030_aliases(&alias_count);
    } else if (strcmp(profile, "t6031-j516c") == 0) {
        payload = ntasi_aic3_t6031_fixture();
        aliases = ntasi_aic3_t6031_aliases(&alias_count);
    } else {
        fprintf(stderr, "%s: unknown profile\n", profile);
        return EXIT_FAILURE;
    }

    if (ntasi_aic3_csrt_build_with_aliases(table, sizeof(table), &payload,
                                           aliases, alias_count,
                                           &table_length) != NTASI_CSRT_OK) {
        fputs("failed to build CSRT\n", stderr);
        return EXIT_FAILURE;
    }
    file = fopen(argv[2], "wb");
    if (file == NULL || fwrite(table, 1, table_length, file) != table_length ||
        fclose(file) != 0) {
        perror(argv[2]);
        return EXIT_FAILURE;
    }
    printf("wrote %zu-byte %s AIC3 CSRT (%zu alias%s) to %s\n", table_length,
           profile, alias_count, alias_count == 1 ? "" : "es", argv[2]);
    return EXIT_SUCCESS;
}
