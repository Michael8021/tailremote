/*
 * Server-reflexive candidate discovery (RFC 5389 Binding) for hosts behind NAT.
 * Runs on the session's own media socket, so the mapping it learns is the one
 * later ICE checks use. Only the remote-assist path calls it.
 */
#include "tailrtc_internal.h"

#include <string.h>
#if !defined(_WIN32)
#include <sys/select.h>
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
    int ttl = begin && now_ms - rtc->punch_start_ms < PUNCH_NEAR_MS ? PUNCH_NEAR_TTL : 128;
    (void)tailrtc_setsockopt(rtc->sock, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl));
#if defined(__APPLE__)
    if (rtc->is_dual_stack) {
        (void)tailrtc_setsockopt(rtc->sock, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &ttl, sizeof(ttl));
    }
#endif
}

static int parse_binding_response(const uint8_t *pkt, size_t n, const uint8_t tx_id[12],
                                  char *ip_out, size_t ip_cap, uint16_t *port_out)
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
            if (port == 0 || !inet_ntop(AF_INET, &addr, ip_out, (socklen_t)ip_cap)) {
                return -1;
            }
            *port_out = port;
            return 0;
        }
        off += 4u + ((len + 3u) & ~(size_t)3u);
    }
    return -1;
}

int tailrtc_gather_srflx(tailrtc_t *rtc, const char *stun_ip4, uint16_t stun_port, int timeout_ms,
                         char *ip_out, size_t ip_cap, uint16_t *port_out)
{
    if (!rtc || !stun_ip4 || !ip_out || !port_out || rtc->io_thread_started) {
        return -1;
    }
    struct sockaddr_storage raw, dest;
    socklen_t dest_len = 0;
    memset(&raw, 0, sizeof(raw));
    struct sockaddr_in *sin = (struct sockaddr_in *)&raw;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(stun_port);
    if (inet_pton(AF_INET, stun_ip4, &sin->sin_addr) != 1 ||
        tailrtc_normalize_peer_addr(rtc, &raw, &dest, &dest_len) != 0) {
        return -1;
    }

    uint8_t req[20];
    memset(req, 0, sizeof(req));
    tailrtc_wr_be16(req, 0x0001u);
    tailrtc_wr_be32(req + 4, SRFLX_COOKIE);
    if (tailrtc_random_bytes(req + 8, 12) != 0) {
        return -1;
    }

    const uint64_t deadline = tailrtc_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0);
    uint64_t next_send = 0;
    for (;;) {
        uint64_t now = tailrtc_now_ms();
        if (now >= deadline) {
            return -1;
        }
        if (now >= next_send) {
            (void)tailrtc_sendto(rtc->sock, req, sizeof(req), 0, (const struct sockaddr *)&dest, dest_len);
            next_send = now + 250u;
        }
        uint64_t until = next_send < deadline ? next_send : deadline;
        uint64_t wait = until - now;
        struct timeval tv;
        tv.tv_sec = (long)(wait / 1000u);
        tv.tv_usec = (int)((wait % 1000u) * 1000u);
        fd_set fds;
        FD_ZERO(&fds);
#if !defined(_WIN32)
        if (rtc->sock >= FD_SETSIZE) {
            return -1;
        }
#endif
        FD_SET(rtc->sock, &fds);
        if (select((int)rtc->sock + 1, &fds, NULL, NULL, &tv) <= 0) {
            continue;
        }
        uint8_t pkt[576];
        struct sockaddr_storage from;
        socklen_t from_len = sizeof(from);
        ssize_t n = tailrtc_recvfrom(rtc->sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &from_len);
        if (n > 0 && parse_binding_response(pkt, (size_t)n, req + 8, ip_out, ip_cap, port_out) == 0) {
            rtc->nat_punch = 1;
            return 0;
        }
    }
}
