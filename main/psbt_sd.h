#pragma once
#include "sdkconfig.h"

#if CONFIG_PS_BOARD_S3_TOUCH
// Scaffold: inspect a bounded binary PSBT envelope, without signing or writing.
int psbt_sd_inspect(void);
#endif
