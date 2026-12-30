/* Test host for latency.mjs: the real engine with video and sound. One offer on stdin; the answer,
 * a NUL and its start time in ms on stdout.  usage: host <ip> <h264 with access unit delimiters> */
#include "tailrtc.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile int gone, want_key;
static double started;
static tailrtc_t *rtc;

/* The clock that Node's process.hrtime reads. */
#ifdef __APPLE__
#define STEADY CLOCK_MONOTONIC_RAW
#else
#define STEADY CLOCK_MONOTONIC
#endif
static double now_ms(void) {
    struct timespec t;
    clock_gettime(STEADY, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}
static void wait_until(double *next, double step) {
    *next += step;
    double left = *next - now_ms();
    if (left > 0) usleep((useconds_t)(left * 1000));
    else *next = now_ms();
}
static void on_down(void *u) { (void)u; gone = 1; }
static void on_key(void *u) { (void)u; want_key = 1; }
static void *send_sound(void *u) {
    static const uint8_t silence[] = {0xFC, 0xFF, 0xFE};
    for (double next = now_ms(); !gone; wait_until(&next, 20))
        tailrtc_send_audio_packet(rtc, silence, sizeof(silence), (uint32_t)((now_ms() - started) * 48));
    return u;
}
int main(int argc, char **argv) {
    static char offer[65536], answer[32768];
    if (argc != 3) return 2;
    alarm(120); /* never outlives a broken test */
    offer[fread(offer, 1, sizeof(offer) - 1, stdin)] = 0;
    tailrtc_config_t cfg = {0};
    cfg.on_disconnected = on_down;
    cfg.on_request_keyframe = on_key;
    cfg.max_bitrate_bps = 25000000;
    rtc = tailrtc_create(&cfg);
    const char *ips[] = {argv[1]};
    if (!rtc || tailrtc_handle_offer(rtc, offer, ips, 1, answer, sizeof(answer)) != 0) return 4;
    started = now_ms();
    printf("%s%c%.3f\n", answer, 0, started);
    fflush(stdout);

    FILE *f = fopen(argv[2], "rb");
    if (!f) return 5;
    fseek(f, 0, SEEK_END);
    size_t len = (size_t)ftell(f), count = 0;
    rewind(f);
    uint8_t *data = malloc(len);
    size_t *au = malloc(sizeof(size_t) * 10000);
    if (fread(data, 1, len, f) != len) return 5;
    for (size_t i = 0; i + 4 < len && count < 9999; i++)
        if (!data[i] && !data[i + 1] && !data[i + 2] && data[i + 3] == 1 && (data[i + 4] & 31) == 9) au[count++] = i;
    au[count] = len;

    pthread_t sound;
    int sending = 0;
    size_t i = 0;
    for (double next = now_ms(); !gone; wait_until(&next, 1000.0 / 60)) {
        tailrtc_stats_t st;
        tailrtc_get_stats(rtc, &st);
        if (!st.connected) continue;
        if (!sending) sending = pthread_create(&sound, NULL, send_sound, NULL) == 0;
        if (want_key) { want_key = 0; i = 0; }
        tailrtc_video_frame_t frame = {0};
        frame.codec = TAILRTC_CODEC_H264;
        frame.data = data + au[i];
        frame.len = au[i + 1] - au[i];
        frame.is_keyframe = i == 0;
        frame.rtp_timestamp_90khz = (uint32_t)((now_ms() - started) * 90);
        tailrtc_send_video_frame_ex(rtc, &frame);
        i = (i + 1) % count;
    }
    return 0;
}
