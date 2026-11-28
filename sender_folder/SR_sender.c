#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <float.h>
#include <sys/time.h>

#include "SR_sender.h"
#include "packet.h"
#include "sender_config.h"
#include "sender_helpers.h"
#include "logger.h"
#include "utilities.h"

struct window_slot {
    struct data_packet packet;
    size_t packet_size;
    struct timeval first_send_time;   // for the RTT sample
    bool retransmitted;               // Karn's rule
    bool has_acked;                   // SR: every packet is acknowledged on its own
    int retries;
    double deadline;                  // this packet's own timer: absolute time in seconds (gettimeofday clock)
};

static double now_sec(void) {
    struct timeval t;
    gettimeofday(&t, NULL);
    return tv_to_sec(&t);
}

bool send_file_SR(int sockfd, struct sockaddr_in* emulator_addr, FILE* file,
                  const struct configuration* config) {

    uint32_t mod = 1u << config->k;
    if ((uint32_t)config->window_size > mod / 2) {
        // not an error: Experiment 5 needs to run windows that are too big
        fprintf(stderr, "WARNING: window_size > 2^(k-1) = %u, Selective Repeat can fail with this window\n",
                mod / 2);
    }

    struct window_slot* buffer = calloc(config->window_size, sizeof(struct window_slot));
    if (!buffer) { perror("calloc"); return false; }
    bool ok = true;

    struct data_packet packet;

    int elements_in_window = 0;
    int base_index = 0;     // oldest unACKed slot in buffer
    int next_index = 0;     // next free slot in buffer

    uint32_t data_seq = 0;  // next sequence number to send
    uint32_t base_seq = 0;  // oldest unACKed sequence number

    double srtt = -1.0, rtt_variation = 0.0, rto = 1.0;   // seconds
    bool eof_sent = false;

    while (!eof_sent || elements_in_window > 0) {

        // 1. SEND: fill the window
        while (elements_in_window < config->window_size && !eof_sent) {

            size_t bytes_read = fread(packet.payload, 1, config->max_payload, file);
            if (bytes_read == 0 && ferror(file)) {
                fprintf(stderr, "error reading the input file\n");
                ok = false; goto done;
            }
            enum packet_type type = (bytes_read > 0) ? DATA_PACKET : FIN_PACKET;

            size_t pkt_size = build_data_packet(&packet, data_seq, bytes_read, type);

            struct window_slot* slot = &buffer[next_index];
            gettimeofday(&slot->first_send_time, NULL);
            if (!send_packet(sockfd, emulator_addr, &packet, pkt_size)) { ok = false; goto done; }
            log_normal_event(type == FIN_PACKET ? EV_SEND_FIN : EV_SEND_DATA, data_seq, pkt_size, 0);

            slot->packet = packet;
            slot->packet_size = pkt_size;
            slot->retransmitted = false;
            slot->has_acked = false;
            slot->retries = 0;
            slot->deadline = tv_to_sec(&slot->first_send_time) + rto;

            next_index = (next_index + 1) % config->window_size;
            elements_in_window++;
            data_seq = (data_seq + 1) % mod;
            if (type == FIN_PACKET) eof_sent = true;
        }

        // 2. the earliest timer among the unACKed packets decides how long we may wait
        double earliest = DBL_MAX;
        for (int i = 0; i < elements_in_window; i++) {
            struct window_slot* s = &buffer[(base_index + i) % config->window_size];
            if (!s->has_acked && s->deadline < earliest) earliest = s->deadline;
        }
        if (earliest == DBL_MAX) earliest = now_sec();   // cannot happen: the base is always unACKed

        // 3. wait for an ACK (absolute deadline, same as in GBN)
        uint32_t ack_seq;
        struct timeval recv_time;
        enum ack_result result = wait_for_any_ack(sockfd, earliest, &ack_seq, &recv_time);
        if (result == ACK_ERROR) { ok = false; goto done; }

        // 4. handle the ACK: SR acknowledges one packet, not a range
        if (result == ACK_OK) {
            uint32_t offset = (ack_seq - base_seq + mod) % mod;
            struct window_slot* s = NULL;
            if (offset < (uint32_t)elements_in_window)
                s = &buffer[(base_index + offset) % config->window_size];

            if (s && !s->has_acked) {
                s->has_acked = true;
                log_normal_event(EV_ACK_RECV, ack_seq, -1, -1);

                if (!s->retransmitted) {      // Karn's rule
                    update_RTT_estimator(s->first_send_time, recv_time, &srtt, &rtt_variation,
                                         &rto, config->max_rto, config->min_rto);
                    long rtt_us = (recv_time.tv_sec - s->first_send_time.tv_sec) * 1000000L
                                + (recv_time.tv_usec - s->first_send_time.tv_usec);
                    log_rtt_event(EV_RTT_SAMPLE, ack_seq, rtt_us, (long)(srtt * 1e6), (long)(rto * 1e6));

                    for (int j = 0; j < elements_in_window; j++) {
                        struct window_slot* w = &buffer[(base_index + j) % config->window_size];
                        if (!w->has_acked && !w->retransmitted) {
                            double dl = tv_to_sec(&w->first_send_time) + rto;
                            if (dl > w->deadline) w->deadline = dl;
                        }
                    }
                }
            } else {
                log_normal_event(EV_AKC_STALE, ack_seq, -1, -1);   // old, out of window, or duplicate ACK
            }
        }

        // 5. slide the window past every consecutive ACKed packet
        while (elements_in_window > 0 && buffer[base_index].has_acked) {
            base_index = (base_index + 1) % config->window_size;
            base_seq = (base_seq + 1) % mod;
            elements_in_window--;
        }

        // 6. resend ONLY the packets whose own timer expired
        double now = now_sec();
        double rto_expired = rto;       // logged before the backoff
        bool backed_off = false;

        for (int i = 0; i < elements_in_window; i++) {
            struct window_slot* s = &buffer[(base_index + i) % config->window_size];
            if (s->has_acked || s->deadline > now) continue;

            long srtt_us = (srtt < 0) ? -1 : (long)(srtt * 1e6);
            log_rtt_event(EV_TIMEOUT, s->packet.header.seq_num, -1, srtt_us, (long)(rto_expired * 1e6));

            if (!backed_off) {          // double once per round, not once per packet
                rto *= 2;
                if (rto > config->max_rto) rto = config->max_rto;
                backed_off = true;
            }

            if (++s->retries > config->max_retries) {
                if (s->packet.header.type == FIN_PACKET && elements_in_window == 1) {
                    fprintf(stderr, "WARNING: FIN was never acknowledged. All data was "
                                    "acknowledged, so the receiver most likely finished.\n");
                    ok = false;
                    goto done;          // ok stays true
                }
                fprintf(stderr, "Max retries reached, no ACK for seq %u\n", s->packet.header.seq_num);
                ok = false; goto done;
            }

            s->retransmitted = true;
            s->deadline = now + rto;
            if (!send_packet(sockfd, emulator_addr, &s->packet, s->packet_size)) { ok = false; goto done; }
            log_normal_event(s->packet.header.type == FIN_PACKET ? EV_SEND_FIN : EV_SEND_DATA,
                             s->packet.header.seq_num, s->packet_size, 1);
        }
    }

done:
    free(buffer);
    return ok;
}


