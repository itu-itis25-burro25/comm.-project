#ifndef _SR_RECEIVER_H
#define _SR_RECEIVER_H

#include <stdio.h>
#include <stdbool.h>

#include "receiver_config.h"

bool receive_file_SR(int sockfd , FILE* file , struct configuration const* config);

#endif