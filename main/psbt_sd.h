#pragma once
#include "sdkconfig.h"

#if CONFIG_PS_BOARD_S3_TOUCH
#include <stddef.h>
#include <stdint.h>

// NULL means success. The caller owns the buffer returned by psbt_sd_read.
const char *psbt_sd_read(uint8_t **out, size_t *length);
const char *psbt_sd_write(const uint8_t *data, size_t size);
#endif
