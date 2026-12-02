/*
 * SomnoTrace - Project S setup-key decoder (host + bearer token)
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

#include "projects_key.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

static int b64url_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}

static bool b64url_decode(const char *in, size_t in_len,
                          char *out, size_t out_cap, size_t *out_len)
{
    /* Strip up to 2 trailing '=' padding chars */
    while (in_len > 0 && in[in_len - 1] == '=') in_len--;
    if (in_len == 0 || (in_len % 4) == 1) return false;

    size_t pos = 0;
    size_t i = 0;
    while (i < in_len) {
        size_t rem = in_len - i;
        int v0 = b64url_val((unsigned char)in[i++]);
        int v1 = b64url_val((unsigned char)in[i++]);
        if (v0 < 0 || v1 < 0) return false;

        uint32_t acc = ((uint32_t)v0 << 18) | ((uint32_t)v1 << 12);
        if (pos + 1 >= out_cap) return false;
        out[pos++] = (char)((acc >> 16) & 0xFF);

        if (rem >= 3) {
            int v2 = b64url_val((unsigned char)in[i++]);
            if (v2 < 0) return false;
            acc |= ((uint32_t)v2 << 6);
            if (pos + 1 >= out_cap) return false;
            out[pos++] = (char)((acc >> 8) & 0xFF);

            if (rem >= 4) {
                int v3 = b64url_val((unsigned char)in[i++]);
                if (v3 < 0) return false;
                acc |= (uint32_t)v3;
                if (pos + 1 >= out_cap) return false;
                out[pos++] = (char)(acc & 0xFF);
            }
        }
    }
    out[pos] = '\0';
    *out_len = pos;
    return true;
}

static bool valid_host(const char *h, size_t len)
{
    if (len == 0 || len > 127) return false;
    if (h[0] == '.' || h[0] == '-' || h[len - 1] == '.' || h[len - 1] == '-') {
        return false;
    }
    bool has_dot = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)h[i];
        if (c == '.') has_dot = true;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '-' || c == ':')) {
            return false;
        }
    }
    if (!has_dot && strncmp(h, "localhost", 9) != 0) return false;
    return true;
}

static bool valid_tok(const char *t, size_t len)
{
    if (len < 16 || len > 96) return false;
    if (strncmp(t, "sc_tok_", 7) != 0) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)t[i];
        if (c <= 0x20 || c >= 0x7F) return false;
    }
    return true;
}

bool projects_parse_key(const char *key,
                      char *host_out, size_t host_cap,
                      char *tok_out, size_t tok_cap)
{
    if (!key || !host_out || host_cap == 0 || !tok_out || tok_cap == 0) {
        return false;
    }

    while (*key && isspace((unsigned char)*key)) key++;
    size_t klen = strlen(key);
    while (klen > 0 && isspace((unsigned char)key[klen - 1])) klen--;

    if (klen <= 4 || strncmp(key, "ps1_", 4) != 0) return false;

    char decoded[256];
    size_t dlen = 0;
    if (!b64url_decode(key + 4, klen - 4, decoded, sizeof(decoded), &dlen)) {
        return false;
    }

    char *sep = memchr(decoded, '|', dlen);
    if (!sep) return false;

    size_t hlen = (size_t)(sep - decoded);
    const char *tok = sep + 1;
    size_t tlen = dlen - hlen - 1;

    if (!valid_host(decoded, hlen) || !valid_tok(tok, tlen)) return false;
    if (hlen + 1 > host_cap || tlen + 1 > tok_cap) return false;

    memcpy(host_out, decoded, hlen);
    host_out[hlen] = '\0';
    memcpy(tok_out, tok, tlen);
    tok_out[tlen] = '\0';
    return true;
}
