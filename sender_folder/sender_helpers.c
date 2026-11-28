#include <stdio.h>
#include <unistd.h>
#include <stdint.h>
#include <stdbool.h>
#include <errno.h>
#include <sys/time.h>

#include "sender_helpers.h"
#include "crc32.h"
#include "utilities.h"
#include "logger.h"


bool is_ack_valid(struct data_packet* ack , size_t packet_size){
    if(packet_size != sizeof(struct packet_header)) return false;
    if(!isPacket_CRC32_valid(ack , packet_size)) return false;
    if(ack->header.type != ACK_PACKET) return false;

    return true;
}

enum ack_result wait_for_any_ack(int sockfd , double deadline , uint32_t* ack_seq , struct timeval* recv_time){
    struct data_packet ack;

    while(1){
        struct timeval now;
        gettimeofday(&now , NULL);
        double remaining = deadline - tv_to_sec(&now);
        if(remaining <= 0) return ACK_TIMEOUT;

        struct timeval tv;
        tv.tv_sec = (time_t)remaining;
        tv.tv_usec = (suseconds_t)((remaining - tv.tv_sec) * 1000000.0);
        if(tv.tv_sec == 0 && tv.tv_usec == 0) tv.tv_usec = 1;

        if(setsockopt(sockfd , SOL_SOCKET , SO_RCVTIMEO , (const char*)&tv , sizeof(tv)) < 0){
            perror("setsockopt failed");
            return ACK_ERROR;
        }

        ssize_t recv_bytes = recvfrom(sockfd , &ack , sizeof(ack) , 0 , NULL , NULL);
        if(recv_bytes < 0){
            if(errno == EAGAIN || errno == EWOULDBLOCK) continue;
            perror("ack receive failed");
            return ACK_ERROR;
        }
        gettimeofday(recv_time , NULL);

        if(!is_ack_valid(&ack , recv_bytes)){
            log_normal_event(EV_ACK_CORRUPT , -1 , recv_bytes , -1);
            continue;
        }

        *ack_seq = ack.header.seq_num;
        return ACK_OK;
    }
}
enum ack_result wait_for_ack(int sockfd , uint32_t exp_seq , double deadline , struct timeval* recv_time){
    while(1){
        uint32_t got;
        enum ack_result r = wait_for_any_ack(sockfd , deadline , &got , recv_time);
        if(r != ACK_OK) return r;

        if(got == exp_seq){
            log_normal_event(EV_ACK_RECV , got , -1 , -1);
            return ACK_OK;
        }
        log_normal_event(EV_AKC_STALE , got , -1 , -1);
    }
}

bool send_packet(int sockfd , struct sockaddr_in* emulator_address , struct data_packet* packet , size_t packet_size){

    ssize_t send_bytes = sendto(sockfd , packet , packet_size , 0 , 
        (struct sockaddr*)emulator_address , sizeof(*emulator_address));

    
    if(send_bytes < 0){
        perror("failed to send packet 'sendto' functcion\n");
        return false;
    }
    else if((size_t)send_bytes < packet_size){
        perror("couldn't send all the packet!!\n");
        return false;
    }

    return true;
}

