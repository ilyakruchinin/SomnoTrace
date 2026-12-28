/*
 * SomnoTrace - Project S hashing on the device (mbedTLS SHA-256 and HMAC)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your option) any later
 * version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR
 * A PARTICULAR PURPOSE. See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with
 * this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#include "projects_crypto.h"

#include <stdio.h>
#include <stdlib.h>

#include "mbedtls/md.h"
#include "mbedtls/sha256.h"

#define PS_FILE_CHUNK 4096

void ps_sha256(const void *data, size_t len, uint8_t out[32])
{
    mbedtls_sha256((const unsigned char *)data, len, out, 0);
}

void ps_hmac_sha256(const uint8_t *key, size_t key_len,
                    const void *msg, size_t len, uint8_t out[32])
{
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, key_len,
                    (const unsigned char *)msg, len, out);
}

bool ps_sha256_file(const char *path, uint8_t out[32], uint64_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    /* Heap, not stack: this runs on the scheduler task beside TLS buffers. */
    unsigned char *buf = malloc(PS_FILE_CHUNK);
    if (!buf) {
        fclose(f);
        return false;
    }
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    bool ok = mbedtls_sha256_starts(&c, 0) == 0;
    uint64_t total = 0;
    size_t n;
    while (ok && (n = fread(buf, 1, PS_FILE_CHUNK, f)) > 0) {
        ok = mbedtls_sha256_update(&c, buf, n) == 0;
        total += n;
    }
    if (ok && ferror(f)) ok = false;
    if (ok) ok = mbedtls_sha256_finish(&c, out) == 0;
    mbedtls_sha256_free(&c);
    free(buf);
    fclose(f);
    if (ok && size) *size = total;
    return ok;
}
