#include "tailrtc_internal.h"

#include <errno.h>
#include <string.h>

int tailrtc_maybe_send_rtcp_sr(tailrtc_t *rtc)
{
    if (!atomic_load_explicit(&rtc->connected, memory_order_acquire) || !rtc->has_remote_addr) {
        return 0;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return 0;
    }

    int sent_count = 0;
    _Alignas(4) uint8_t sr_buf[128];
    int sr_len = 0;

    tailrtc_mutex_lock(&rtc->send_lock);
    if (rtc->rtp_sender.packets_sent > 0) {
        sr_len = tailrtc_rtcp_build_sr(&rtc->rtp_sender,
                                       tailrtc_now_unix_us(),
                                       tailrtc_media_now_ms(),
                                       sr_buf,
                                       sizeof(sr_buf));
    }
    tailrtc_mutex_unlock(&rtc->send_lock);

    if (sr_len > 0) {
        int rc = tailrtc_srtp_protect_rtcp(srtp, sr_buf, &sr_len, (int)sizeof(sr_buf));
        if (rc == 0) {
            (void)tailrtc_sendto(rtc->sock, sr_buf, (size_t)sr_len, 0,
                         (const struct sockaddr *)&rtc->remote_addr,
                         rtc->remote_addr_len);
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->rtcp_sr_sent++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            sent_count++;
        }
    }

    /* Emit audio RTCP SR (48 kHz clock) independently when audio is active */
    if (rtc->audio_rtp_sender.packets_sent > 0) {
        _Alignas(4) uint8_t asr_buf[128];
        tailrtc_mutex_lock(&rtc->send_lock);
        int asr_len = tailrtc_rtcp_build_sr_clock(&rtc->audio_rtp_sender,
                                                  48000u,
                                                  tailrtc_now_unix_us(),
                                                  tailrtc_media_now_ms(),
                                                  asr_buf,
                                                  sizeof(asr_buf));
        tailrtc_mutex_unlock(&rtc->send_lock);
        if (asr_len > 0 &&
            tailrtc_srtp_protect_rtcp(srtp, asr_buf, &asr_len, (int)sizeof(asr_buf)) == 0) {
            (void)tailrtc_sendto(rtc->sock, asr_buf, (size_t)asr_len, 0,
                         (const struct sockaddr *)&rtc->remote_addr,
                         rtc->remote_addr_len);
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->rtcp_sr_sent++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            sent_count++;
        }
    }

    return sent_count;
}

static int is_path_actively_impaired(const tailrtc_t *rtc)
{
    int in_overuse = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE || rtc->bwe.rate_state == 2);
    return (in_overuse || rtc->bwe.qdelay_ms >= 35.0 || rtc->bwe.last_loss_rate >= 0.02);
}

