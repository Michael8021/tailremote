#include "session/support.h"

static void run_session_scenario(int destroy_inside_callback)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);
    atomic_init(&cb_state.keyframe_req_count, 0);
    atomic_init(&cb_state.destroy_cb_done, 0);
    atomic_init(&cb_state.rtc_handle, NULL);
    cb_state.destroy_on_disconnect = destroy_inside_callback;

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.on_request_keyframe = on_keyframe_cb;
    cfg.max_bitrate_bps = 10000000u;
    cfg.mtu = 1200u;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);
    atomic_store(&cb_state.rtc_handle, rtc);

    uint16_t server_port = tailrtc_local_port(rtc);
    CHECK(server_port > 0);

    uint16_t peer_port = 0;
    tailrtc_sock_t peer_sock = make_loopback_udp_sock(&peer_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "peerufrg";
    const char *peer_pwd = "peerpassword123456789012";
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 1001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104 105\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=rtcp-fb:104 nack\r\n"
        "a=rtcp-fb:104 nack pli\r\n"
        "a=rtcp-fb:104 transport-cc\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "a=rtpmap:105 rtx/90000\r\n"
        "a=fmtp:105 apt=104\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"127.0.0.1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);

    char srv_ufrag[64], srv_pwd[128], srv_fp[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) == 0);
    uint32_t srv_ssrc = parse_answer_ssrc(answer_sdp);
    CHECK(srv_ssrc != 0);
    uint32_t fid_vid_ssrc = 0, fid_rtx_ssrc = 0;
    const char *fid_line = strstr(answer_sdp, "a=ssrc-group:FID ");
    CHECK(fid_line != NULL);
    CHECK(sscanf(fid_line + 17, "%u %u", &fid_vid_ssrc, &fid_rtx_ssrc) == 2);
    CHECK(fid_vid_ssrc == srv_ssrc && fid_rtx_ssrc != 0 && fid_rtx_ssrc != srv_ssrc);

    /* Step 1: Establish ICE + DTLS */
    peer_udp_ctx_t pctx;
    tailrtc_srtp_keys_t peer_keys;
    const uint8_t tx_id[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    establish_peer_ice_dtls(rtc, &cb_state, peer_dtls, &pctx, peer_sock, server_port,
                            srv_ufrag, srv_pwd, srv_fp, peer_ufrag,
                            0x1122334455667788ULL, tx_id, &peer_keys);
    CHECK(atomic_load(&cb_state.disconnected_count) == 0);

    /* Step 2: Oversized (>1600 B) DTLS packet from peer & rogue socket must NOT disconnect session */
    uint8_t big_dtls[1700];
    memset(big_dtls, 0x16, sizeof(big_dtls));
    (void)tailrtc_sendto(peer_sock, big_dtls, sizeof(big_dtls), 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr));

    uint16_t rogue_port = 0;
    tailrtc_sock_t rogue_sock = make_loopback_udp_sock(&rogue_port);
    uint8_t rogue_dtls[64];
    memset(rogue_dtls, 0x15, sizeof(rogue_dtls)); /* DTLS alert byte from wrong peer */
    (void)tailrtc_sendto(rogue_sock, rogue_dtls, sizeof(rogue_dtls), 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr));
    tailrtc_sock_close(rogue_sock);

    /* Step 3: Send authenticated RTCP PLI over UDP -> verify on_request_keyframe fires */
    tailrtc_srtp_t *peer_srtp = tailrtc_srtp_create(&peer_keys);
    CHECK(peer_srtp != NULL);

    uint8_t pli[64];
    memset(pli, 0, sizeof(pli));
    pli[0] = 0x81u; /* V=2, FMT=1 (PLI) */
    pli[1] = 206u;  /* PT=206 (PSFB) */
    pli[2] = 0x00u;
    pli[3] = 0x02u; /* length = 2 (12 bytes) */
    pli[4] = 0x00u; pli[5] = 0x00u; pli[6] = 0x00u; pli[7] = 0x01u; /* sender SSRC */
    pli[8]  = (uint8_t)((srv_ssrc >> 24) & 0xFFu);
    pli[9]  = (uint8_t)((srv_ssrc >> 16) & 0xFFu);
    pli[10] = (uint8_t)((srv_ssrc >> 8) & 0xFFu);
    pli[11] = (uint8_t)(srv_ssrc & 0xFFu);
    int pli_len = 12;
    CHECK(tailrtc_srtp_protect_rtcp(peer_srtp, pli, &pli_len, (int)sizeof(pli)) == 0);
    CHECK(tailrtc_sendto(peer_sock, pli, (size_t)pli_len, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == pli_len);

    uint64_t deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.keyframe_req_count) == 0) {
        test_usleep(5000);
    }
    CHECK(atomic_load(&cb_state.keyframe_req_count) == 1);

    tailrtc_stats_t st;
    tailrtc_get_stats(rtc, &st);
    CHECK(st.connected == 1);
    CHECK(st.pli_count == 1);
    CHECK(atomic_load(&cb_state.disconnected_count) == 0);

    /* Send an H.264 IDR frame and verify peer receives & unprotects it and stats reflect sendto() */
    uint8_t sps[8] = {0x67, 0x64, 0x00, 0x32, 0xAC, 0xD9, 0x40, 0x50};
    uint8_t pps[4] = {0x68, 0xEB, 0xEC, 0xB2};
    uint8_t avcc[4 + 64];
    avcc[0] = 0; avcc[1] = 0; avcc[2] = 0; avcc[3] = 64;
    avcc[4] = 0x65;
    memset(avcc + 5, 0xAB, 63);
    tailrtc_video_frame_t vf = {0};
    vf.codec = TAILRTC_CODEC_H264;
    vf.data = avcc;
    vf.len = sizeof(avcc);
    vf.is_avcc = 1;
    vf.rtp_timestamp_90khz = 90000;
    vf.is_keyframe = 1;
    vf.sps = sps;
    vf.sps_len = sizeof(sps);
    vf.pps = pps;
    vf.pps_len = sizeof(pps);
    int sent_pkts = tailrtc_send_video_frame_ex(rtc, &vf);
    CHECK(sent_pkts == 2);

    int rtp_received = 0;
    uint16_t first_orig_seq = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtp_received < 2) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen > 12);
                    if (rtp_received == 0) {
                        first_orig_seq = (uint16_t)(((uint16_t)rx[2] << 8) | rx[3]);
                    }
                    rtp_received++;
                }
            }
        }
    }
    CHECK(rtp_received == 2);
    deadline = tailrtc_now_ms() + 500ULL;
    do {
        tailrtc_get_stats(rtc, &st);
        if (st.packets_sent >= 2) break;
        test_usleep(5000);
    } while (tailrtc_now_ms() < deadline);
    CHECK(st.packets_sent == 2 && st.bytes_sent > 0 && st.frames_sent == 1 && st.keyframes_sent == 1);

    /* Step 3b: Send RTCP Generic NACK for first_orig_seq -> verify RFC 4588 RTX retransmission */
    uint8_t nack[64];
    memset(nack, 0, sizeof(nack));
    nack[0] = 0x81u; /* V=2, FMT=1 (NACK) */
    nack[1] = 205u;  /* PT=205 (RTPFB) */
    nack[2] = 0x00u;
    nack[3] = 0x03u; /* length = 3 (16 bytes) */
    nack[4] = 0x00u; nack[5] = 0x00u; nack[6] = 0x00u; nack[7] = 0x01u;
    nack[8]  = (uint8_t)((srv_ssrc >> 24) & 0xFFu);
    nack[9]  = (uint8_t)((srv_ssrc >> 16) & 0xFFu);
    nack[10] = (uint8_t)((srv_ssrc >> 8) & 0xFFu);
    nack[11] = (uint8_t)(srv_ssrc & 0xFFu);
    nack[12] = (uint8_t)((first_orig_seq >> 8) & 0xFFu);
    nack[13] = (uint8_t)(first_orig_seq & 0xFFu);
    nack[14] = 0x00u;
    nack[15] = 0x00u;
    int nack_len = 16;
    CHECK(tailrtc_srtp_protect_rtcp(peer_srtp, nack, &nack_len, (int)sizeof(nack)) == 0);
    CHECK(tailrtc_sendto(peer_sock, nack, (size_t)nack_len, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == nack_len);

    int rtx_received = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtx_received == 0) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen > 14);
                    uint8_t pt = (uint8_t)(rx[1] & 0x7Fu);
                    uint32_t pkt_ssrc = ((uint32_t)rx[8] << 24) | ((uint32_t)rx[9] << 16) |
                                        ((uint32_t)rx[10] << 8) | (uint32_t)rx[11];
                    CHECK(pt == 105u);
                    CHECK(pkt_ssrc == fid_rtx_ssrc);
                    size_t hdr_len = 12u;
                    if (rx[0] & 0x10u) {
                        uint16_t ext_words = (uint16_t)(((uint16_t)rx[14] << 8) | rx[15]);
                        hdr_len += 4u + (size_t)ext_words * 4u;
                    }
                    CHECK((size_t)rlen >= hdr_len + 2u);
                    uint16_t osn = (uint16_t)(((uint16_t)rx[hdr_len] << 8) | rx[hdr_len + 1u]);
                    CHECK(osn == first_orig_seq);
                    rtx_received = 1;
                }
            }
        }
    }
    CHECK(rtx_received == 1);
    deadline = tailrtc_now_ms() + 500ULL;
    do {
        tailrtc_get_stats(rtc, &st);
        if (st.retransmitted_packets_sent >= 1u) break;
        test_usleep(5000);
    } while (tailrtc_now_ms() < deadline);
    CHECK(st.nack_count >= 1u && st.retransmitted_packets_sent == 1u && st.retransmitted_bytes_sent > 0u);

    /* Step 4: Peer sends DTLS close_notify -> on_disconnected MUST fire once BEFORE local teardown */
    CHECK(tailrtc_dtls_send_close_notify(peer_dtls) == 0);

    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.disconnected_count) == 0) {
        test_usleep(5000);
    }
    CHECK(atomic_load(&cb_state.disconnected_count) == 1);

    if (!destroy_inside_callback) {
        tailrtc_get_stats(rtc, &st);
        CHECK(st.connected == 0);
        tailrtc_destroy(rtc);
        CHECK(atomic_load(&cb_state.disconnected_count) == 1);
    } else {
        /* Bounded wait for the callback to finish tailrtc_destroy(), then verify deferred
         * cleanup completed by re-binding a fresh UDP socket to the exact destroyed port. */
        deadline = tailrtc_now_ms() + 2000ULL;
        while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.destroy_cb_done) == 0) {
            test_usleep(2000);
        }
        CHECK(atomic_load(&cb_state.destroy_cb_done) == 1);
        CHECK(atomic_load(&cb_state.rtc_handle) == NULL);
        CHECK(atomic_load(&cb_state.disconnected_count) == 1);

        int rebound = 0;
        deadline = tailrtc_now_ms() + 2000ULL;
        while (tailrtc_now_ms() < deadline) {
            tailrtc_sock_t probe = socket(AF_INET, SOCK_DGRAM, 0);
            CHECK(probe >= 0);
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(server_port);
            if (bind(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                tailrtc_sock_close(probe);
                rebound = 1;
                break;
            }
            tailrtc_sock_close(probe);
            test_usleep(2000);
        }
        CHECK(rebound == 1);
    }

    tailrtc_srtp_destroy(peer_srtp);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer_sock);
}

