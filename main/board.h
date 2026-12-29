#pragma once
// Per-board geometry for the tile renderer.
#include "sdkconfig.h"

#if CONFIG_PS_BOARD_CYD_28
#include "board_config.h"
#define LCD_W 320
#define LCD_H 240
#define TPX 10
#define BIGPX 20
#define GW (LCD_W / TPX)
#define TOUCH_FOOTER_HEIGHT 40
#define GH ((LCD_H - TOUCH_FOOTER_HEIGHT) / TPX)
#define LCD_ST7735 0
#define BOARD_NAME "ESP32-2432S028R"
#define IDLE_SPR_SC 3
#define IDLE_SPR_X ((LCD_W - 16 * IDLE_SPR_SC) / 2)
#define IDLE_SPR_Y 140
#define SPLASH_SC 3
#define SPLASH_Y 52
#define CELEB_SC 2
#define MASCOT_ANIM 1
#elif CONFIG_PS_TOUCH_UI
#include "board_config.h"
#define LCD_W (PS_S3_LANDSCAPE ? 480 : 320)
#define LCD_H (PS_S3_LANDSCAPE ? 320 : 480)
#define TPX 16
#define BIGPX 32
#define GW (LCD_W / TPX)
#define TOUCH_FOOTER_HEIGHT 48
#define GH ((LCD_H - TOUCH_FOOTER_HEIGHT) / TPX)
#define LCD_ST7735 0
#if CONFIG_PS_S3_JC3248W535C
#define BOARD_NAME "JC3248W535C_I_Y"
#else
#define BOARD_NAME "ESP32-S3 touch"
#endif
#define IDLE_SPR_SC 3
#define IDLE_SPR_X (LCD_W - 66)
#if CONFIG_PS_S3_JC3248W535C
#define IDLE_SPR_Y (PS_S3_LANDSCAPE ? 54 : 192)
#else
#define IDLE_SPR_Y 54
#endif
#define SPLASH_SC 4
#define SPLASH_Y 62
#define CELEB_SC 3
#if CONFIG_PS_S3_JC3248W535C
#define MASCOT_ANIM 1
#else
#define MASCOT_ANIM 0
#endif
#elif CONFIG_PS_BOARD_C3_SPOTPEAR_144
// 128x128 ST7735: 16x16 tiles of 8x8 drawn at 1x
#define LCD_W   128
#define LCD_H   128
#define GW      16
#define GH      16
#define TPX     8      // tile size in px (8 = 1x)
#define BIGPX   16     // glyph size of "big" rows (spans 2 grid rows)
#define LCD_ST7735 1
#define BOARD_NAME "ESP32-C3 1.44"
// mascot placement: idle (inside the box, white bg), splash, celebration area
#define IDLE_SPR_SC 2
#define IDLE_SPR_X  48
#define IDLE_SPR_Y  84
#define SPLASH_SC   3
#define SPLASH_Y    40
#define CELEB_SC    3
#define MASCOT_ANIM 0          // static mascot on the C3
#elif CONFIG_PS_BOARD_TDISPLAY_114
// 240x135 ST7789V landscape: 20x11 tiles of 8x8 drawn at 1.5x (12 px)
#define LCD_W   240
#define LCD_H   135
#define GW      20
#define GH      11
#define TPX     12
#define BIGPX   24
#define LCD_ST7735 0
#define BOARD_NAME "T-Display 1.14"
#define IDLE_SPR_SC 3
#define IDLE_SPR_X  174
#define IDLE_SPR_Y  (TOPM + 30)
#define SPLASH_SC   3
#define SPLASH_Y    (TOPM + 48)
#define CELEB_SC    3
#define MASCOT_ANIM 1
#else
// 320x172 ST7789 landscape: 20x10 tiles of 8x8 drawn at 2x
#define LCD_W   320
#define LCD_H   172
#define GW      20
#define GH      10
#define TPX     16
#define BIGPX   32
#define LCD_ST7735 0
#define BOARD_NAME "ESP32-C6 1.47"
#define IDLE_SPR_SC 4
#define IDLE_SPR_X  228
#define IDLE_SPR_Y  (TOPM + 40)
#define SPLASH_SC   4
#define SPLASH_Y    (TOPM + 62)
#define CELEB_SC    4
#define MASCOT_ANIM 1
#endif

#define TW      (GW - 2)                 // text columns inside a box
#if CONFIG_PS_TOUCH_UI
#define TOPM 0
#else
#define TOPM ((LCD_H - GH * TPX) / 2)
#endif

// QR geometry.
#if CONFIG_PS_BOARD_CYD_28
#define QR_PX 3
#define QR_MAXVER 10
#define QR_TSZ 0
#elif CONFIG_PS_TOUCH_UI
#define QR_PX 4
#define QR_MAXVER 10
#define QR_TSZ 0
#elif CONFIG_PS_BOARD_C3_SPOTPEAR_144
#define QR_PX 2
#define QR_MAXVER 10
#define QR_TSZ 0
#elif CONFIG_PS_BOARD_TDISPLAY_114
#define QR_PX 2
#define QR_MAXVER 11
#define QR_TSZ 12
#else
#define QR_PX 3
#define QR_MAXVER 9
#define QR_TSZ 12
#endif
