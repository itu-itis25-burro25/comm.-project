#ifndef _SR_SENDER_H
#define _SR_SENDER_H

#include <stdio.h>
#include <arpa/inet.h>
#include <stdbool.h>

#include "sender_config.h"

bool send_file_SR(int sockfd ,struct sockaddr_in* emulator_addr ,
      FILE* file , struct configuration const* config);

#endif