static void run_nack_evicted_keyframe_scenario(void)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);
    atomic_init(&cb_state.keyframe_req_count, 0);

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_request_keyframe = on_keyframe_cb;
    cfg.max_bitrate_bps = 10000000u;
    cfg.mtu = 1200u;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);

    uint16_t server_port = tailrtc_local_port(rtc);
    uint16_t peer_port = 0;
    tailrtc_sock_t peer_sock = make_loopback_udp_sock(&peer_port);
    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "nackufrg";
    const char *peer_pwd = "nackpassword123456789012";
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 5001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104 105\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=rtcp-fb:104 nack\r\n"
        "a=rtcp-fb:104 nack pli\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "a=rtpmap:105 rtx/90000\r\n"
        "a=fmtp:105 apt=104\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"127.0.0.1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);

    char srv_ufrag[64], srv_pwd[128], srv_fp[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) == 0);
    uint32_t srv_ssrc = parse_answer_ssrc(answer_sdp);

    peer_udp_ctx_t pctx;
    tailrtc_srtp_keys_t peer_keys;
    const uint8_t tx_id[12] = {5, 4, 3, 2, 1, 0, 9, 8, 7, 6, 5, 4};
    establish_peer_ice_dtls(rtc, &cb_state, peer_dtls, &pctx, peer_sock, server_port,
                            srv_ufrag, srv_pwd, srv_fp, peer_ufrag,
                            0x5566778899AABBCCULL, tx_id, &peer_keys);

    tailrtc_srtp_t *peer_srtp = tailrtc_srtp_create(&peer_keys);
    CHECK(peer_srtp != NULL);

    uint8_t sps[8] = {0x67, 0x64, 0x00, 0x32, 0xAC, 0xD9, 0x40, 0x50};
    uint8_t pps[4] = {0x68, 0xEB, 0xEC, 0xB2};
    uint8_t avcc[4 + 64];
    avcc[0] = 0; avcc[1] = 0; avcc[2] = 0; avcc[3] = 64;
    avcc[4] = 0x65;
    memset(avcc + 5, 0xAB, 63);
    tailrtc_video_frame_t vf = {0};
    vf.codec = TAILRTC_CODEC_H264;
    vf.data = avcc;
    vf.len = sizeof(avcc);
    vf.is_avcc = 1;
    vf.rtp_timestamp_90khz = 90000;
    vf.is_keyframe = 1;
    vf.sps = sps;
    vf.sps_len = sizeof(sps);
    vf.pps = pps;
    vf.pps_len = sizeof(pps);
    CHECK(tailrtc_send_video_frame_ex(rtc, &vf) == 2);

    int rtp_received = 0;
    uint16_t first_orig_seq = 0;
    uint64_t deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtp_received < 2) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    if (rtp_received == 0) {
                        first_orig_seq = (uint16_t)(((uint16_t)rx[2] << 8) | rx[3]);
                    }
                    rtp_received++;
                }
            }
        }
    }
    CHECK(rtp_received == 2);
    CHECK(atomic_load(&cb_state.keyframe_req_count) == 0);

    uint8_t pframe[4 + 32];
    pframe[0] = 0; pframe[1] = 0; pframe[2] = 0; pframe[3] = 32;
    pframe[4] = 0x41;
    memset(pframe + 5, 0xCD, 31);
    tailrtc_video_frame_t pf = {0};
    pf.codec = TAILRTC_CODEC_H264;
    pf.data = pframe;
    pf.len = sizeof(pframe);
    pf.is_avcc = 1;
    pf.is_keyframe = 0;
    for (int i = 0; i < 2060; i++) {
        pf.rtp_timestamp_90khz = 90000u + (uint32_t)(i + 1) * 1500u;
        int sent = tailrtc_send_video_frame_ex(rtc, &pf);
        if (sent == 0) {
            test_usleep(1000);
            i--;
        }
        if ((i & 31) == 31) {
            uint8_t rx[2048];
            while (tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL) > 0) {}
        }
    }
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline) {
        tailrtc_stats_t drain_st;
        tailrtc_get_stats(rtc, &drain_st);
        uint8_t rx[2048];
        while (tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL) > 0) {}
        if (drain_st.packets_sent >= 2062u) break;
        test_usleep(2000);
    }
    {
        tailrtc_stats_t pre_st;
        tailrtc_get_stats(rtc, &pre_st);
        CHECK(pre_st.packets_sent >= 2062u);
    }
    CHECK(atomic_load(&cb_state.keyframe_req_count) == 0);

    uint16_t evicted_seq = first_orig_seq;
    uint8_t nack[64];
    memset(nack, 0, sizeof(nack));
    nack[0] = 0x81u;
    nack[1] = 205u;
    nack[2] = 0x00u;
    nack[3] = 0x03u;
    nack[4] = 0x00u; nack[5] = 0x00u; nack[6] = 0x00u; nack[7] = 0x01u;
    nack[8]  = (uint8_t)((srv_ssrc >> 24) & 0xFFu);
    nack[9]  = (uint8_t)((srv_ssrc >> 16) & 0xFFu);
    nack[10] = (uint8_t)((srv_ssrc >> 8) & 0xFFu);
    nack[11] = (uint8_t)(srv_ssrc & 0xFFu);
    nack[12] = (uint8_t)((evicted_seq >> 8) & 0xFFu);
    nack[13] = (uint8_t)(evicted_seq & 0xFFu);
    int nack_len = 16;
    CHECK(tailrtc_srtp_protect_rtcp(peer_srtp, nack, &nack_len, (int)sizeof(nack)) == 0);
    CHECK(tailrtc_sendto(peer_sock, nack, (size_t)nack_len, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == nack_len);

    deadline = tailrtc_now_ms() + 200ULL;
    while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.keyframe_req_count) == 0) {
        test_usleep(5000);
    }
    CHECK(atomic_load(&cb_state.keyframe_req_count) >= 1);

    tailrtc_stats_t st;
    tailrtc_get_stats(rtc, &st);
    CHECK(st.retransmitted_packets_sent == 0u);

    tailrtc_destroy(rtc);
    tailrtc_srtp_destroy(peer_srtp);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer_sock);
}

