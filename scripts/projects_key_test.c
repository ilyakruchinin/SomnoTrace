/*
 * SomnoTrace - Host unit tests for Project S setup-key decoder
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

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    char host[128];
    char tok[96];

    /* Valid key encoding "api.example.net|sc_tok_0123456789abcdef" (no padding) */
    const char *k1 = "ps1_YXBpLmV4YW1wbGUubmV0fHNjX3Rva18wMTIzNDU2Nzg5YWJjZGVm";
    assert(projects_parse_key(k1, host, sizeof(host), tok, sizeof(tok)));
    assert(strcmp(host, "api.example.net") == 0);
    assert(strcmp(tok, "sc_tok_0123456789abcdef") == 0);

    /* Whitespace + optional '=' padding */
    const char *k2 = "  ps1_YXBpLmV4YW1wbGUubmV0fHNjX3Rva18wMTIzNDU2Nzg5YWJjZGVm== \n";
    assert(projects_parse_key(k2, host, sizeof(host), tok, sizeof(tok)));
    assert(strcmp(host, "api.example.net") == 0);

    /* Reject invalid prefix, missing separator, bad host, non-sc_tok_, small buffers */
    assert(!projects_parse_key("sc_tok_0123456789abcdef", host, sizeof(host), tok, sizeof(tok)));
    assert(!projects_parse_key("ps1_bm8tcGlwZQ", host, sizeof(host), tok, sizeof(tok))); /* "no-pipe" */
    assert(!projects_parse_key("ps1_YmFkL2hvc3R8c2NfdG9rXzAxMjM0NTY3ODlhYmNkZWY", host, sizeof(host), tok, sizeof(tok))); /* "bad/host|..." */
    assert(!projects_parse_key("ps1_YXBpLmV4YW1wbGUubmV0fGJhZF90b2tfMDEyMzQ1Njc4OQ", host, sizeof(host), tok, sizeof(tok))); /* non sc_tok_ */
    assert(!projects_parse_key(k1, host, 8, tok, sizeof(tok)));
    assert(!projects_parse_key(k1, host, sizeof(host), tok, 10));

    printf("projects_key_test: all assertions passed\n");
    return 0;
}