static double clamp_f64(double v, double lo, double hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static int is_path_impaired_within(const tailrtc_t *rtc, uint64_t now_us, uint64_t hold_us)
{
    if (is_path_actively_impaired(rtc)) return 1;
    if (rtc->last_impairment_us > 0 && now_us <= rtc->last_impairment_us + hold_us) return 1;
    if (rtc->bwe.had_overuse &&
        (rtc->bwe.last_decrease_us <= 0 ||
         (int64_t)now_us <= rtc->bwe.last_decrease_us + (int64_t)hold_us)) {
        return 1;
    }
    return 0;
}

static int is_path_impaired(const tailrtc_t *rtc, uint64_t now_us)
{
    return is_path_impaired_within(rtc, now_us, 3000000ULL);
}

/* A full link delays every packet for as long as it is full. A Wi-Fi radio that
 * holds packets and then releases them delays only some, although the rate
 * controller may call both overuse. So look at the least delayed packet of each
 * feedback: the link is full when even that one stays late, or on loss. */
static int is_path_congested(tailrtc_t *rtc, uint64_t now_us)
{
    int late = rtc->bwe.last_min_q_ms >= 20.0 &&
               rtc->bwe.sent_bps >= 600000.0; /* a trickle cannot fill a link */
    if (!late) {
        rtc->standing_queue_since_us = 0;
    } else if (rtc->standing_queue_since_us == 0) {
        rtc->standing_queue_since_us = rtc->bwe.last_owd_us;
    }
    if (rtc->bwe.last_loss_rate >= 0.02 ||
        (late && rtc->bwe.last_owd_us - rtc->standing_queue_since_us >= 200000LL)) {
        rtc->last_congestion_us = now_us;
        tailrtc_bwe_forget_link(&rtc->bwe);
    }
    return rtc->last_congestion_us > 0 && now_us - rtc->last_congestion_us <= 500000ULL;
}

/* Rate that puts the queued video on the wire within 20 ms, kept until the
 * queue is empty and bounded by what the link has been seen to deliver. */
static void update_drain_rate(tailrtc_t *rtc, uint32_t queued_packets, uint64_t now_us)
{
    if (queued_packets == 0u || is_path_congested(rtc, now_us)) {
        rtc->pacer_drain_bps = 0.0;
        return;
    }
    double bps = (double)queued_packets * 1200.0 * 8.0 / 0.020;
    double cap = rtc->bwe.link_bps * 0.85; /* 0 until measured: keep the old rate */
    bps = clamp_f64(bps, 0.0, cap < 60000000.0 ? cap : 60000000.0);
    if (bps > rtc->pacer_drain_bps) rtc->pacer_drain_bps = bps;
}

static int is_clean_lan_path(const tailrtc_t *rtc, uint64_t now_us)
{
    double base_rtt = (rtc->bwe.min_rtt_ms > 0.0) ? rtc->bwe.min_rtt_ms : rtc->io_rtt_ms;
    /* A path that has been full is not one that takes anything at once. */
    return (base_rtt < 15.0 && rtc->bwe.cap_bps <= 0.0 && !is_path_impaired(rtc, now_us));
}

/* The bounds in every video packet stay 0/0: show a frame when it arrives.
 * With any other maximum Chrome queues frames up to it, and after one network
 * stall that queue stays full, so the picture lags for the rest of the motion. */
void tailrtc_update_playout_delay(tailrtc_t *rtc, double rtt_ms)
{
    (void)rtt_ms;
    if (!rtc) return;
    if (rtc->last_audio_send_us > 0 &&
        (!atomic_load_explicit(&rtc->audio_enabled, memory_order_acquire) ||
         tailrtc_now_us() - rtc->last_audio_send_us > 2000000ULL)) {
        rtc->last_audio_send_us = 0;
    }
    tailrtc_rtp_sender_set_playout_delay_bounds(&rtc->rtp_sender, 0u, 0u);
}

#include "bwe/pacer.h"

static uint32_t rtp_header_ts(const uint8_t *hdr)
{
    return ((uint32_t)hdr[4] << 24) |
           ((uint32_t)hdr[5] << 16) |
           ((uint32_t)hdr[6] << 8)  |
           (uint32_t)hdr[7];
}

static int nack_spans_video_gap(const tailrtc_t *rtc, const uint16_t *seqs, size_t count)
{
    const uint64_t last = atomic_load_explicit(&rtc->last_kf_req_ms, memory_order_relaxed);
    const tailrtc_rtp_hist_entry_t *first = NULL;
    for (size_t i = 0; i < count; i++) {
        uint16_t seq = seqs[i];
        const tailrtc_rtp_hist_entry_t *entry = &rtc->rtp_history[seq & TAILRTC_HISTORY_MASK];
        if (!entry->valid || entry->seq != seq || entry->send_ms <= last) {
            first = NULL;
            continue;
        }
        if (!first || seq != (uint16_t)(seqs[i - 1] + 1u)) first = entry;
        if ((uint16_t)(seq - first->seq) >= 3u && entry->send_ms >= first->send_ms + 120u &&
            rtp_header_ts(first->data) != rtp_header_ts(entry->data)) {
            return 1;
        }
    }
    return 0;
}

/* Sends a packet from the history once more. Returns the bytes sent, or 0. */
static size_t send_again(tailrtc_t *rtc, tailrtc_srtp_t *srtp, tailrtc_rtp_hist_entry_t *entry, uint64_t now_ms)
{
    _Alignas(4) uint8_t rtx_buf[TAILRTC_SLAB_SLOT_SIZE];
    int has_twcc = (entry->twcc_offset >= 16u &&
                    (size_t)entry->twcc_offset + 2u <= entry->hdr_len);
    uint16_t cand_twcc_seq = rtc->twcc_seq;
    uint16_t cand_rtx_seq = rtc->rtx_seq;

    int pkt_len = tailrtc_rtp_build_rtx_packet(
        entry->data,
        entry->hdr_len,
        entry->payload_len,
        rtc->offer.rtx_pt,
        rtc->rtx_ssrc,
        cand_rtx_seq,
        entry->twcc_offset,
        has_twcc ? cand_twcc_seq : 0u,
        rtx_buf,
        TAILRTC_SLAB_SLOT_SIZE - 32u);
    if (pkt_len <= 0) {
        return 0;
    }
    if (tailrtc_srtp_protect_rtp(srtp, rtx_buf, &pkt_len, (int)sizeof(rtx_buf)) != 0 ||
        pkt_len <= 0) {
        return 0;
    }
    rtc->rtx_seq = (uint16_t)(cand_rtx_seq + 1u);

    ssize_t sent = tailrtc_sendto(rtc->sock, rtx_buf, (size_t)pkt_len, 0,
                          (const struct sockaddr *)&rtc->remote_addr,
                          rtc->remote_addr_len);
    if (sent <= 0) {
        return 0;
    }
    if (has_twcc) {
        rtc->twcc_seq = (uint16_t)(cand_twcc_seq + 1u);
        tailrtc_bwe_on_packet_sent(&rtc->bwe, cand_twcc_seq, (int64_t)tailrtc_now_us(), (uint16_t)sent, 1);
    }
    entry->last_rtx_ms = now_ms;
    return (size_t)sent;
}

static void count_retransmitted(tailrtc_t *rtc, uint64_t pkts, uint64_t bytes)
{
    tailrtc_mutex_lock(&rtc->stats_lock);
    rtc->retransmitted_packets_sent += pkts;
    rtc->retransmitted_bytes_sent += bytes;
    atomic_fetch_add_explicit(&rtc->packets_sent, pkts, memory_order_relaxed);
    atomic_fetch_add_explicit(&rtc->bytes_sent, bytes, memory_order_relaxed);
    tailrtc_mutex_unlock(&rtc->stats_lock);
}

/* A lost packet costs a round trip, and every frame after it waits too. So on a
 * path that loses packets without being full, each frame is sent a second time
 * before anyone asks. Browsers do not take part in any other error correction
 * for this, but they all accept a retransmission they did not request. */
enum {
    REPEAT_AFTER_LOSS_US = 10000000, /* how long one loss keeps this on */
    REPEAT_DELAY_US = 4000,          /* so that one burst of loss does not take both */
    REPEAT_BUDGET_BYTES = 65536
};

static int repeats_wanted(const tailrtc_t *rtc, uint64_t now_us)
{
    return rtc->offer.rtx_pt != 0 && rtc->last_stray_loss_us > 0 &&
           now_us - rtc->last_stray_loss_us <= REPEAT_AFTER_LOSS_US &&
           rtc->bwe.last_min_q_ms < 20.0 && rtc->bwe.rate_state != 2;
}

/* A full queue also loses packets, but then a repeat would only fill it more. */
static void note_loss(tailrtc_t *rtc, uint64_t now_us)
{
    if (rtc->bwe.qdelay_ms >= 20.0 || rtc->bwe.rate_state == 2 ||
        (rtc->bwe.last_overuse_us > 0 && (int64_t)now_us - rtc->bwe.last_overuse_us < 1000000LL)) {
        return;
    }
    if (rtc->last_stray_loss_us == 0 || now_us - rtc->last_stray_loss_us > REPEAT_AFTER_LOSS_US) {
        rtc->stray_losses = 0;
    }
    rtc->stray_losses++;
    rtc->last_stray_loss_us = now_us;
}

/* When loss keeps coming and asking again takes two frames or more, half the
 * detail without freezes is better than all of it with them. */
static void update_repeat_reserve(tailrtc_t *rtc, uint64_t now_us)
{
    int reserve = rtc->offer.rtx_pt != 0 && rtc->stray_losses >= 3u && rtc->io_rtt_ms >= 30.0 &&
                  now_us - rtc->last_stray_loss_us <= REPEAT_AFTER_LOSS_US;
    if (reserve == rtc->repeat_reserve) return;
    rtc->repeat_reserve = reserve;
    tailrtc_fire_target_bitrate(rtc, rtc->bwe.target_bps);
}

/* What the target bitrate leaves unused may go into repeats. */
static void refill_repeat_budget(tailrtc_t *rtc, uint64_t now_us)
{
    double dt = rtc->repeat_refill_us > 0 ? (double)(now_us - rtc->repeat_refill_us) / 1e6 : 0.0;
    rtc->repeat_refill_us = now_us;
    rtc->repeat_budget_bytes = clamp_f64(rtc->repeat_budget_bytes + rtc->bwe.target_bps / 8.0 * dt,
                                         -REPEAT_BUDGET_BYTES, REPEAT_BUDGET_BYTES);
}

static void repeat_after_frame(tailrtc_t *rtc, uint16_t last_seq, uint64_t now_us)
{
    uint16_t end = (uint16_t)(last_seq + 1u);
    if (!repeats_wanted(rtc, now_us)) {
        rtc->repeat_next = end;
        rtc->repeat_due_us = 0;
    } else if (rtc->repeat_due_us == 0) {
        rtc->repeat_due_us = now_us + REPEAT_DELAY_US;
    }
    rtc->repeat_end = end;
}

/* Returns how long to wait for what is left, or 0. */
static uint64_t send_repeats(tailrtc_t *rtc, tailrtc_srtp_t *srtp, uint64_t now_us)
{
    if (rtc->repeat_due_us == 0) return 0;
    if (now_us < rtc->repeat_due_us) return rtc->repeat_due_us - now_us;
    uint16_t count = (uint16_t)(rtc->repeat_end - rtc->repeat_next);
    /* All or nothing: a frame with a part missing cannot be shown. */
    int affordable = count <= TAILRTC_HISTORY_MASK &&
                     rtc->repeat_budget_bytes >= (double)count * 1200.0;
    uint64_t pkts = 0, bytes = 0, now_ms = tailrtc_now_ms();
    for (; affordable && rtc->repeat_next != rtc->repeat_end; rtc->repeat_next++) {
        if (rtc->pacer_tokens_bytes < 0.0) break;
        tailrtc_rtp_hist_entry_t *entry = &rtc->rtp_history[rtc->repeat_next & TAILRTC_HISTORY_MASK];
        if (!entry->valid || entry->seq != rtc->repeat_next || entry->last_rtx_ms > 0) continue;
        size_t sent = send_again(rtc, srtp, entry, now_ms);
        rtc->pacer_tokens_bytes -= (double)sent;
        rtc->repeat_budget_bytes -= (double)sent;
        pkts += sent > 0;
        bytes += sent;
    }
    if (pkts > 0) count_retransmitted(rtc, pkts, bytes);
    if (affordable && rtc->repeat_next != rtc->repeat_end) return 1000;
    rtc->repeat_next = rtc->repeat_end;
    rtc->repeat_due_us = 0;
    return 0;
}

static void handle_nack_retransmissions(tailrtc_t *rtc,
                                        const uint16_t *seqs,
                                        size_t seq_count,
                                        int retain)
{
    if (rtc->offer.rtx_pt == 0 || !rtc->has_remote_addr ||
        !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        return;
    }
    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return;
    }

    refill_pacer_tokens(rtc, NULL, NULL, NULL);

    int congested = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE ||
                     rtc->bwe.rate_state == 2 ||
                     rtc->bwe.qdelay_ms >= 40.0);
    double rtt_est = (rtc->io_rtt_ms > 0.0) ? rtc->io_rtt_ms : 20.0;
    uint64_t rtx_cooldown_ms = (uint64_t)(0.65 * rtt_est);
    if (rtx_cooldown_ms < 10ULL) {
        rtx_cooldown_ms = 10ULL;
    } else if (rtx_cooldown_ms > 60ULL) {
        rtx_cooldown_ms = 60ULL;
    }
    int low_rtt = (rtc->io_rtt_ms > 0.0 && rtc->io_rtt_ms < 15.0);
    double rtx_burst = low_rtt
        ? (congested ? 16384.0 : 24576.0)
        : (congested ? 24576.0 : 40960.0);
    uint64_t rtx_max_pkts = low_rtt
        ? (congested ? 16u : 24u)
        : (congested ? 24u : 40u);

    if (rtc->last_audio_send_us) {
        rtx_burst = 4096.0;
        rtx_max_pkts = rtc->rtx_remaining;
    }
    double rtx_min_tokens = -rtx_burst;
    uint64_t now_ms = tailrtc_now_ms();
    uint64_t rtx_pkts = 0;
    uint64_t rtx_bytes = 0;
    int missing_from_history = 0;

    uint64_t last_kf = atomic_load_explicit(&rtc->last_kf_req_ms, memory_order_relaxed);
    const int pending = seqs == rtc->rtx_pending;
    int prioritize_new = !pending &&
        (rtc->last_audio_send_us || atomic_load_explicit(&rtc->pace_video_bursts, memory_order_relaxed));
    size_t end = prioritize_new ? 2 * seq_count : seq_count;
    for (size_t i = 0; i < end; i++) {
        int full = rtx_pkts >= rtx_max_pkts || rtc->pacer_tokens_bytes <= rtx_min_tokens;
        if (full && (!rtc->last_audio_send_us || !retain ||
                     rtc->rtx_pending_count == sizeof(rtc->rtx_pending) / sizeof(uint16_t))) break;
        uint16_t orig_seq = seqs[i < seq_count ? i : i - seq_count];
        tailrtc_rtp_hist_entry_t *entry = &rtc->rtp_history[orig_seq & TAILRTC_HISTORY_MASK];
        if (!entry->valid || entry->seq != orig_seq) {
            missing_from_history = 1;
            continue;
        }
        if ((full || pending) && entry->send_ms <= last_kf) continue;
        if (now_ms < entry->send_ms || (now_ms - entry->send_ms) > 2000ULL) {
            missing_from_history = 1;
            continue;
        }
        if (prioritize_new && (i >= seq_count) != (entry->last_rtx_ms != 0)) continue;
        if (entry->last_rtx_ms > 0 && now_ms >= entry->last_rtx_ms &&
            (now_ms - entry->last_rtx_ms) < rtx_cooldown_ms) {
            continue;
        }

        if (full) {
            if (entry->last_rtx_ms && now_ms - entry->last_rtx_ms < rtt_est) continue;
            unsigned j = 0;
            while (j < rtc->rtx_pending_count && rtc->rtx_pending[j] != orig_seq) j++;
            if (j == rtc->rtx_pending_count) rtc->rtx_pending[rtc->rtx_pending_count++] = orig_seq;
            continue;
        }
        size_t sent = send_again(rtc, srtp, entry, now_ms);
        if (sent > 0) {
            rtc->pacer_tokens_bytes -= (double)sent;
            if (rtc->pacer_tokens_bytes < rtx_min_tokens) {
                rtc->pacer_tokens_bytes = rtx_min_tokens;
            }
            rtx_pkts++;
            rtx_bytes += (uint64_t)sent;
        }
    }

    if (rtx_pkts > 0) {
        if (rtc->last_audio_send_us) rtc->rtx_remaining -= (unsigned)rtx_pkts;
        count_retransmitted(rtc, rtx_pkts, rtx_bytes);
    }
    if (missing_from_history) {
        tailrtc_fire_request_keyframe(rtc);
    }
}

