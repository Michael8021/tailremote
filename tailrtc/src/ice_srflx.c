/*
 * Server-reflexive candidate discovery (RFC 5389 Binding) for hosts behind NAT.
 * Runs on the session's own media socket, so the mapping it learns is the one
 * later ICE checks use. Only the remote-assist path calls it.
 */
#include "tailrtc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/select.h>
#include <time.h>
#endif

#define SRFLX_COOKIE 0x2112A442u

/*
 * Many NATs move a client to another port when a packet from the peer arrives before the client
 * has sent one there, and the address the client told us is then wrong for good. We know the
 * peer's address first, so until it has had time to start, our checks only travel far enough to
 * open our own NAT. After that they go all the way, for a NAT of ours that is further out.
 */
#define PUNCH_NEAR_TTL 4
#define PUNCH_NEAR_MS 4000u
#define PUNCH_TOTAL_MS 12000u

static void set_ttl(tailrtc_t *rtc, int ttl)
{
    (void)tailrtc_setsockopt(rtc->sock, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl));
#if defined(__APPLE__)
    if (rtc->is_dual_stack) {
        (void)tailrtc_setsockopt(rtc->sock, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &ttl, sizeof(ttl));
    }
#endif
}

int tailrtc_punch_active(tailrtc_t *rtc, uint64_t now_ms)
{
    if (!rtc->nat_punch) {
        return 0;
    }
    if (rtc->punch_start_ms == 0) {
        rtc->punch_start_ms = now_ms;
    }
    return now_ms - rtc->punch_start_ms < PUNCH_TOTAL_MS;
}

void tailrtc_punch_ttl(tailrtc_t *rtc, uint64_t now_ms, int begin)
{
    if (!rtc->nat_punch || now_ms - rtc->punch_start_ms >= PUNCH_NEAR_MS + 1000u) {
        return;
    }
    set_ttl(rtc, begin && now_ms - rtc->punch_start_ms < PUNCH_NEAR_MS ? PUNCH_NEAR_TTL : 128);
}

/* Each packet only has to pass our own NAT and firewall. Not reaching the peer's network also means
 * that nobody there sees what would look like a port scan. */
#define TOWARD_PER_TICK 16

void tailrtc_toward_tick(tailrtc_t *rtc)
{
    if (!atomic_load_explicit(&rtc->toward_left, memory_order_acquire)) return;
    /* A STUN indication: means nothing and asks for no answer. */
    static const uint8_t packet[20] = { 0x00, 0x11, 0, 0, 0x21, 0x12, 0xA4, 0x42 };
    tailrtc_mutex_lock(&rtc->restart_lock);
    int left = atomic_load_explicit(&rtc->toward_left, memory_order_relaxed);
    set_ttl(rtc, PUNCH_NEAR_TTL);
    for (int i = 0; i < TOWARD_PER_TICK && left > 0; i++) {
        struct sockaddr_storage raw, dest;
        socklen_t dest_len = 0;
        memset(&raw, 0, sizeof(raw));
        struct sockaddr_in *sin = (struct sockaddr_in *)&raw;
        sin->sin_family = AF_INET;
        sin->sin_port = htons(rtc->toward_ports[--left]);
        sin->sin_addr = rtc->toward_ip;
        if (tailrtc_normalize_peer_addr(rtc, &raw, &dest, &dest_len) == 0) {
            (void)tailrtc_sendto(rtc->sock, packet, sizeof(packet), 0, (const struct sockaddr *)&dest, dest_len);
        }
    }
    set_ttl(rtc, 128);
    atomic_store_explicit(&rtc->toward_left, left, memory_order_release);
    tailrtc_mutex_unlock(&rtc->restart_lock);
}

int tailrtc_probe_line(tailrtc_t *rtc, char *out, size_t out_cap)
{
    static const char hex[] = "0123456789abcdef";
    if (!rtc || !out) return -1;
    int ready = 1;
    tailrtc_mutex_lock(&rtc->restart_lock);
    if (!atomic_load_explicit(&rtc->probe_ready, memory_order_relaxed)) {
        uint8_t raw[32];
        ready = tailrtc_random_bytes(raw, sizeof(raw)) == 0;
        for (size_t i = 0; i < 8; i++) rtc->probe_ufrag[i] = hex[raw[i] & 15];
        for (size_t i = 0; i < 24; i++) rtc->probe_pwd[i] = hex[raw[8 + i] & 15];
        if (ready) atomic_store_explicit(&rtc->probe_ready, 1, memory_order_release);
    }
    tailrtc_mutex_unlock(&rtc->restart_lock);
    if (!ready) return -1;
    int n = snprintf(out, out_cap, "a=x-probe:%s %s\r\n", rtc->probe_ufrag, rtc->probe_pwd);
    return n > 0 && (size_t)n < out_cap ? 0 : -1;
}

