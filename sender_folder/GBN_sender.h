#ifndef _GBN_SENDER_H
#define _GBN_SENDER_H

#include <stdbool.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <stdio.h>

#include "sender_config.h"

bool send_file_GBN(int sockfd, struct sockaddr_in* emulator_addr, FILE* file,
                   const struct configuration* config);

#endif
