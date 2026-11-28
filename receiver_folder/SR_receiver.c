#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include "SR_receiver.h"
#include "packet.h"
#include "logger.h"
#include "receiver_helpers.h"

struct recv_slot {
    struct data_packet packet;
    bool valid;                  // is a packet stored in this slot?
};

// After the FIN is delivered, everything valid that still arrives is a duplicate of something
// already accepted, so just ACK it again (its earlier ACK was probably lost).
static void sr_linger(int sockfd , double linger_seconds){
    struct data_packet packet;
    struct sockaddr_in source_addr;
    ssize_t recv_bytes;

    if(!set_receive_timeout(sockfd , linger_seconds)) return;

    while(receive_packet(sockfd , &packet , &source_addr , &recv_bytes) == RECV_OK){
        if(!is_senderPacket_valid(&packet , recv_bytes)) continue;

        if(packet.header.type == FIN_PACKET)
            log_normal_event(EV_FIN_REACK , packet.header.seq_num , -1 , -1);
        else
            log_normal_event(EV_REVC_DUP , packet.header.seq_num , packet.header.payload_length , -1);

        send_ack(sockfd , &source_addr , packet.header.seq_num);
    }
}

bool receive_file_SR(int sockfd , FILE* file , const struct configuration* config){
    struct data_packet packet;
    struct sockaddr_in source_addr;
    ssize_t recv_bytes;

    uint32_t seq_space = 1u << config->k;
    uint32_t W = (uint32_t)config->window_size;

    uint32_t exp_seq = 0;      // oldest packet not yet delivered (start of the receiver window)
    int base_index = 0;        // buffer slot that belongs to exp_seq

    struct recv_slot* buffer = calloc(W , sizeof(struct recv_slot));
    if(!buffer){ perror("calloc"); return false; }

    bool ok = true;
    bool fin_delivered = false;

    set_receive_timeout(sockfd , config->timeout_duration);

    while(!fin_delivered){
        enum recv_result result = receive_packet(sockfd , &packet , &source_addr , &recv_bytes);

        if(result == RECV_TIMEOUT){
            fprintf(stderr , "nothing received for %.0f s , giving up\n" , config->timeout_duration);
            ok = false; goto done;
        }
        if(result == RECV_ERROR){ ok = false; goto done; }

        if(!is_senderPacket_valid(&packet , recv_bytes)){
            log_normal_event(EV_RECV_CORRUPT , -1 , recv_bytes , -1);
            continue;
        }

        uint32_t seq_num = packet.header.seq_num;
        uint32_t offset  = (seq_num + seq_space - exp_seq) % seq_space;
        uint32_t back    = (exp_seq + seq_space - seq_num) % seq_space;

        if(offset < W){
            struct recv_slot* slot = &buffer[(base_index + offset) % W];

            if(!slot->valid){
                slot->packet = packet;
                slot->valid = true;
                if(packet.header.type == FIN_PACKET)
                    log_normal_event(EV_FIN_RECV , seq_num , -1 , -1);
                else
                    log_normal_event(EV_RECV_DATA , seq_num , packet.header.payload_length , -1);
            }else{
                log_normal_event(EV_REVC_DUP , seq_num , packet.header.payload_length , -1);
            }
            send_ack(sockfd , &source_addr , seq_num);

            
            while(buffer[base_index].valid){
                struct recv_slot* s = &buffer[base_index];

                if(s->packet.header.type == FIN_PACKET){
                    fin_delivered = true;         
                    break;
                }
                if(!write_payload(file , &s->packet)){ ok = false; goto done; }

                s->valid = false;
                base_index = (base_index + 1) % W;
                exp_seq = (exp_seq + 1) % seq_space;
            }
        }
        else if(back >= 1 && back <= W){
            // already delivered earlier: our ACK was probably lost, so ACK again
            log_normal_event(EV_REVC_DUP , seq_num , packet.header.payload_length , -1);
            send_ack(sockfd , &source_addr , seq_num);
        }
        // else: outside both zones, ignore
    }

    fflush(file);
    sr_linger(sockfd , config->linger_duration);

done:
    free(buffer);
    return ok;
}