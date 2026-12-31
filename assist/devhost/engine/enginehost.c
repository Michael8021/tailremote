/* Test peer: answers SDP offers with the real TailRTC engine and streams a looped H.264 file.
 * usage: enginehost <stun-ip> <stun-port> <stun-alt-port> <host-ip> <file.h264> <fps>
 * With TR_GATEWAY set, it asks that router to open its port.
 * With TR_FILES set, messages of the "files" channel go to and from that loopback port, each with
 * its length (4 bytes, big endian) in front.
 * Each offer on stdin and each answer on stdout ends with a NUL. Later offers restart ICE. */
#include "tailrtc.h"
#include "RouterPort.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int gone;
static volatile int want_key;
static void on_dc(void *u, const uint8_t *d, size_t n) {
    (void)u;
    fprintf(stderr, "input %zu bytes %.*s\n", n, (int)(n < 60 ? n : 60), d[0] >= 32 ? (const char *)d : "(binary)");
}
static int files = -1;
/* The app has its own memory for what arrives; here the loopback connection's is enough. */
static int write_all(const uint8_t *d, size_t n) {
    while (n > 0) {
        ssize_t k = write(files, d, n);
        if (k <= 0) return 0;
        d += k;
        n -= (size_t)k;
    }
    return 1;
}
static int read_all(uint8_t *d, size_t n) {
    while (n > 0) {
        ssize_t k = read(files, d, n);
        if (k <= 0) return 0;
        d += k;
        n -= (size_t)k;
    }
    return 1;
}
static void on_bulk(void *u, const uint8_t *d, size_t n) {
    (void)u;
    uint32_t size = htonl((uint32_t)n);
    if (write_all((const uint8_t *)&size, 4)) write_all(d, n);
}
static void on_up(void *u) { (void)u; fprintf(stderr, "connected\n"); }
static void on_down(void *u) { (void)u; gone = 1; }
static void on_key(void *u) { (void)u; want_key = 1; }
static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static tailrtc_t *rtc;
static const char *ips[1];
static char public_lines[480];
static char **args;
static char offer[65536], answer[32768];
static int read_offer(void) {
    size_t n = 0;
    for (int c; n < sizeof(offer) - 1 && (c = getchar()) != 0; offer[n++] = (char)c) if (c == EOF) return 0;
    offer[n] = 0;
    return 1;
}
/* Keeps what it knew when the server does not answer. The same lines as Session::findPublicAddress. */
static void find_public_address(int timeout_ms) {
    tailrtc_public_addr_t a;
    if (tailrtc_gather_srflx(rtc, args[1], (uint16_t)atoi(args[2]), (uint16_t)atoi(args[3]), timeout_ms, &a) != 0) return;
    fprintf(stderr, "public ports %u %u\n", a.port, a.alt_port);
    int n = snprintf(public_lines, sizeof(public_lines), "a=candidate:99 1 udp 1694498815 %s %u typ srflx raddr 0.0.0.0 rport 0\r\n", a.ip, a.port);
    if (a.alt_port != a.port)
        snprintf(public_lines + n, sizeof(public_lines) - (size_t)n, "a=candidate:98 1 udp 1694498559 %s %u typ srflx raddr 0.0.0.0 rport 0\r\n", a.ip, a.alt_port);
    size_t used = strlen(public_lines);
    (void)tailrtc_probe_line(rtc, public_lines + used, sizeof(public_lines) - used);
}
/* AssistRouter.cpp does this in the app. */
static void open_router_port(void) {
    tr_router_t r;
    tailrtc_public_addr_t a;
    const char *gateway = getenv("TR_GATEWAY");
    if (!gateway || tailrtc_gather_srflx(rtc, args[1], (uint16_t)atoi(args[2]), 0, 1000, &a) != 0) return;
    int rc = tr_router_find(gateway, &r);
    if (rc == 0) rc = strcmp(r.external_ip, a.ip) == 0 ? tr_router_open_port(&r, tailrtc_local_port(rtc), a.port, 600) : -2;
    fprintf(stderr, "router port %d\n", rc);
    size_t n = strlen(public_lines);
    if (rc == 0) snprintf(public_lines + n, sizeof(public_lines) - n, "a=candidate:96 1 udp 1694499071 %s %u typ host generation 0\r\n", a.ip, a.port);
}
static void print_answer(void) {
    char *eoc = strstr(answer, "a=end-of-candidates");
    if (eoc) printf("%.*s%s%s", (int)(eoc - answer), answer, public_lines, eoc);
    else printf("%s", answer);
    putchar(0);
    fflush(stdout);
}
static void *send_files(void *u) {
    static uint8_t message[65536];
    uint32_t size;
    while (read_all((uint8_t *)&size, 4) && (size = ntohl(size)) <= sizeof(message) && read_all(message, size)) {
        int rc;
        while ((rc = tailrtc_send_bulk(rtc, message, size)) == -3) usleep(2000);
        if (rc != 0) fprintf(stderr, "files: send %d\n", rc);
    }
    return u;
}
static void open_files(void) {
    const char *port = getenv("TR_FILES");
    if (!port) return;
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons((uint16_t)atoi(port));
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int one = 1;
    files = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(files, (struct sockaddr *)&to, sizeof(to)) != 0) exit(6);
    setsockopt(files, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    pthread_t sender;
    pthread_create(&sender, NULL, send_files, NULL);
}
static void *later_offers(void *u) {
    while (read_offer()) {
        find_public_address(1000);
        int rc = tailrtc_renegotiate_offer(rtc, offer, ips, 1, answer, sizeof(answer));
        fprintf(stderr, "ice restart %d\n", rc);
        if (rc != 0) answer[0] = 0;
        fprintf(stderr, "opening toward %d ports\n", tailrtc_open_toward(rtc, offer));
        print_answer();
    }
    return u;
}
int main(int argc, char **argv) {
    if (argc != 7) return 2;
    args = argv;
    if (!read_offer()) return 2;
    tailrtc_config_t cfg = {0};
    cfg.on_datachannel_message = on_dc;
    cfg.on_bulk_message = on_bulk;
    cfg.on_connected = on_up;
    cfg.on_disconnected = on_down;
    cfg.on_request_keyframe = on_key;
    cfg.max_bitrate_bps = 20000000;
    rtc = tailrtc_create(&cfg);
    if (!rtc) return 3;
    open_files();
    find_public_address(1500);
    open_router_port();
    ips[0] = argv[4];
    if (tailrtc_handle_offer(rtc, offer, ips, 1, answer, sizeof(answer)) != 0) return 4;
    print_answer();
    pthread_t reader;
    pthread_create(&reader, NULL, later_offers, NULL);

    FILE *f = fopen(argv[5], "rb");
    if (!f) return 5;
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f);
    rewind(f);
    uint8_t *data = malloc(len + 4);
    if (fread(data, 1, len, f) != len) return 5;
    /* The file is encoded with access unit delimiters: NAL type 9 starts every frame. */
    size_t *au = malloc(sizeof(size_t) * 10000), count = 0;
    for (size_t i = 0; i + 4 < len && count < 9999; i++)
        if (!data[i] && !data[i + 1] && !data[i + 2] && data[i + 3] == 1 && (data[i + 4] & 31) == 9) au[count++] = i;
    au[count] = len;
    int fps = atoi(argv[6]);
    uint64_t t0 = now_us(), started = t0;
    fprintf(stderr, "started %.3f\n", (double)started / 1e3); /* RTP time 0, for latency */
    size_t i = 0, sent = 0;
    while (!gone) {
        tailrtc_stats_t st;
        tailrtc_get_stats(rtc, &st);
        if (!st.connected && now_us() - started > 20000000u) break;
        if (st.connected) {
            if (want_key) { want_key = 0; i = 0; }
            tailrtc_video_frame_t fr = {0};
            fr.codec = TAILRTC_CODEC_H264;
            fr.data = data + au[i];
            fr.len = au[i + 1] - au[i];
            fr.is_keyframe = i == 0;
            fr.rtp_timestamp_90khz = (uint32_t)((now_us() - started) * 9 / 100);
            tailrtc_send_video_frame_ex(rtc, &fr);
            i = (i + 1) % count;
            if (++sent % (size_t)(fps * 5) == 0)
                fprintf(stderr, "frames %zu rtt %.1f ms bwe %u kbps\n", sent, st.rtt_ms, st.available_outgoing_bitrate_bps / 1000);
        }
        t0 += 1000000u / (unsigned)fps;
        uint64_t now = now_us();
        if (t0 > now) usleep((useconds_t)(t0 - now)); else t0 = now;
    }
    tailrtc_destroy(rtc);
    _exit(0); /* The reader still waits on stdin. */
}
