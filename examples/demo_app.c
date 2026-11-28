/*
 * demo_app: small packet parser with 3 bugs (overflow in parse_packet, leak per request in
 * handle_request, use-after-free in audit_session).
 * ./vortex run --heavy ./bin/demo_app
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#pragma GCC diagnostic ignored "-Wstringop-overflow"
#pragma GCC diagnostic ignored "-Warray-bounds"

typedef struct Session
{
    char user[48];
    int state;
    char *scratch;
} Session;

static int *g_events = NULL;
static size_t g_events_len = 0, g_events_cap = 0;

static Session *new_session(const char *user)
{
    Session *s = calloc(1, sizeof(*s));
    snprintf(s->user, sizeof(s->user), "%s", user);
    s->scratch = malloc(256);
    return s;
}

static char *parse_packet(const char *raw, size_t raw_len)
{
    char *payload = malloc(64);
    memcpy(payload, raw, raw_len); /* BUG: raw_len may exceed 64 */
    return payload;
}

static void record_event(int code)
{
    if (g_events_len == g_events_cap)
    {
        g_events_cap = g_events_cap ? g_events_cap * 2 : 16;
        g_events = realloc(g_events, g_events_cap * sizeof(int)); /* never trimmed: growing container */
    }
    g_events[g_events_len++] = code;
}

static void handle_request(int id)
{
    char raw[80];
    memset(raw, 'x', sizeof(raw));
    size_t len = (id == 7) ? 74 : 40; /* one oversized packet in the stream */

    char *payload = parse_packet(raw, len);
    Session *s = new_session("alice"); /* BUG: never freed -> one leak per request */
    s->state = payload[0];
    record_event(s->state + id);
    free(payload);
}

static void churn(void)
{
    for (int i = 0; i < 300; i++)
    {
        char *tmp = malloc(128);
        memset(tmp, i, 128);
        free(tmp);
    }
}

static void audit_session(void)
{
    Session *s = new_session("bob");
    free(s->scratch);
    free(s);
    s->state = 0; /* BUG: use-after-free */
}

int main(void)
{
    for (int id = 0; id < 20; id++)
    {
        handle_request(id);
        churn();
        usleep(2000);
    }
    audit_session();
    printf("demo_app finished: %zu events recorded\n", g_events_len);
    return 0;
}