/*
 * The peer's next connection comes from a port after the probe's. The first ones after it belong to
 * other probes, which came here before anything was open for them. Many routers then move us to another
 * port when we send there, and keep to that one for whatever is opened later. So start at the far end:
 * the ports that matter are open before the first spoiled one.
 */
#define PROBE_AHEAD 320
static void open_after(tailrtc_t *rtc, const struct sockaddr_storage *from)
{
    struct in_addr ip;
    uint16_t port;
    if (from->ss_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)from;
        ip = sin->sin_addr;
        port = ntohs(sin->sin_port);
    } else {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)from;
        if (from->ss_family != AF_INET6 || !IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) return;
        memcpy(&ip, (const uint8_t *)&sin6->sin6_addr + 12, sizeof(ip));
        port = ntohs(sin6->sin6_port);
    }
    tailrtc_mutex_lock(&rtc->restart_lock);
    if (!rtc->probed) { /* Several get through, and each is sent more than once. */
        int count = 65535 - port < PROBE_AHEAD ? 65535 - port : PROBE_AHEAD;
        /* The last one listed goes first. */
        for (int i = 0; i < count; i++) rtc->toward_ports[i] = (uint16_t)(port + 1 + i);
        rtc->toward_ip = ip;
        rtc->probed = 1;
        atomic_store_explicit(&rtc->toward_left, count, memory_order_release);
    }
    tailrtc_mutex_unlock(&rtc->restart_lock);
}

int tailrtc_probe_input(tailrtc_t *rtc, const uint8_t *pkt, size_t n,
                        const struct sockaddr_storage *from, socklen_t from_len)
{
    if (!atomic_load_explicit(&rtc->probe_ready, memory_order_acquire) || n < 20u || tailrtc_rd_be16(pkt) != 0x0001u) {
        return 0;
    }
    /* The user name is "<ours>:<theirs>", and theirs may be anything. */
    char theirs[257] = "";
    for (size_t off = 20u; off + 4u <= n;) {
        const size_t len = tailrtc_rd_be16(pkt + off + 2u);
        const uint8_t *val = pkt + off + 4u;
        if (len > n - off - 4u) return 0;
        if (tailrtc_rd_be16(pkt + off) == 0x0006u) {
            if (len <= 9u || len - 9u >= sizeof(theirs) || memcmp(val, rtc->probe_ufrag, 8) != 0 || val[8] != ':') return 0;
            memcpy(theirs, val + 9, len - 9u);
            break;
        }
        off += 4u + ((len + 3u) & ~(size_t)3u);
    }
    if (!theirs[0]) return 0;
    uint8_t resp[128];
    int is_request = 0;
    int size = tailrtc_stun_handle_packet(pkt, n, (const struct sockaddr *)from, rtc->probe_ufrag, rtc->probe_pwd,
                                          theirs, NULL, NULL, 0, resp, sizeof(resp),
                                          &is_request, NULL, NULL, NULL, NULL);
    if (size <= 0 || !is_request) return 1;
    open_after(rtc, from);
    (void)tailrtc_sendto(rtc->sock, resp, (size_t)size, 0, (const struct sockaddr *)from, from_len);
    return 1;
}

int tailrtc_open_toward(tailrtc_t *rtc, const char *offer_sdp)
{
    const char *p = offer_sdp ? strstr(offer_sdp, "a=x-ports:") : NULL;
    char ip[16];
    struct in_addr addr;
    if (!rtc) return 0;
    tailrtc_mutex_lock(&rtc->restart_lock);
    rtc->probed = 0;
    tailrtc_mutex_unlock(&rtc->restart_lock);
    if (!p) return 0;
    p += 10;
    size_t n = strcspn(p, " \r\n");
    if (n >= sizeof(ip) || p[n] != ' ') return 0;
    memcpy(ip, p, n);
    ip[n] = 0;
    if (inet_pton(AF_INET, ip, &addr) != 1) return 0;
    p += n;
    int count = 0;
    tailrtc_mutex_lock(&rtc->restart_lock);
    do {
        char *end;
        long first = strtol(p + 1, &end, 10);
        long last = *end == '-' ? strtol(end + 1, &end, 10) : first;
        for (long port = first; port > 0 && port <= last && port <= 65535 && count < TAILRTC_MAX_TOWARD; port++) {
            rtc->toward_ports[count++] = (uint16_t)port;
        }
        p = end;
    } while (*p == ',');
    rtc->toward_ip = addr;
    atomic_store_explicit(&rtc->toward_left, count, memory_order_release);
    tailrtc_mutex_unlock(&rtc->restart_lock);
    return count;
}

