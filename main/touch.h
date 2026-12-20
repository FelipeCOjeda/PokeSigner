#pragma once
#include <stdbool.h>
#include "sdkconfig.h"

#if CONFIG_PS_TOUCH_UI
// Positive: one valid contact. Zero: released. Negative: I/O or invalid contact.
int touch_read(int *x, int *y);
int touch_init(void);
#if CONFIG_PS_BOARD_CYD_28
bool touch_needs_calibration(void);
int touch_calibrate(void (*draw_target)(int, int));
#endif
#endif