void tailrtc_handle_rtcp_packet(tailrtc_t *rtc, uint8_t *rx_buf, size_t len)
{
    int rtcp_len = (int)len;
    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    int urc = srtp ? tailrtc_srtp_unprotect_rtcp(srtp, rx_buf, &rtcp_len) : -1;
    if (urc == 0) {
        tailrtc_rtcp_events_t ev;
        tailrtc_rtcp_parse_compound(rx_buf, (size_t)rtcp_len,
                                    rtc->video_ssrc, rtc->audio_ssrc, tailrtc_now_unix_us(),
                                    &rtc->fir_state, &ev);
        uint64_t now_us = tailrtc_now_us();
        if (ev.rr_loss) rtc->red_until_us = now_us + 8000000u;
        int update_pd = 0;
        if (ev.got_rr || ev.got_pli || ev.got_fir || ev.got_nack) {
            tailrtc_mutex_lock(&rtc->stats_lock);
            if (ev.got_rr) {
                rtc->rtcp_rr_received++;
                if (ev.rtt_ms > 0.0) {
                    rtc->rtt_ms = ev.rtt_ms;
                    rtc->io_rtt_ms = ev.rtt_ms;
                }
            }
            if (ev.got_pli) rtc->pli_count++;
            if (ev.got_fir) rtc->fir_count++;
            if (ev.got_nack) rtc->nack_count++;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            if (ev.got_nack && ev.nack_seq_count >= 4u) {
                rtc->last_impairment_us = now_us;
                update_pd = 1;
            }
            if (ev.got_pli || ev.got_fir) {
                rtc->last_impairment_us = now_us;
                update_pd = 1;
            }
            if (ev.got_rr && ev.rtt_ms > 0.0) {
                tailrtc_bwe_on_rtt(&rtc->bwe, ev.rtt_ms, (int64_t)now_us);
                update_pd = 1;
            }
        }
        if (ev.got_nack && ev.nack_seq_count > 0) {
            note_loss(rtc, now_us);
            tailrtc_drain_audio_ring(rtc);
            int gap = ev.nack_seq_count >= 4u && nack_spans_video_gap(rtc, ev.nack_seqs, ev.nack_seq_count);
            if (gap) {
                rtc->rtx_pending_count = 0;
                tailrtc_fire_request_keyframe(rtc);
            }
            handle_nack_retransmissions(rtc, ev.nack_seqs, ev.nack_seq_count, !gap);
        }
        if (ev.got_twcc && ev.twcc_pkt && ev.twcc_len >= 20u) {
            uint32_t new_bps = 0;
            int notify = tailrtc_bwe_on_twcc_feedback(
                &rtc->bwe, ev.twcc_pkt, ev.twcc_len,
                (int64_t)now_us, &new_bps);
            if (notify >= 0) {
                tailrtc_mutex_lock(&rtc->stats_lock);
                rtc->available_outgoing_bitrate_bps = rtc->bwe.target_bps;
                rtc->target_bitrate_bps = rtc->bwe.target_bps;
                tailrtc_mutex_unlock(&rtc->stats_lock);
                if (is_path_actively_impaired(rtc)) {
                    rtc->last_impairment_us = now_us;
                    update_pd = 1;
                }
            }
            if (notify > 0) {
                tailrtc_fire_target_bitrate(rtc, new_bps);
            }
            update_repeat_reserve(rtc, now_us);
        }
        if (update_pd) {
            tailrtc_update_playout_delay(rtc, rtc->io_rtt_ms);
        }
        if (ev.got_pli || ev.got_fir) {
            tailrtc_fire_request_keyframe(rtc);
        }
    }
}

