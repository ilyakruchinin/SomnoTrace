/*
 * SomnoTrace - Which answer of a Gen1 ring belongs to which request
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 *
 * This file is part of SomnoTrace.
 *
 * SomnoTrace is free software: you can redistribute it and/or modify it under
 * the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version.
 *
 * SomnoTrace is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
 *
 * ADDITIONAL TERM (GPLv3 Section 7(b)): Redistributions must preserve the
 * attribution "Based on SomnoTrace, originally created by Ilya Kruchinin
 * (https://github.com/ilyakruchinin)." See the NOTICE file for details.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "legacy_ppg_schedule.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Answers of a Gen1 ring do not name their request (spec/0017 §4.1).  Their
 * lengths tell them apart: vitals 12 or 13 bytes, raw PPG 2 + 9 * samples, ping 4.
 * Two answers of one kind look the same.  So after a request without an answer in
 * time, nothing more is asked until a ping was answered: the ring answers in
 * order, so nothing older can come after that.  A connection starts with a ping,
 * to see whether the ring answers it at all.
 *
 * No clock, no Bluetooth and no memory in here. */

#define LEGACY_RAW_MAX (2 + 9 * LEGACY_SCHED_FULL)

typedef enum {
    LEGACY_REPLY_TAKE,       /* the answer to this request */
    LEGACY_REPLY_SKIP,       /* another one, or damaged: wait for the right one */
} legacy_reply_t;

typedef struct {
    bool unsure;             /* an answer to an earlier request can still come */
    bool unsure_refusal;     /* and it can be a refusal of raw PPG */
    bool ping_known;         /* the ring answers pings */
    bool raw_known;          /* the ring has answered a raw request */
    int last_len;            /* of the last raw answer that was taken */
    uint8_t last[LEGACY_RAW_MAX];
} legacy_match_t;

/* A new connection. */
void legacy_match_reset(legacy_match_t *m);

/* Samples in an answer to a raw request, or -1 if it is not one. */
int legacy_raw_samples(const uint8_t *p, int len);

/* An answer with status 0 came while `what` was asked for. */
legacy_reply_t legacy_match_reply(legacy_match_t *m, legacy_do_t what,
                                  const uint8_t *p, int len);

/* The request ended.  answered: with its answer, or the ring refused it. */
void legacy_match_done(legacy_match_t *m, legacy_do_t what, bool answered);

/* A ping was sent and an answer came.  True if it was the one to the ping:
 * from now on every answer belongs to the newest request.  A refusal counts as
 * well, because a ring that does not know the ping refuses it in order. */
bool legacy_match_ping(legacy_match_t *m, uint8_t status, int len);

/* A ping got no answer in time.  True if the ring has never answered one: then
 * the silence has to do, and requests go on.  A ring that does answer them is
 * asked again, or the connection ends. */
bool legacy_match_silence(legacy_match_t *m);

#ifdef __cplusplus
}
#endif
