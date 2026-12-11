#pragma once

#if CONFIG_PS_S3_JC3248W535C
#define PS_S3_LANDSCAPE 1
#define PS_S3_NATIVE_WIDTH 320
#define PS_S3_NATIVE_HEIGHT 480
#define PS_S3_LCD_SCLK 47
#define PS_S3_LCD_CS 45
#define PS_S3_LCD_BL 1
#define PS_S3_LCD_D0 21
#define PS_S3_LCD_D1 48
#define PS_S3_LCD_D2 40
#define PS_S3_LCD_D3 39
#define PS_S3_LCD_HZ 40000000
#define PS_S3_TOUCH_SDA 4
#define PS_S3_TOUCH_SCL 8
#define PS_S3_TOUCH_ADDRESS 0x3b
#define PS_S3_TOUCH_SWAP PS_S3_LANDSCAPE
#define PS_S3_TOUCH_FLIP_X 0
#define PS_S3_TOUCH_FLIP_Y PS_S3_LANDSCAPE
#define PS_S3_SD_CLK 12
#define PS_S3_SD_CMD 11
#define PS_S3_SD_D0 13
#else
// Reference wiring for a discrete ESP32-S3 + SPI ST7796S + I2C FT6x36.
// Compare against the board schematic before flashing.
#define PS_S3_LANDSCAPE 1
#define PS_S3_LCD_MOSI 11
#define PS_S3_LCD_SCLK 12
#define PS_S3_LCD_CS 10
#define PS_S3_LCD_DC 9
#define PS_S3_LCD_RST 8
#define PS_S3_LCD_BL 7
#define PS_S3_LCD_HZ 20000000
#define PS_S3_LCD_BGR 1
#define PS_S3_LCD_INVERT 0

#define PS_S3_TOUCH_SDA 4
#define PS_S3_TOUCH_SCL 5
#define PS_S3_TOUCH_ADDRESS 0x38
#define PS_S3_TOUCH_SWAP PS_S3_LANDSCAPE
#define PS_S3_TOUCH_FLIP_X PS_S3_LANDSCAPE
#define PS_S3_TOUCH_FLIP_Y 0

// SDSPI on SPI3 for importing unsigned.psbt and exporting signed.psbt.
#define PS_S3_SD_MOSI 16
#define PS_S3_SD_MISO 17
#define PS_S3_SD_SCLK 18
#define PS_S3_SD_CS 15
#endif