static uint16_t build_audio_rtp(tailrtc_t *rtc, const tailrtc_audio_slot_t *slot,
                                uint16_t pts, uint64_t now_us, uint8_t *pkt)
{
    uint8_t opus = (uint8_t)pts;
    uint8_t red = (uint8_t)(pts >> 8);
    uint32_t offset = slot->rtp_ts - rtc->prev_audio_ts;
    uint16_t prev = rtc->prev_audio_len;
    unsigned combined = 5u + prev + slot->len;
    uint16_t prefix = 0;
    pkt[0] = 0x80;
    pkt[1] = opus;
    tailrtc_wr_be16(pkt + 2, rtc->audio_rtp_sender.seq++);
    tailrtc_wr_be32(pkt + 4, slot->rtp_ts);
    tailrtc_wr_be32(pkt + 8, rtc->audio_ssrc);
    if (red && now_us < rtc->red_until_us && prev && offset && offset < 16384u &&
        combined <= TAILRTC_AUDIO_MAX_PAYLOAD && combined + 12u + 10u <= rtc->config.mtu) {
        pkt[1] = red;
        pkt[12] = 0x80u | opus;
        pkt[13] = (uint8_t)(offset >> 6);
        pkt[14] = (uint8_t)((offset << 2) | (prev >> 8));
        pkt[15] = (uint8_t)prev;
        pkt[16] = opus;
        memcpy(pkt + 17, rtc->prev_audio, prev);
        prefix = 5u + prev;
    }
    if (!rtc->audio_rtp_sender.packets_sent) pkt[1] |= 0x80u;
    memcpy(pkt + 12 + prefix, slot->data, slot->len);
    rtc->prev_audio_len = red && slot->len <= sizeof(rtc->prev_audio) ? slot->len : 0;
    if (rtc->prev_audio_len) {
        memcpy(rtc->prev_audio, slot->data, slot->len);
        rtc->prev_audio_ts = slot->rtp_ts;
    }
    return prefix + slot->len;
}

