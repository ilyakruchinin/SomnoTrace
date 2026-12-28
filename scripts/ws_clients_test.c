/*
 * SomnoTrace - WebSocket client lifecycle regression tests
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

#include "ws_clients.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static void test_sendq(void)
{
    ws_sendq_t q = {0};
    char item[WS_SENDQ_LIMIT + 1];
    assert(!ws_sendq_pop(&q) && !ws_sendq_pop(NULL));
    assert(!ws_sendq_push(&q, NULL) && !ws_sendq_push(NULL, item));

    /* Start at every offset so that filling the queue always wraps. */
    for (int start = 0; start < WS_SENDQ_LIMIT; start++) {
        for (int i = 0; i < WS_SENDQ_LIMIT; i++) assert(ws_sendq_push(&q, &item[i]));
        /* A full queue refuses, and keeps what it holds. */
        assert(!ws_sendq_push(&q, &item[WS_SENDQ_LIMIT]));
        assert(q.count == WS_SENDQ_LIMIT);
        for (int i = 0; i < WS_SENDQ_LIMIT; i++) assert(ws_sendq_pop(&q) == &item[i]);
        assert(!ws_sendq_pop(&q) && q.count == 0);
        assert(ws_sendq_push(&q, item) && ws_sendq_pop(&q) == item);
    }
}

/* The web server's control mailbox: it holds six wake-ups, and drops the rest
 * without telling the sender (#381).  Frames must not depend on it. */
#define MAILBOX 6
typedef struct { ws_client_t client; } frame_t;

static int drain(ws_sendq_t *q, const ws_clients_t *clients)
{
    int sent = 0;
    for (int i = 0; i < WS_SENDQ_LIMIT; i++) {
        frame_t *f = ws_sendq_pop(q);
        if (!f) break;
        if (ws_clients_matches(clients, &f->client)) sent++;
        free(f);        /* AddressSanitizer reports any frame left behind */
    }
    return sent;
}

static bool send_frame(ws_sendq_t *q, const ws_client_t *client, int *mailbox)
{
    frame_t *f = malloc(sizeof(*f));
    assert(f);
    f->client = *client;
    bool queued = ws_sendq_push(q, f);
    if (!queued) free(f);
    if (*mailbox < MAILBOX) ++*mailbox;
    return queued;
}

static void test_stalled_server(void)
{
    ws_clients_t clients = {0};
    ws_sendq_t q = {0};
    ws_client_t a, b, evicted;
    char server;
    int mailbox = 0, queued = 0;
    assert(ws_clients_add(&clients, &server, 30, &a, &evicted));
    assert(ws_clients_add(&clients, &server, 31, &b, &evicted));

    /* The server is busy while thousands of updates arrive. */
    for (int i = 0; i < 10000; i++) queued += send_frame(&q, i % 2 ? &a : &b, &mailbox);
    assert(queued == WS_SENDQ_LIMIT && q.count == WS_SENDQ_LIMIT && mailbox == MAILBOX);

    /* One client leaves: its frames are freed, not sent.  One surviving
     * wake-up is enough for everything that waits. */
    assert(ws_clients_remove(&clients, &b));
    assert(drain(&q, &clients) == WS_SENDQ_LIMIT / 2 && q.count == 0);

    /* Every wake-up of this frame is lost; the next frame's delivers both. */
    mailbox = MAILBOX;
    assert(send_frame(&q, &a, &mailbox));
    mailbox = 0;
    assert(send_frame(&q, &a, &mailbox) && mailbox == 1);
    assert(drain(&q, &clients) == 2);

    /* A server that stops never runs its wake-ups. */
    assert(send_frame(&q, &a, &mailbox));
    ws_clients_server_stopping(&clients, &server);
    for (void *f; (f = ws_sendq_pop(&q)) != NULL;) free(f);
    assert(q.count == 0);
}

int main(void)
{
    test_sendq();
    test_stalled_server();
    ws_clients_t clients = {0};
    char server1, server2;
    ws_client_t old, current, evicted, other;
    assert(ws_clients_add(&clients, &server1, 36, &old, &evicted));
    assert(evicted.fd == -1 && ws_clients_pause(&clients, &old, true));

    /* An old queued send and failed-receive cleanup must not affect a new
     * handshake even when the server handle and socket fd are both reused. */
    assert(ws_clients_add(&clients, &server1, 36, &current, &evicted));
    assert(current.generation > old.generation && !current.paused);
    assert(!ws_clients_matches(&clients, &old));
    assert(!ws_clients_remove(&clients, &old));
    assert(!ws_clients_pause(&clients, &old, true));
    assert(ws_clients_matches(&clients, &current));

    /* A header or payload receive failure removes only its own generation. */
    assert(ws_clients_remove(&clients, &current));
    assert(!ws_clients_matches(&clients, &current));
    assert(ws_clients_add(&clients, &server1, 36, &current, &evicted));
    assert(ws_clients_add(&clients, &server2, 36, &other, &evicted));
    assert(ws_clients_matches(&clients, &current) && ws_clients_matches(&clients, &other));

    ws_client_t c3, c4, c5;
    assert(ws_clients_add(&clients, &server1, 37, &c3, &evicted));
    assert(ws_clients_add(&clients, &server1, 38, &c4, &evicted));
    assert(ws_clients_add(&clients, &server1, 39, &c5, &evicted));
    assert(evicted.generation == current.generation);
    assert(!ws_clients_matches(&clients, &evicted));
    assert(ws_clients_matches(&clients, &c5));
    assert(!ws_clients_remove(&clients, &evicted));

    /* The allocator can reuse the server handle as well as its socket fd. */
    ws_clients_server_stopping(&clients, &server1);
    assert(!ws_clients_server_accepting(&clients, &server1));
    assert(ws_clients_server_accepting(&clients, &server2));
    assert(!ws_clients_add(&clients, &server1, 36, &current, &evicted));
    assert(ws_clients_remove(&clients, &c5));
    ws_clients_server_started(&clients, &server1);
    assert(ws_clients_server_accepting(&clients, &server1));
    assert(ws_clients_add(&clients, &server1, 39, &current, &evicted));
    assert(current.generation > c5.generation && !ws_clients_matches(&clients, &c5));

    clients.last_generation = UINT64_MAX;
    int before = clients.count;
    assert(!ws_clients_add(&clients, &server1, 40, &old, &evicted));
    assert(clients.count == before && ws_clients_matches(&clients, &current));
    puts("ws_clients_test: reuse, receive failure, queued work, eviction and send queue passed");
    return 0;
}
