/* The pool can be started and shut down any number of times, with streams in between.
 *
 * This is what a module reload does on a box that has taken calls. With libwebsockets
 * 4.3 as distributions build it, it used to abort the process now and then: the library
 * counts every context and connection on a log context, a context that names none shares
 * one default, and that count is changed without a lock, while each pool context runs its
 * own thread. Lost updates let the count drift low, and the library asserts on it when a
 * context is destroyed (or a connection closed). Each pool context now has its own.
 *
 * The agent is a libwebsockets server in this process. Before the change this test
 * aborted within a few rounds on libwebsockets 4.3; on older versions, which have no such
 * count, it is a plain check that start and shutdown can be repeated. */
#include "../src/es_ws.h"

#include <libwebsockets.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PORT    18493
#define ROUNDS  40
#define STREAMS 12

static int srv_cb(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len)
{
    (void) wsi; (void) reason; (void) user; (void) in; (void) len;
    return 0;
}
static const struct lws_protocols srv_protocols[] = { { "earshot", srv_cb, 0, 4096 }, { 0 } };

typedef struct { struct lws_context *ctx; pthread_t thread; _Atomic int run; } server_t;
static void *srv_thread(void *arg) { server_t *s = arg; while (s->run) lws_service(s->ctx, 0); return NULL; }

static _Atomic int up;
static void on_event(void *user, int connected, int code, const char *reason)
{
    (void) user; (void) code; (void) reason;
    if (connected) up++;
}

int main(void)
{
    struct lws_context_creation_info info;
    server_t srv;
    char url[64];
    int round, i, t, short_rounds = 0;

    lws_set_log_level(0, NULL);
    memset(&info, 0, sizeof info);
    info.port = PORT; info.iface = "127.0.0.1"; info.protocols = srv_protocols;
    if (!(srv.ctx = lws_create_context(&info))) { fprintf(stderr, "server did not start\n"); return 1; }
    srv.run = 1;
    if (pthread_create(&srv.thread, NULL, srv_thread, &srv) != 0) return 1;
    snprintf(url, sizeof url, "ws://127.0.0.1:%d/", PORT);

    for (round = 0; round < ROUNDS; round++) {
        es_ws_t *w[STREAMS];
        if (es_ws_global_init() != 0) { fprintf(stderr, "round %d: pool init failed\n", round); return 1; }
        up = 0;
        for (i = 0; i < STREAMS; i++) {
            es_ws_opts_t o;
            memset(&o, 0, sizeof o);
            o.url = url; o.reconnect = 1; o.on_event = on_event;
            w[i] = es_ws_create(&o);
            if (!w[i] || es_ws_start(w[i]) != 0) { fprintf(stderr, "round %d: start failed\n", round); return 1; }
        }
        for (t = 0; t < 500 && up < STREAMS; t++) usleep(10000);
        if (up < STREAMS) short_rounds++;
        /* half the rounds shut the pool down with the streams still up */
        if (round % 2 == 0)
            for (i = 0; i < STREAMS; i++) { es_ws_stop(w[i]); es_ws_destroy(w[i]); }
        es_ws_global_shutdown();
    }

    srv.run = 0; lws_cancel_service(srv.ctx); pthread_join(srv.thread, NULL); lws_context_destroy(srv.ctx);

    if (short_rounds) { fprintf(stderr, "FAIL: %d of %d rounds did not connect every stream\n", short_rounds, ROUNDS); return 1; }
    printf("ok: %d rounds of pool start, %d streams, shutdown\n", ROUNDS, STREAMS);
    return 0;
}
