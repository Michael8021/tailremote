#include "support.h"

/* A link with a rate, a queue and a delay, so that windows and timers matter as on a real network. */
#define LINK_CAP 4096u
typedef struct link_s {
    struct { uint64_t at_us; size_t len; uint8_t data[1400]; } *pkts;
    uint32_t head, tail;
    uint64_t free_at_us;
    const uint64_t *now_us;
    uint32_t bytes_per_ms, queue_ms, delay_ms, lose_one_in, seed, lost;
} link_t;

typedef struct side_s {
    link_t *out;
    tailrtc_sctp_t *sctp;
    uint64_t received, sent;
    uint32_t next;       /* Number the next bulk message must carry. */
    uint32_t next_sent;
    int broken;
    uint64_t input_at_ms, worst_input_ms;
    const uint64_t *now_us;
    int inputs;
} side_t;

static int link_send(void *ctx, const uint8_t *buf, size_t len)
{
    link_t *l = ((side_t *)ctx)->out;
    uint64_t now = *l->now_us;
    uint64_t start = l->free_at_us > now ? l->free_at_us : now;
    l->seed = l->seed * 1103515245u + 12345u;
    if (start - now > l->queue_ms * 1000u || (l->lose_one_in && (l->seed >> 8) % l->lose_one_in == 0)) {
        l->lost++;
        return (int)len;
    }
    CHECK(l->head - l->tail < LINK_CAP);
    l->free_at_us = start + (uint64_t)len * 1000u / l->bytes_per_ms;
    uint32_t i = l->head++ % LINK_CAP;
    l->pkts[i].at_us = l->free_at_us + l->delay_ms * 1000u;
    l->pkts[i].len = len;
    memcpy(l->pkts[i].data, buf, len);
    return (int)len;
}

static void on_message(void *ctx, uint16_t stream_id, uint32_t ppid, const uint8_t *data, size_t len)
{
    side_t *s = (side_t *)ctx;
    (void)ppid;
    if (!tailrtc_sctp_is_bulk_stream(s->sctp, stream_id)) {
        uint64_t took = *s->now_us / 1000u - s->input_at_ms;
        if (took > s->worst_input_ms) s->worst_input_ms = took;
        s->input_at_ms = 0;
        s->inputs++;
        return;
    }
    if (get_be32(data) != s->next || data[len - 1u] != (uint8_t)s->next) s->broken = 1;
    s->next++;
    s->received += len;
}

static void fill(side_t *s, uint64_t total)
{
    static uint8_t message[16384];
    while (s->sent < total) {
        put_be32(message, s->next_sent);
        message[sizeof(message) - 1u] = (uint8_t)s->next_sent;
        int rc = tailrtc_sctp_enqueue_bulk(s->sctp, message, sizeof(message));
        if (rc == -3) return;
        CHECK(rc == 0);
        s->next_sent++;
        s->sent += sizeof(message);
    }
}

static void open_channel(tailrtc_sctp_t *sctp, uint16_t stream_id, const char *label, uint64_t now_ms)
{
    uint8_t open[32] = { 0x03 };
    size_t n = strlen(label);
    put_be16(open + 8u, (uint16_t)n);
    memcpy(open + 12u, label, n);
    CHECK(tailrtc_sctp_send_message(sctp, stream_id, 50u, open, 12u + n, now_ms) == 0);
}