static int parse_binding_response(const uint8_t *pkt, size_t n, const uint8_t tx_id[12],
                                  tailrtc_public_addr_t *out, uint16_t *port_out)
{
    if (n < 20u || tailrtc_rd_be16(pkt) != 0x0101u || tailrtc_rd_be32(pkt + 4) != SRFLX_COOKIE ||
        memcmp(pkt + 8, tx_id, 12) != 0) {
        return -1;
    }
    size_t end = 20u + (size_t)tailrtc_rd_be16(pkt + 2);
    if (end > n) {
        return -1;
    }
    size_t off = 20u;
    while (off + 4u <= end) {
        uint16_t type = tailrtc_rd_be16(pkt + off);
        size_t len = tailrtc_rd_be16(pkt + off + 2u);
        const uint8_t *val = pkt + off + 4u;
        if (len > end - off - 4u) {
            return -1;
        }
        if (type == 0x0020u && len >= 8u && val[1] == 0x01u) {
            struct in_addr addr;
            uint16_t port = (uint16_t)(tailrtc_rd_be16(val + 2) ^ (uint16_t)(SRFLX_COOKIE >> 16));
            addr.s_addr = htonl(tailrtc_rd_be32(val + 4) ^ SRFLX_COOKIE);
            if (port == 0 || !inet_ntop(AF_INET, &addr, out->ip, sizeof(out->ip))) {
                return -1;
            }
            *port_out = port;
            return 0;
        }
        off += 4u + ((len + 3u) & ~(size_t)3u);
    }
    return -1;
}

/* A NAT that gives the second server port another mapping would give the peer another one, too. */
#define SRFLX_RESEND_MS 250u
#define SRFLX_ALT_WAIT_MS 300u

static void srflx_send(tailrtc_t *rtc, uint64_t now)
{
    for (int i = 0; i < 2; i++) {
        uint8_t req[20];
        struct sockaddr_storage raw, dest;
        socklen_t dest_len = 0;
        if (rtc->srflx.stun_port[i] == 0 || rtc->srflx.port[i] != 0) continue;
        memset(&raw, 0, sizeof(raw));
        struct sockaddr_in *sin = (struct sockaddr_in *)&raw;
        sin->sin_family = AF_INET;
        sin->sin_port = htons(rtc->srflx.stun_port[i]);
        sin->sin_addr = rtc->srflx.server;
        if (tailrtc_normalize_peer_addr(rtc, &raw, &dest, &dest_len) != 0) continue;
        memset(req, 0, sizeof(req));
        tailrtc_wr_be16(req, 0x0001u);
        tailrtc_wr_be32(req + 4, SRFLX_COOKIE);
        memcpy(req + 8, rtc->srflx.tx_id[i], 12);
        (void)tailrtc_sendto(rtc->sock, req, sizeof(req), 0, (const struct sockaddr *)&dest, dest_len);
    }
    rtc->srflx.next_send_ms = now + SRFLX_RESEND_MS;
}

/* Runs on whichever thread reads the socket: the caller's before the session starts, then the I/O thread. */
void tailrtc_srflx_tick(tailrtc_t *rtc, uint64_t now_ms)
{
    if (!atomic_load_explicit(&rtc->srflx_active, memory_order_acquire)) return;
    tailrtc_mutex_lock(&rtc->restart_lock);
    if (atomic_load_explicit(&rtc->srflx_active, memory_order_relaxed) && now_ms >= rtc->srflx.next_send_ms) {
        srflx_send(rtc, now_ms);
    }
    tailrtc_mutex_unlock(&rtc->restart_lock);
}