static int socket_ttl(tailrtc_t *rtc)
{
    int ttl = 0;
    socklen_t len = sizeof(ttl);
#if defined(__APPLE__)
    if (rtc->is_dual_stack) {
        CHECK(getsockopt(rtc->sock, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &ttl, &len) == 0);
        return ttl < 0 ? 64 : ttl;
    }
#endif
    CHECK(getsockopt(rtc->sock, IPPROTO_IP, IP_TTL, (char *)&ttl, &len) == 0);
    return ttl;
}

/* First checks stay near, everything else on the socket keeps its full reach, and it all ends. */
static void run_nat_punch_scenario(void)
{
    tailrtc_t *rtc = tailrtc_create(&(tailrtc_config_t){0});
    CHECK(rtc != NULL);
    int before = socket_ttl(rtc);
    CHECK(!tailrtc_punch_active(rtc, 1000));
    tailrtc_punch_ttl(rtc, 1000, 1);
    CHECK(socket_ttl(rtc) == before);

    rtc->nat_punch = 1;
    CHECK(tailrtc_punch_active(rtc, 1000));
    tailrtc_punch_ttl(rtc, 1000, 1);
    CHECK(socket_ttl(rtc) < 10);
    tailrtc_punch_ttl(rtc, 1000, 0);
    CHECK(socket_ttl(rtc) >= 64);
    CHECK(tailrtc_punch_active(rtc, 6000));
    tailrtc_punch_ttl(rtc, 6000, 1);
    CHECK(socket_ttl(rtc) >= 64);
    CHECK(!tailrtc_punch_active(rtc, 60000));

    /* Ports to open toward, as the viewer lists them; nonsense is ignored and the number is bounded. */
    CHECK(tailrtc_open_toward(rtc, "v=0\r\na=mid:0\r\n") == 0);
    CHECK(tailrtc_open_toward(rtc, "v=0\r\na=x-ports:nowhere 5-9\r\n") == 0);
    CHECK(tailrtc_open_toward(rtc, "a=x-ports:127.0.0.1 -4,9-5,0-0,99999\r\n") == 0);
    CHECK(tailrtc_open_toward(rtc, "a=x-ports:127.0.0.1 1-65535\r\n") == TAILRTC_MAX_TOWARD);
    uint16_t port = 0;
    tailrtc_sock_t near_sock = make_loopback_udp_sock(&port);
    char line[80];
    snprintf(line, sizeof(line), "v=0\r\na=x-ports:127.0.0.1 7,%u-%u\r\na=end\r\n", (unsigned)port, (unsigned)port);
    CHECK(tailrtc_open_toward(rtc, line) == 2);
    tailrtc_toward_tick(rtc);
    CHECK(test_poll_read(near_sock, 1000));
    CHECK(!atomic_load(&rtc->toward_left) && socket_ttl(rtc) >= 64);

    /* A probe is answered, whoever it is from, and opens the ports after its own, the farthest first. */
    char probe[64], ufrag[9], pwd[25];
    CHECK(tailrtc_probe_line(rtc, probe, 20) != 0);
    CHECK(tailrtc_probe_line(rtc, probe, sizeof(probe)) == 0);
    CHECK(sscanf(probe, "a=x-probe:%8s %24s\r\n", ufrag, pwd) == 2 && strlen(ufrag) == 8 && strlen(pwd) == 24);
    uint8_t req[256];
    const uint8_t tx[12] = { 1 };
    struct sockaddr_storage raw, from;
    socklen_t from_len = 0;
    memset(&raw, 0, sizeof(raw));
    ((struct sockaddr_in *)&raw)->sin_family = AF_INET;
    ((struct sockaddr_in *)&raw)->sin_port = htons(port);
    ((struct sockaddr_in *)&raw)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(tailrtc_normalize_peer_addr(rtc, &raw, &from, &from_len) == 0);
    uint8_t resp[128];
    CHECK(tailrtc_recvfrom(near_sock, resp, sizeof(resp), 0, NULL, NULL) == 20); /* The one from above. */
    int size = tailrtc_stun_build_binding_request("someone", "else", pwd, 1, tx, req, sizeof(req));
    CHECK(size > 0 && !tailrtc_probe_input(rtc, req, (size_t)size, &from, from_len));
    size = tailrtc_stun_build_binding_request(ufrag, "any", "wrong", 1, tx, req, sizeof(req));
    CHECK(size > 0 && tailrtc_probe_input(rtc, req, (size_t)size, &from, from_len) && !atomic_load(&rtc->toward_left));
    size = tailrtc_stun_build_binding_request(ufrag, "any", pwd, 1, tx, req, sizeof(req));
    CHECK(size > 0 && tailrtc_probe_input(rtc, req, (size_t)size, &from, from_len));
    int left = atomic_load(&rtc->toward_left);
    CHECK(left == (65535 - port < 320 ? 65535 - port : 320));
    CHECK(left == 0 || (rtc->toward_ports[0] == port + 1 && rtc->toward_ports[left - 1] == port + left));
    CHECK(!rtc->has_remote_addr); /* It is no path for the session. */
    CHECK(test_poll_read(near_sock, 1000));
    CHECK(tailrtc_recvfrom(near_sock, resp, sizeof(resp), 0, NULL, NULL) > 20 && resp[0] == 1 && resp[1] == 1);
    /* Sent again it opens nothing more, until there is another offer. */
    atomic_store(&rtc->toward_left, 0);
    CHECK(tailrtc_probe_input(rtc, req, (size_t)size, &from, from_len) && !atomic_load(&rtc->toward_left));
    CHECK(tailrtc_open_toward(rtc, "v=0\r\n") == 0);
    CHECK(tailrtc_probe_input(rtc, req, (size_t)size, &from, from_len) && atomic_load(&rtc->toward_left) == left);
    tailrtc_sock_close(near_sock);
    tailrtc_destroy(rtc);
}