/* Priority audio drain on io_thread before video pacing. */
void tailrtc_drain_audio_ring(tailrtc_t *rtc)
{
    if (rtc->last_audio_send_us > 0) {
        tailrtc_update_playout_delay(rtc, rtc->io_rtt_ms);
    }
    uint32_t tail = atomic_load_explicit(&rtc->audio_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&rtc->audio_head, memory_order_acquire);
    if (tail == head) {
        return;
    }

    if (!rtc->has_remote_addr || !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        atomic_store_explicit(&rtc->audio_tail, head, memory_order_release);
        return;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return;
    }

    uint16_t pts = atomic_load_explicit(&rtc->audio_pts, memory_order_acquire);
    if (!pts) {
        atomic_store_explicit(&rtc->audio_tail, head, memory_order_release);
        return;
    }
    uint64_t now_us = tailrtc_now_us();
    if (now_us - rtc->last_audio_send_us >= 342000u) rtc->prev_audio_len = 0;

    _Alignas(4) uint8_t pkt[TAILRTC_AUDIO_SLOT_MAX + 32u];
    uint64_t sent_pkts = 0;
    uint64_t sent_bytes = 0;
    uint64_t now_ms = tailrtc_media_now_ms();

    while (tail != head) {
        const tailrtc_audio_slot_t *slot = &rtc->audio_ring[tail & TAILRTC_AUDIO_RING_MASK];
        uint16_t pay_len = slot->len;
        uint32_t rtp_ts = slot->rtp_ts;
        if (pay_len > 0 && pay_len <= TAILRTC_AUDIO_MAX_PAYLOAD) {
            pay_len = build_audio_rtp(rtc, slot, pts, now_us, pkt);
            int pkt_len = (int)(12u + pay_len);
            if (tailrtc_srtp_protect_rtp(srtp, pkt, &pkt_len, (int)sizeof(pkt)) == 0 && pkt_len > 0) {
                ssize_t sent = tailrtc_sendto(rtc->sock, pkt, (size_t)pkt_len, 0,
                                      (const struct sockaddr *)&rtc->remote_addr,
                                      rtc->remote_addr_len);
                if (sent > 0) {
                    rtc->audio_rtp_sender.packets_sent++;
                    rtc->audio_rtp_sender.octets_sent += (uint32_t)pay_len;
                    rtc->audio_rtp_sender.last_rtp_ts = rtp_ts;
                    rtc->audio_rtp_sender.last_rtp_mono_ms = now_ms;
                    sent_pkts++;
                    sent_bytes += (uint64_t)sent;
                }
            }
        }
        tail++;
        atomic_store_explicit(&rtc->audio_tail, tail, memory_order_release);
    }

    if (sent_pkts > 0) {
        rtc->last_audio_send_us = tailrtc_now_us();
        tailrtc_update_playout_delay(rtc, rtc->io_rtt_ms);
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->audio_packets_sent += sent_pkts;
        rtc->audio_bytes_sent += sent_bytes;
        tailrtc_mutex_unlock(&rtc->stats_lock);
    }
}

