#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

#include "GBN_sender.h"
#include "packet.h"
#include "sender_config.h"
#include "sender_helpers.h"
#include "logger.h"
#include "utilities.h"

struct window_slot {                                   
    struct data_packet packet;
    size_t packet_size;
    struct timeval first_send_time;                    // for the RTT sample
    bool retransmitted;                                // Karn's rule
};

bool send_file_GBN(int sockfd, struct sockaddr_in* emulator_addr, FILE* file,
                   const struct configuration* config) {
    struct window_slot* buffer = calloc(config->window_size, sizeof(struct window_slot));   
    if (!buffer) { perror("calloc"); return false; }
    bool ok = true;

    struct data_packet packet;

    int elements_in_window = 0;
    int base_index = 0;   // Oldest unACKed slot in buffer
    int next_index = 0;   // Next free slot in buffer

    uint32_t data_seq = 0;
    uint32_t base_seq = 0; // Oldest unACKed sequence number
    uint32_t mod = 1u << config->k;

    double srtt = -1.0, rtt_variation = 0.0, rto = 1.0; 
    int retries = 0;                                      

    struct timeval timer_start, now;
    bool timer_running = false;
    bool eof_sent = false;

    while (!eof_sent || elements_in_window > 0) {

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
            log_normal_event(type == FIN_PACKET ? EV_SEND_FIN : EV_SEND_DATA,
                             data_seq, pkt_size, 0);

            slot->packet = packet;
            slot->packet_size = pkt_size;
            slot->retransmitted = false;

            next_index = (next_index + 1) % config->window_size;
            elements_in_window++;
            data_seq = (data_seq + 1) % mod;
            if (type == FIN_PACKET) eof_sent = true;

            if (!timer_running) {
                gettimeofday(&timer_start, NULL);
                timer_running = true;
            }
        }

        
        double deadline = tv_to_sec(&timer_start) + rto;                 
        uint32_t ack_seq;
        struct timeval recv_time;
        enum ack_result result = wait_for_any_ack(sockfd, deadline, &ack_seq, &recv_time);   
        if (result == ACK_ERROR) { ok = false; goto done; }              

        if (result == ACK_OK) {
            uint32_t diff = (ack_seq - base_seq + mod) % mod;

            if (diff < (uint32_t)elements_in_window) {
                int acked_count = diff + 1;
                log_normal_event(EV_ACK_RECV, ack_seq, -1, -1);          


                struct window_slot* acked = &buffer[(base_index + (int)diff) % config->window_size];   
                if (!acked->retransmitted) {
                    update_RTT_estimator(acked->first_send_time, recv_time, &srtt, &rtt_variation,
                                         &rto, config->max_rto, config->min_rto);
                    long rtt_us = (recv_time.tv_sec - acked->first_send_time.tv_sec) * 1000000L
                                + (recv_time.tv_usec - acked->first_send_time.tv_usec);
                    log_rtt_event(EV_RTT_SAMPLE, ack_seq, rtt_us, (long)(srtt * 1e6), (long)(rto * 1e6));
                }

                elements_in_window -= acked_count;
                base_seq = (ack_seq + 1) % mod;
                base_index = (base_index + acked_count) % config->window_size;
                retries = 0;                                             

                if (elements_in_window == 0) {
                    timer_running = false;
                } else {
                    gettimeofday(&timer_start, NULL);                    
                }
            } else {
                log_normal_event(EV_AKC_STALE, ack_seq, -1, -1);         
            }
        }

        
        if (timer_running) {
            gettimeofday(&now, NULL);
            if (tv_to_sec(&now) >= tv_to_sec(&timer_start) + rto) {     
                long srtt_us = (srtt < 0) ? -1 : (long)(srtt * 1e6);
                log_rtt_event(EV_TIMEOUT, base_seq, -1, srtt_us, (long)(rto * 1e6));   

                rto *= 2;
                if (rto > config->max_rto) rto = config->max_rto;
                retries++;

                if (retries > config->max_retries) {                     
                    if (eof_sent && elements_in_window == 1) {           
                        fprintf(stderr, "WARNING: FIN was never acknowledged. All data was "
                                        "acknowledged, so the receiver most likely finished.\n");
                        ok = false;
                        goto done;                                       
                    }
                    fprintf(stderr, "Max retries reached, no ACK for seq %u\n", base_seq);
                    ok = false; goto done;
                }

                
                for (int i = 0; i < elements_in_window; i++) {
                    struct window_slot* slot = &buffer[(base_index + i) % config->window_size];
                    if (!send_packet(sockfd, emulator_addr, &slot->packet, slot->packet_size)) {
                        ok = false; goto done;
                    }
                    slot->retransmitted = true;                          
                    log_normal_event(slot->packet.header.type == FIN_PACKET ? EV_SEND_FIN : EV_SEND_DATA,
                                     slot->packet.header.seq_num, slot->packet_size, 1);   
                }
                gettimeofday(&timer_start, NULL);
            }
        }
    }

done:                                                                   
    free(buffer);
    return ok;
}

