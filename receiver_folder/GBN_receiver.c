#include <stdbool.h>
#include <stdio.h>
#include <sys/socket.h>


#include "packet.h"
#include "receiver_config.h"
#include "receiver_helpers.h"
#include "logger.h"
#include "utilities.h"


bool receive_file_GBN(int sockfd , FILE* file , const struct configuration* config){
    struct data_packet packet;
    struct sockaddr_in source_addr;
    ssize_t recv_bytes;

    uint32_t seq_space = 1u << config->k;
    uint32_t exp_seq = 0;
    bool got_any = false;            // has at least one packet been accepted yet?

    set_receive_timeout(sockfd , config->timeout_duration);

    while(1){
        enum recv_result result = receive_packet(sockfd , &packet , &source_addr , &recv_bytes);

        if(result == RECV_TIMEOUT){
            //log_normal_event(EV_IDLE_TIMEOUT , -1 , -1 , -1);
            fprintf(stderr , "nothing received for %.0f s , giving up\n" , config->timeout_duration);
            return false;
        }
        if(result == RECV_ERROR) return false;

        if(!is_senderPacket_valid(&packet , recv_bytes)){
            log_normal_event(EV_RECV_CORRUPT , -1 , recv_bytes , -1);
            continue;
        }

        uint32_t seq_num = packet.header.seq_num;

        if(seq_num == exp_seq && packet.header.type == DATA_PACKET){
            if(!write_payload(file , &packet)) return false;
            log_normal_event(EV_RECV_DATA , seq_num , packet.header.payload_length , -1);

            send_ack(sockfd , &source_addr , seq_num);
            exp_seq = (exp_seq + 1) % seq_space;
            got_any = true;
        }
        else if(seq_num == exp_seq){
            log_normal_event(EV_FIN_RECV , seq_num , -1 , -1);
            send_ack(sockfd , &source_addr , seq_num);
            linger_and_reack__fin(sockfd , seq_num , config->linger_duration);
            return true;
        }
        else{                                              
            log_normal_event(EV_REVC_DUP , seq_num , packet.header.payload_length , -1);

            if(got_any){                                   
                send_ack(sockfd , &source_addr , (exp_seq + seq_space - 1) % seq_space);
            }
        }
    }
}

