#ifndef _GBN_RECEIVER_H
#define _GBN_RECEIVER_H

#include <stdio.h>

#include "receiver_config.h"

bool receive_file_GBN(int sockfd , FILE* file , const struct configuration* config);

#endif