/* Returns:
 *   0 if slab is drained (or not connected)
 *   1 if backpressured with EAGAIN/EWOULDBLOCK (caller should enable POLLOUT)
 *   2 if backpressured with ENOBUFS (caller should use short poll backoff)
 *   3 if paced by token bucket (caller should use short poll backoff)
 */
int tailrtc_drain_tx_slab(tailrtc_t *rtc)
{
    uint32_t idx = 0;
    tailrtc_slab_slot_t *slot = NULL;

    if (atomic_exchange_explicit(&rtc->limits_dirty, 0, memory_order_acq_rel)) {
        uint32_t min_bps = atomic_load_explicit(&rtc->desired_min_bps, memory_order_acquire);
        uint32_t max_bps = atomic_load_explicit(&rtc->desired_max_bps, memory_order_acquire);
        uint32_t prev_target = rtc->bwe.target_bps;
        tailrtc_bwe_set_limits(&rtc->bwe, min_bps, max_bps);
        tailrtc_mutex_lock(&rtc->stats_lock);
        rtc->available_outgoing_bitrate_bps = rtc->bwe.target_bps;
        rtc->target_bitrate_bps = rtc->bwe.target_bps;
        tailrtc_mutex_unlock(&rtc->stats_lock);
        if (rtc->bwe.target_bps != prev_target) {
            rtc->bwe.last_notified_bps = rtc->bwe.target_bps;
            rtc->bwe.last_notify_us = (int64_t)tailrtc_now_us();
            tailrtc_fire_target_bitrate(rtc, rtc->bwe.target_bps);
        }
    }

    rtc->pacer_next_wait_us = 0;

    if (!rtc->has_remote_addr || !atomic_load_explicit(&rtc->connected, memory_order_acquire)) {
        while (tailrtc_slab_peek_slot(&rtc->tx_slab, &idx) != NULL) {
            tailrtc_slab_release_read(&rtc->tx_slab, idx);
        }
        rtc->has_protected_slot = 0;
        rtc->tx_mid_frame = 0;
        rtc->repeat_due_us = 0;
        rtc->repeat_next = rtc->repeat_end;
        rtc->rtx_pending_count = 0;
        atomic_store_explicit(&rtc->slab_kf_pending, 0, memory_order_release);
        atomic_store_explicit(&rtc->slab_oversized_stepdown, 0, memory_order_release);
        return 0;
    }

    tailrtc_srtp_t *srtp = atomic_load_explicit(&rtc->srtp, memory_order_acquire);
    if (!srtp) {
        return 0;
    }

    if (rtc->rtx_pending_count && rtc->rtx_remaining) {
        unsigned count = rtc->rtx_pending_count;
        rtc->rtx_pending_count = 0;
        if (rtc->last_audio_send_us &&
            atomic_load_explicit(&rtc->audio_enabled, memory_order_acquire) &&
            atomic_load_explicit(&rtc->video_enabled, memory_order_acquire)) {
            handle_nack_retransmissions(rtc, rtc->rtx_pending, count, 1);
        }
    }

    /* Refill pacer token bucket. */
    double pacing_bps = 2500000.0;
    double max_burst_bytes = 65536.0;
    double max_debt_bytes = 16384.0;
    uint64_t now_us = tailrtc_now_us();
    update_drain_rate(rtc, tailrtc_slab_used(&rtc->tx_slab), now_us);
    int limited = refill_pacer_tokens(rtc, &pacing_bps, &max_burst_bytes, &max_debt_bytes);
    refill_repeat_budget(rtc, now_us);
    int in_overuse = (rtc->bwe.bw_state == TAILRTC_BW_OVERUSE || rtc->bwe.rate_state == 2);
    if (is_path_actively_impaired(rtc)) {
        rtc->last_impairment_us = now_us;
    }
    int clean_lan = is_clean_lan_path(rtc, now_us);

    int backpressure = 0;
    int request_keyframe = 0;
    uint64_t sent_pkts = 0;
    uint64_t sent_bytes = 0;

    while ((slot = tailrtc_slab_peek_slot(&rtc->tx_slab, &idx)) != NULL) {
        if (rtc->pacer_tokens_bytes < 0.0) {
            if (rtc->tx_mid_frame &&
                (slot->len < 12u || rtp_header_ts(slot->data) != rtc->tx_mid_frame_ts)) {
                rtc->tx_mid_frame = 0;
            }
            if (!rtc->tx_mid_frame) {
                uint64_t now_ms = tailrtc_now_ms();
                const uint64_t stale_ms = in_overuse ? 180ULL : 250ULL;
                if (now_ms > slot->enqueue_ms && (now_ms - slot->enqueue_ms) > stale_ms) {
                    tailrtc_mutex_lock(&rtc->send_lock);
                    uint32_t dropped = tailrtc_slab_used(&rtc->tx_slab);
                    tailrtc_slab_release_read(&rtc->tx_slab, idx + dropped - 1u);
                    atomic_store_explicit(&rtc->slab_kf_pending, 1, memory_order_release);
                    tailrtc_mutex_unlock(&rtc->send_lock);
                    rtc->has_protected_slot = 0;
                    rtc->pacer_tokens_bytes = clean_lan ? max_burst_bytes : 0.0;
                    atomic_fetch_add_explicit(&rtc->tx_slab.drops, dropped, memory_order_relaxed);
                    break;
                }
            }
            if (limited || !clean_lan || rtc->last_audio_send_us || !rtc->tx_mid_frame) {
                double deficit_bytes = -rtc->pacer_tokens_bytes;
                double bytes_per_us = (pacing_bps / 8.0) / 1e6;
                uint64_t wait_us = (bytes_per_us > 0.0)
                    ? ((uint64_t)(deficit_bytes / bytes_per_us) + 1ULL)
                    : 1000ULL;
                if (wait_us < 50ULL) {
                    wait_us = 50ULL;
                } else if (wait_us > 15000ULL) {
                    wait_us = 15000ULL;
                }
                rtc->pacer_next_wait_us = wait_us;
                backpressure = 3;
                break;
            }
        }

        if (!rtc->has_protected_slot || rtc->protected_slot_idx != idx) {
            uint16_t raw_len = slot->len;
            uint8_t hdr_len = slot->hdr_len;
            uint8_t twcc_off = slot->twcc_offset;

            if (raw_len < 12u || raw_len > TAILRTC_SLAB_SLOT_SIZE - 32u) {
                rtc->tx_mid_frame = 0;
                atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
                tailrtc_slab_release_read(&rtc->tx_slab, idx);
                continue;
            }

            /* Save unencrypted RTP packet in history ring for NACK/RTX */
            uint16_t seq = (uint16_t)(((uint16_t)slot->data[2] << 8) | slot->data[3]);
            tailrtc_rtp_hist_entry_t *hist = &rtc->rtp_history[seq & TAILRTC_HISTORY_MASK];
            hist->seq = seq;
            hist->hdr_len = hdr_len >= 12u ? hdr_len : 12u;
            hist->payload_len = raw_len >= hist->hdr_len ? (uint16_t)(raw_len - hist->hdr_len) : 0u;
            hist->twcc_offset = twcc_off;
            hist->send_ms = tailrtc_now_ms();
            hist->last_rtx_ms = 0;
            memcpy(hist->data, slot->data, raw_len);
            hist->valid = 1u;

            /* Stamp candidate wire-order TWCC sequence number before SRTP protect */
            int has_twcc = (twcc_off >= 16u && (size_t)twcc_off + 2u <= raw_len);
            uint16_t cand_twcc_seq = rtc->twcc_seq;
            if (has_twcc) {
                slot->data[twcc_off] = (uint8_t)((cand_twcc_seq >> 8) & 0xFFu);
                slot->data[twcc_off + 1u] = (uint8_t)(cand_twcc_seq & 0xFFu);
            }

            int len_io = (int)raw_len;
            int prc = tailrtc_srtp_protect_rtp(srtp, slot->data, &len_io, (int)TAILRTC_SLAB_SLOT_SIZE);
            if (prc != 0 || len_io <= 0 || len_io > (int)TAILRTC_SLAB_SLOT_SIZE) {
                rtc->tx_mid_frame = 0;
                atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
                tailrtc_slab_release_read(&rtc->tx_slab, idx);
                continue;
            }
            if (has_twcc) {
                rtc->twcc_seq = (uint16_t)(cand_twcc_seq + 1u);
                rtc->protected_slot_has_twcc = 1;
                rtc->protected_slot_twcc_seq = cand_twcc_seq;
            } else {
                rtc->protected_slot_has_twcc = 0;
            }
            slot->len = (uint16_t)len_io;
            rtc->has_protected_slot = 1;
            rtc->protected_slot_idx = idx;
        }

        if (rtc->last_audio_send_us && sent_bytes + slot->len > AUDIO_VIDEO_BURST_LIMIT) {
            rtc->pacer_next_wait_us = 50ULL;
            backpressure = 3;
            break;
        }
        ssize_t sent = tailrtc_sendto(rtc->sock, slot->data, (size_t)slot->len, 0,
                                      (const struct sockaddr *)&rtc->remote_addr,
                                      rtc->remote_addr_len);
        if (sent < 0) {
#if defined(_WIN32)
            int err = WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            if (err == WSAEWOULDBLOCK || err == WSAENOBUFS) {
                int is_nobufs = (err == WSAENOBUFS);
#else
            int err = errno;
            if (err == EINTR) {
                continue;
            }
            if (err == EAGAIN || err == EWOULDBLOCK || err == ENOBUFS) {
                int is_nobufs = (err == ENOBUFS);
#endif
                uint64_t now_ms = tailrtc_now_ms();
                if (rtc->socket_stall_since_ms == 0) {
                    rtc->socket_stall_since_ms = now_ms;
                }
                if (now_ms > rtc->socket_stall_since_ms && (now_ms - rtc->socket_stall_since_ms) > 150ULL) {
                    uint64_t dropped = 0;
                    do {
                        tailrtc_slab_release_read(&rtc->tx_slab, idx);
                        rtc->has_protected_slot = 0;
                        dropped++;
                    } while ((slot = tailrtc_slab_peek_slot(&rtc->tx_slab, &idx)) != NULL &&
                             now_ms > slot->enqueue_ms && (now_ms - slot->enqueue_ms) > 150ULL);
                    rtc->socket_stall_since_ms = 0;
                    rtc->tx_mid_frame = 0;
                    atomic_fetch_add_explicit(&rtc->tx_slab.drops, dropped, memory_order_relaxed);
                    request_keyframe = 1;
                    continue;
                }
                backpressure = is_nobufs ? 2 : 1;
                break;
            }
            rtc->tx_mid_frame = 0;
            atomic_fetch_add_explicit(&rtc->tx_slab.drops, 1u, memory_order_relaxed);
            rtc->has_protected_slot = 0;
            tailrtc_slab_release_read(&rtc->tx_slab, idx);
            continue;
        }
        rtc->socket_stall_since_ms = 0;

        if (rtc->protected_slot_has_twcc) {
            tailrtc_bwe_on_packet_sent(&rtc->bwe,
                                       rtc->protected_slot_twcc_seq,
                                       (int64_t)tailrtc_now_us(),
                                       (uint16_t)sent,
                                       0);
        }
        /* RFC 3711 leaves the 12-byte RTP header unencrypted; M=1 marks frame end. */
        if ((slot->data[1] & 0x80u) == 0u) {
            rtc->tx_mid_frame = 1;
            rtc->tx_mid_frame_ts = rtp_header_ts(slot->data);
        } else {
            rtc->tx_mid_frame = 0;
            repeat_after_frame(rtc, (uint16_t)(((uint16_t)slot->data[2] << 8) | slot->data[3]), now_us);
        }
        rtc->repeat_budget_bytes -= (double)sent;
        rtc->pacer_tokens_bytes -= (double)sent;
        if (rtc->pacer_tokens_bytes < -max_debt_bytes) {
            rtc->pacer_tokens_bytes = -max_debt_bytes;
        }
        rtc->has_protected_slot = 0;
        sent_pkts++;
        sent_bytes += (uint64_t)sent;
        tailrtc_slab_release_read(&rtc->tx_slab, idx);
    }

    if (sent_pkts > 0) {
        atomic_fetch_add_explicit(&rtc->packets_sent, sent_pkts, memory_order_relaxed);
        atomic_fetch_add_explicit(&rtc->bytes_sent, sent_bytes, memory_order_relaxed);
    }

    if (backpressure == 0) {
        uint64_t wait_us = send_repeats(rtc, srtp, now_us);
        if (wait_us > 0) {
            rtc->pacer_next_wait_us = wait_us;
            backpressure = 3;
        }
    }

    if (atomic_exchange_explicit(&rtc->slab_oversized_stepdown, 0, memory_order_acq_rel)) {
        uint32_t cur_bps = rtc->bwe.target_bps;
        uint32_t stepped = (uint32_t)((uint64_t)cur_bps * 3u / 4u);
        if (stepped < rtc->bwe.min_bps) {
            stepped = rtc->bwe.min_bps;
        }
        if (stepped < cur_bps) {
            rtc->bwe.target_bps = stepped;
            if (rtc->bwe.delay_target_bps > stepped) {
                rtc->bwe.delay_target_bps = stepped;
            }
            if (rtc->bwe.loss_target_bps > stepped) {
                rtc->bwe.loss_target_bps = stepped;
            }
            rtc->bwe.last_notified_bps = stepped;
            rtc->bwe.last_notify_us = (int64_t)tailrtc_now_us();
            tailrtc_mutex_lock(&rtc->stats_lock);
            rtc->available_outgoing_bitrate_bps = stepped;
            rtc->target_bitrate_bps = stepped;
            tailrtc_mutex_unlock(&rtc->stats_lock);
            tailrtc_fire_target_bitrate(rtc, stepped);
        }
    }

    int slab_recovery = (!request_keyframe &&
                         atomic_load_explicit(&rtc->slab_kf_pending, memory_order_acquire) &&
                         tailrtc_slab_used(&rtc->tx_slab) <= (TAILRTC_SLAB_SLOTS / 2u));
    if (request_keyframe || slab_recovery) {
        (void)atomic_exchange_explicit(&rtc->slab_kf_pending, 0, memory_order_acq_rel);
        int fired = tailrtc_fire_request_keyframe(rtc);
        if (fired == 0) {
            atomic_store_explicit(&rtc->slab_kf_pending, 1, memory_order_release);
        }
    }

    if (!backpressure && rtc->rtx_pending_count) {
        double wait_us = 1.0 - rtc->pacer_tokens_bytes * 8000000.0 / pacing_bps;
        rtc->pacer_next_wait_us = (uint64_t)clamp_f64(wait_us, 1000.0, 15000.0);
        return 3;
    }
    return backpressure;
}
