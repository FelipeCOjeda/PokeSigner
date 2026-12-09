#pragma once
#include "sdkconfig.h"

#if CONFIG_PS_BOARD_S3_TOUCH
// Positive: one valid contact. Zero: released. Negative: I/O or invalid contact.
int touch_read(int *x, int *y);
int touch_init(void);
#endif
