#pragma once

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

// SDSPI on SPI3. This scaffold opens the PSBT file for reading only.
#define PS_S3_SD_MOSI 16
#define PS_S3_SD_MISO 17
#define PS_S3_SD_SCLK 18
#define PS_S3_SD_CS 15