#if !defined(_WIN32)
/* Answers like a STUN server behind a NAT that maps each of its ports differently. */
static _Atomic int stun_stop;
static void *fake_stun(void *arg)
{
    tailrtc_sock_t *socks = arg;
    while (!atomic_load(&stun_stop)) {
        for (int i = 0; i < 2; i++) {
            uint8_t b[64];
            struct sockaddr_storage from;
            socklen_t len = sizeof(from);
            if (!test_poll_read(socks[i], 5)) continue;
            ssize_t n = tailrtc_recvfrom(socks[i], b, sizeof(b), 0, (struct sockaddr *)&from, &len);
            if (n != 20 || b[0] != 0 || b[1] != 1) continue;
            b[0] = 1;
            b[3] = 12;
            tailrtc_wr_be16(b + 20, 0x0020u);
            tailrtc_wr_be16(b + 22, 8);
            tailrtc_wr_be16(b + 24, 1);
            tailrtc_wr_be16(b + 26, (uint16_t)((5000 + i) ^ 0x2112));
            tailrtc_wr_be32(b + 28, 0xCB007107u ^ 0x2112A442u);
            (void)tailrtc_sendto(socks[i], b, 32, 0, (struct sockaddr *)&from, len);
        }
    }
    return NULL;
}

/* The public address can be asked for before the session and again while its thread runs. */
static void run_public_address_scenario(void)
{
    tailrtc_t *rtc = tailrtc_create(&(tailrtc_config_t){0});
    CHECK(rtc != NULL);
    uint16_t ports[2];
    tailrtc_sock_t socks[2] = { make_loopback_udp_sock(&ports[0]), make_loopback_udp_sock(&ports[1]) };
    tailrtc_public_addr_t got;
    CHECK(tailrtc_gather_srflx(rtc, "127.0.0.1", ports[0], ports[1], 100, &got) != 0);
    CHECK(!rtc->nat_punch);

    pthread_t server;
    CHECK(pthread_create(&server, NULL, fake_stun, socks) == 0);
    for (int running = 0; running < 2; running++) {
        if (running) CHECK(tailrtc_transport_start_io(rtc) == 0);
        CHECK(tailrtc_gather_srflx(rtc, "127.0.0.1", ports[0], ports[1], 1000, &got) == 0);
        CHECK(strcmp(got.ip, "203.0.113.7") == 0 && got.port == 5000 && got.alt_port == 5001);
        CHECK(tailrtc_gather_srflx(rtc, "127.0.0.1", ports[0], 0, 1000, &got) == 0);
        CHECK(got.port == 5000 && got.alt_port == 5000);
    }
    CHECK(rtc->nat_punch);
    atomic_store(&stun_stop, 1);
    pthread_join(server, NULL);
    tailrtc_destroy(rtc);
    tailrtc_sock_close(socks[0]);
    tailrtc_sock_close(socks[1]);
}
#endif

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    CHECK(tailrtc_srtp_global_init() == 0);

    /* Scenario 1: Normal teardown after peer DTLS close_notify + PLI + oversized DTLS guard */
    run_session_scenario(0);

    /* Scenario 2: tailrtc_destroy called directly from inside I/O thread on_disconnected callback */
    run_session_scenario(1);

    /* Scenario 3: Live loopback audio renegotiation (enable/disable), SRTP audio, and SCTP-over-DTLS DataChannel */
    run_m3_audio_renegotiation_and_dc_scenario();

    /* Scenario 4: Dual-stack IPv6 [::1] loopback session (ICE/STUN + DTLS + SRTP video) */
    run_ipv6_loopback_session_scenario();

    /* Scenario 5: Tailscale-only enforcement rejects non-Tailscale candidates & packets */
    run_tailscale_only_rejection_scenario();

    /* Scenario 6: Evicted out-of-history NACK triggers keyframe request without RTX */
    run_nack_evicted_keyframe_scenario();

    /* Scenario 7: Live H.265 Main10 negotiation and Main-only fallback */
    run_h265_main10_negotiation_scenario();

    /* Scenario 8: Dual-stack candidate emission and IPv4-only socket filtering */
    run_ipv4_only_socket_candidate_filter_scenario();

    /* Scenario 9: Hole punching across NATs */
    run_nat_punch_scenario();

#if !defined(_WIN32)
    /* Scenario 10: Public address before and during a session */
    run_public_address_scenario();
#endif

    printf("test_session: PASS\n");
    return 0;
}