int tailrtc_srflx_input(tailrtc_t *rtc, const uint8_t *pkt, size_t n)
{
    if (!atomic_load_explicit(&rtc->srflx_active, memory_order_acquire)) return 0;
    int mine = 0;
    tailrtc_mutex_lock(&rtc->restart_lock);
    for (int i = 0; i < 2 && !mine; i++) {
        tailrtc_public_addr_t got;
        uint16_t port = 0;
        if (rtc->srflx.stun_port[i] != 0 &&
            parse_binding_response(pkt, n, rtc->srflx.tx_id[i], &got, &port) == 0) {
            if (i == 0) memcpy(rtc->srflx.ip, got.ip, sizeof(rtc->srflx.ip));
            if (rtc->srflx.port[i] == 0) rtc->srflx.answered_ms = tailrtc_now_ms();
            rtc->srflx.port[i] = port;
            mine = 1;
        }
    }
    tailrtc_mutex_unlock(&rtc->restart_lock);
    return mine;
}

/* The second answer only tells what kind of NAT this is, so it is not worth a long wait. */
static int srflx_finished(tailrtc_t *rtc, uint64_t now)
{
    tailrtc_mutex_lock(&rtc->restart_lock);
    int done = rtc->srflx.port[0] != 0 &&
        (rtc->srflx.stun_port[1] == 0 || rtc->srflx.port[1] != 0 || now - rtc->srflx.answered_ms >= SRFLX_ALT_WAIT_MS);
    tailrtc_mutex_unlock(&rtc->restart_lock);
    return done;
}

static void srflx_read(tailrtc_t *rtc, int wait_ms)
{
    struct timeval tv = { 0, wait_ms * 1000 };
    fd_set fds;
    FD_ZERO(&fds);
#if !defined(_WIN32)
    if (rtc->sock >= FD_SETSIZE) return;
#endif
    FD_SET(rtc->sock, &fds);
    if (select((int)rtc->sock + 1, &fds, NULL, NULL, &tv) <= 0) return;
    uint8_t pkt[576];
    struct sockaddr_storage from;
    socklen_t from_len = sizeof(from);
    ssize_t n = tailrtc_recvfrom(rtc->sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &from_len);
    if (n > 0) (void)tailrtc_srflx_input(rtc, pkt, (size_t)n);
}

int tailrtc_gather_srflx(tailrtc_t *rtc, const char *stun_ip4, uint16_t stun_port, uint16_t stun_alt_port,
                         int timeout_ms, tailrtc_public_addr_t *out)
{
    struct in_addr server;
    if (!rtc || !stun_ip4 || !stun_port || !out || inet_pton(AF_INET, stun_ip4, &server) != 1) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    tailrtc_mutex_lock(&rtc->restart_lock);
    memset(&rtc->srflx, 0, sizeof(rtc->srflx));
    rtc->srflx.server = server;
    rtc->srflx.stun_port[0] = stun_port;
    rtc->srflx.stun_port[1] = stun_alt_port;
    int failed = tailrtc_random_bytes(rtc->srflx.tx_id[0], sizeof(rtc->srflx.tx_id)) != 0;
    if (!failed) atomic_store_explicit(&rtc->srflx_active, 1, memory_order_release);
    tailrtc_mutex_unlock(&rtc->restart_lock);
    if (failed) return -1;

    const uint64_t deadline = tailrtc_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    for (uint64_t now; (now = tailrtc_now_ms()) < deadline && !srflx_finished(rtc, now);) {
        if (rtc->io_thread_started) {
#if defined(_WIN32)
            Sleep(10);
#else
            struct timespec pause = { 0, 10 * 1000 * 1000 };
            (void)nanosleep(&pause, NULL);
#endif
        } else {
            tailrtc_srflx_tick(rtc, now);
            srflx_read(rtc, 20);
        }
    }

    tailrtc_mutex_lock(&rtc->restart_lock);
    atomic_store_explicit(&rtc->srflx_active, 0, memory_order_release);
    if (rtc->srflx.port[0] != 0) {
        memcpy(out->ip, rtc->srflx.ip, sizeof(out->ip));
        out->port = rtc->srflx.port[0];
        out->alt_port = rtc->srflx.port[1] != 0 ? rtc->srflx.port[1] : rtc->srflx.port[0];
        atomic_store_explicit(&rtc->nat_punch, 1, memory_order_release);
    }
    tailrtc_mutex_unlock(&rtc->restart_lock);
    return out->port != 0 ? 0 : -1;
}