/* Both directions at once, each with a message from the person every 50 ms. */
static uint64_t transfer(const char *name, uint32_t bytes_per_ms, uint32_t delay_ms, uint32_t lose_one_in, uint32_t queue_ms, uint64_t total, uint32_t late_ms)
{
    uint64_t now = 5000000u;
    link_t links[2];
    side_t sides[2];
    memset(links, 0, sizeof(links));
    memset(sides, 0, sizeof(sides));
    for (int i = 0; i < 2; i++) {
        links[i].pkts = calloc(LINK_CAP, sizeof(*links[i].pkts));
        CHECK(links[i].pkts != NULL);
        links[i].now_us = sides[i].now_us = &now;
        links[i].bytes_per_ms = bytes_per_ms;
        links[i].delay_ms = delay_ms;
        links[i].queue_ms = queue_ms;
        links[i].seed = 7u + (uint32_t)i;
        sides[i].out = &links[i];
        tailrtc_sctp_config_t cfg = { 0 };
        cfg.is_client = i == 0;
        cfg.cb_ctx = &sides[i];
        cfg.send_cb = link_send;
        cfg.on_dc_message = on_message;
        sides[i].sctp = tailrtc_sctp_create(&cfg);
        CHECK(sides[i].sctp != NULL);
    }
    uint8_t early = 1;
    CHECK(tailrtc_sctp_enqueue_bulk(sides[0].sctp, &early, 1) == -2);
    tailrtc_sctp_start(sides[0].sctp, now / 1000u);
    int opened = 0;
    uint64_t started = 0, next_input = 0;
    while (sides[0].received < total || sides[1].received < total) {
        now += 250u;
        CHECK(now < 5000000u + 300000000u);
        for (int i = 0; i < 2; i++) {
            link_t *l = &links[i];
            while (l->tail != l->head && l->pkts[l->tail % LINK_CAP].at_us <= now) {
                uint32_t k = l->tail++ % LINK_CAP;
                CHECK(tailrtc_sctp_feed_packet(sides[1 - i].sctp, l->pkts[k].data, l->pkts[k].len, now / 1000u) == 0);
            }
        }
        for (int i = 0; i < 2; i++) tailrtc_sctp_tick(sides[i].sctp, now / 1000u);
        if (!opened && tailrtc_sctp_is_established(sides[0].sctp) && tailrtc_sctp_is_established(sides[1].sctp)) {
            for (int i = 0; i < 2; i++) {
                /* The same numbers from both sides, as each answers on the channel the other opened. */ open_channel(sides[i].sctp, 0, "input", now / 1000u);
                open_channel(sides[i].sctp, 2, "files", now / 1000u);
            }
            opened = 1;
            started = now;
            next_input = now + 500000u;
        }
        if (now - started < 500000u || !opened) continue;
        for (int i = 0; i < 2; i++) {
            links[i].lose_one_in = lose_one_in;
            fill(&sides[i], total);
        }
        if (now >= next_input) {
            next_input += 50000u;
            for (int i = 0; i < 2; i++) {
                if (sides[1 - i].input_at_ms) continue; /* The last one is still on its way. */
                sides[1 - i].input_at_ms = now / 1000u;
                CHECK(tailrtc_sctp_enqueue_text(sides[i].sctp, "move", 4u) == 0);
            }
        }
    }
    uint64_t ms = (now - started) / 1000u - 500u;
    for (int i = 0; i < 2; i++) {
        CHECK(!sides[i].broken && sides[i].received == total && sides[i].inputs > 5);
        printf("  %s: %.1f of %.1f MB/s, input at most %u ms late, %u packets lost\n", name, (double)total / 1000.0 / (double)ms,
               bytes_per_ms / 1000.0, (unsigned)(sides[i].worst_input_ms - delay_ms), links[1 - i].lost);
        /* What waits in the network's own queue cannot be overtaken, so that has to stay short as well. */
        CHECK(sides[i].worst_input_ms < delay_ms + late_ms);
        tailrtc_sctp_destroy(sides[i].sctp);
        free(links[i].pkts);
    }
    return ms;
}

void test_sctp_bulk_transfer(void)
{
    uint64_t total = 1024u * 16384u;
    /* Close by, only the link limits; far away, a quarter megabyte per round trip. */
    CHECK(transfer("12 ms away", 10000u, 6u, 0u, 60u, total, 60u) < total / 10000u * 3u / 2u);
    CHECK(transfer("200 ms away", 10000u, 100u, 0u, 60u, total, 60u) < total / 262u);
    CHECK(transfer("slow link", 1500u, 10u, 0u, 60u, total / 4u, 60u) < total / 4u / 1500u * 2u);
    CHECK(transfer("slow link with a long queue", 1250u, 10u, 0u, 500u, total / 4u, 60u) < total / 4u / 1250u * 2u);
    CHECK(transfer("1% loss", 10000u, 6u, 100u, 60u, total, 1000u) < total / 1000u);
}
