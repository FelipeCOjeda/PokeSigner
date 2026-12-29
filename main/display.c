// Tile renderer over esp_lcd SPI. Two panels:
//  - C6 Waveshare 1.47: ST7789 via the esp_lcd vendor driver, 320x172 landscape, tiles at 2x
//  - C3 Spotpear 1.44: ST7735S with a small built-in init sequence, 128x128, tiles at 1x
#include "qrcodegen.h"
#include "display.h"
#if CONFIG_PS_DISPLAY_ST7789
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include <stdlib.h>

#if CONFIG_PS_S3_JC3248W535C
#include "jc3248w535c_lcd.h"
#if PS_S3_LANDSCAPE
#include "esp_attr.h"
#include <stdio.h>
#include "esp_heap_caps.h"
#include "bs_crypto.h"
#endif
#define PANEL_BL PS_S3_LCD_BL
#elif CONFIG_PS_TOUCH_UI
#define PANEL_MOSI PS_S3_LCD_MOSI
#define PANEL_SCLK PS_S3_LCD_SCLK
#define PANEL_CS PS_S3_LCD_CS
#define PANEL_DC PS_S3_LCD_DC
#define PANEL_RST PS_S3_LCD_RST
#define PANEL_BL PS_S3_LCD_BL
#define PANEL_HZ PS_S3_LCD_HZ
#else
#define PANEL_MOSI CONFIG_PS_LCD_MOSI
#define PANEL_SCLK CONFIG_PS_LCD_SCLK
#define PANEL_CS CONFIG_PS_LCD_CS
#define PANEL_DC CONFIG_PS_LCD_DC
#define PANEL_RST CONFIG_PS_LCD_RST
#define PANEL_BL CONFIG_PS_LCD_BL
#define PANEL_HZ ((LCD_ST7735 ? 27 : 40) * 1000000)
#endif
#define RAW_DCS (LCD_ST7735 || (CONFIG_PS_TOUCH_UI && !CONFIG_PS_S3_JC3248W535C))

#if (CONFIG_PS_TOUCH_UI && PS_S3_LCD_BGR) || (!CONFIG_PS_TOUCH_UI && CONFIG_PS_LCD_BGR)
#define BGR_BIT 0x08
#else
#define BGR_BIT 0x00
#endif
#if (CONFIG_PS_TOUCH_UI && PS_S3_LCD_INVERT) || (!CONFIG_PS_TOUCH_UI && CONFIG_PS_LCD_INVERT)
#define INV_CMD 0x21
#else
#define INV_CMD 0x20
#endif

#define W LCD_W
#define H LCD_H
#define ROWPX TPX                  // pixel height of one grid row

extern const uint8_t FONT8X8[95][8];

// RGB565, palette inspired by the lavender tones of 1990s handheld color screens
static const uint16_t PAL[P_COUNT] = {
    0xFFDF,  // white   F8F8F8
    0xCE1E,  // lav     C8C0F0
    0x7318,  // purple  7060C0
    0x2108,  // ink     202040
    0xD986,  // red     D83030
    0x3508,  // green   30A040
    0xFE40,  // yellow  F8C800
    0x3298,  // blue    3050C0
};

static const uint8_t TILES[32][8] = {
    [0x01] = {0xE0, 0xFF, 0xE0, 0x5F, 0x50, 0x50, 0x50, 0x50},  // TL
    [0x02] = {0x07, 0xFF, 0x07, 0xFA, 0x0A, 0x0A, 0x0A, 0x0A},  // TR
    [0x03] = {0x50, 0x50, 0x50, 0x50, 0x5F, 0xE0, 0xFF, 0xE0},  // BL
    [0x04] = {0x0A, 0x0A, 0x0A, 0x0A, 0xFA, 0x07, 0xFF, 0x07},  // BR
    [0x05] = {0x00, 0xFF, 0x00, 0xFF, 0x00, 0x00, 0x00, 0x00},  // top edge
    [0x06] = {0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00},  // bottom edge
    [0x07] = {0x50, 0x50, 0x50, 0x50, 0x50, 0x50, 0x50, 0x50},  // left edge
    [0x0e] = {0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A},  // right edge
    [0x10] = {0x00, 0x60, 0x70, 0x78, 0x7C, 0x78, 0x70, 0x60},  // arrow
    [0x11] = {0x00, 0x00, 0xFE, 0x7C, 0x38, 0x10, 0x00, 0x00},  // down
    [0x12] = {0x00, 0x22, 0x00, 0x00, 0x00, 0x88, 0x00, 0x00},  // dots
    [0x13] = {0x28, 0x7C, 0x62, 0x7C, 0x62, 0x62, 0x7C, 0x28},  // bitcoin sign
    [0x14] = {0x00, 0x00, 0x18, 0x3C, 0x3C, 0x18, 0x00, 0x00},  // die pip
};

static esp_lcd_panel_io_handle_t s_io;
#if !RAW_DCS && !CONFIG_PS_S3_JC3248W535C
static esp_lcd_panel_handle_t s_panel;   // ST7789 only
#endif
static SemaphoreHandle_t s_done, s_lock;
static uint16_t s_band[2][W * ROWPX];
static int s_cur, s_ready;
#if RAW_DCS
static int s_xoff, s_yoff;               // ST7735 RAM offsets for the current orientation
#endif

static bool on_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx) {
    BaseType_t hp = pdFALSE;
    xSemaphoreGiveFromISR(s_done, &hp);
    return hp == pdTRUE;
}

static inline uint16_t sw(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }

static const uint8_t *glyph(unsigned char c) {
    static const uint8_t blank[8];
    if (c < 32) return TILES[c];
    if (c > 126) return blank;
    return FONT8X8[c - 32];
}

/* ------------------------------------------------------------ panel access */

#if RAW_DCS
static void tx(uint8_t cmd, const uint8_t *d, size_t n) { esp_lcd_panel_io_tx_param(s_io, cmd, d, n); }

static void dcs_window(int x0, int y0, int x1, int y1) {
    x0 += s_xoff; x1 += s_xoff;
    y0 += s_yoff; y1 += s_yoff;
    uint8_t ca[4] = {x0 >> 8, x0, x1 >> 8, x1};
    uint8_t ra[4] = {y0 >> 8, y0, y1 >> 8, y1};
    tx(0x2A, ca, 4);
    tx(0x2B, ra, 4);
}
#endif

#if CONFIG_PS_S3_JC3248W535C
static esp_err_t jc_command(uint8_t cmd, const void *data, size_t size) {
    return esp_lcd_panel_io_tx_param(s_io, (0x02u << 24) | ((uint32_t)cmd << 8), data, size);
}

// Caller owns the DMA completion semaphore across each transfer.
static void jc_send_strip(int native_y, int rows, const uint16_t *pixels) {
    const int right = PS_S3_NATIVE_WIDTH - 1;
    const uint8_t columns[] = {0, 0, right >> 8, right & 255};
    esp_err_t err = jc_command(0x2a, columns, sizeof(columns));
    if (err == ESP_OK) {
        const int cmd = (0x32u << 24) | ((native_y == 0 ? 0x2cu : 0x3cu) << 8);
        err = esp_lcd_panel_io_tx_color(s_io, cmd, pixels,
                                       (size_t)PS_S3_NATIVE_WIDTH * rows * sizeof(*pixels));
    }
    // A failed frame must not leave an earlier confirmation screen interactive.
    if (err != ESP_OK) abort();
}

#if PS_S3_LANDSCAPE
#define JC_FRAME_BYTES (PS_S3_NATIVE_WIDTH * PS_S3_NATIVE_HEIGHT * sizeof(uint16_t))
static uint16_t *s_native_frame;
DMA_ATTR static uint16_t s_native_band[PS_S3_NATIVE_WIDTH * ROWPX];

static void jc_rotate_strip(int y, int rows, const uint16_t *pixels) {
    for (int row = 0; row < rows; row++) {
        const int native_x = PS_S3_NATIVE_WIDTH - 1 - (y + row);
        for (int x = 0; x < W; x++)
            s_native_frame[x * PS_S3_NATIVE_WIDTH + native_x] = pixels[row * W + x];
    }
    if (y + rows != H) return;

    // The panel always receives a complete native portrait frame, even
    // though the UI and touch run in logical landscape coordinates.
    for (int native_y = 0; native_y < PS_S3_NATIVE_HEIGHT; native_y += ROWPX) {
        const int remaining = PS_S3_NATIVE_HEIGHT - native_y;
        const int count = remaining < ROWPX ? remaining : ROWPX;
        if (xSemaphoreTake(s_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            puts("LCD: tempo esgotado aguardando o DMA QSPI");
            abort();
        }
        memcpy(s_native_band, s_native_frame + native_y * PS_S3_NATIVE_WIDTH,
               (size_t)PS_S3_NATIVE_WIDTH * count * sizeof(*s_native_band));
        jc_send_strip(native_y, count, s_native_band);
    }
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(1000)) != pdTRUE) {
        puts("LCD: ultimo bloco QSPI sem confirmacao");
        abort();
    }
    bs_wipe(s_native_frame, JC_FRAME_BYTES);
    bs_wipe(s_native_band, sizeof(s_native_band));
    xSemaphoreGive(s_done);
}
#endif
#endif

static void push(int y, int h) {
#if CONFIG_PS_S3_JC3248W535C && PS_S3_LANDSCAPE
    jc_rotate_strip(y, h, s_band[s_cur]);
#else
    xSemaphoreTake(s_done, portMAX_DELAY);  // previous transfer finished
#if CONFIG_PS_S3_JC3248W535C
    jc_send_strip(y, h, s_band[s_cur]);
#elif RAW_DCS
#if CONFIG_PS_BOARD_CYD_28 && PS_CYD_LCD_MIRROR_HORIZONTAL
    // E32R28T scans landscape columns in reverse order. Correct every strip,
    // including QR codes, sprites and touch controls, before sending it.
    for (int row = 0; row < h; row++) {
        uint16_t *pixels = s_band[s_cur] + row * W;
        for (int x = 0; x < W / 2; x++) {
            uint16_t left = pixels[x];
            pixels[x] = pixels[W - 1 - x];
            pixels[W - 1 - x] = left;
        }
    }
#endif
    dcs_window(0, y, W - 1, y + h - 1);
    esp_lcd_panel_io_tx_color(s_io, 0x2C, s_band[s_cur], (size_t)W * h * 2);
#else
    esp_lcd_panel_draw_bitmap(s_panel, 0, y, W, y + h, s_band[s_cur]);
#endif
#endif
    s_cur ^= 1;
}

/* ------------------------------------------------------------ rendering */

// Draws `rows` pixel rows of a tile scaled to sz x sz pixels (sz = 8 * scale; any
// size, e.g. 12 = 1.5x) into band b at x, starting at tile pixel row ysub.
static void put_tile(uint16_t *b, int x, unsigned char c, int sz, uint16_t fg, uint16_t bg, int ysub, int rows) {
    const uint8_t *g = glyph(c);
    for (int py = 0; py < rows; py++) {
        int gy = (py + ysub) * 8 / sz;
        uint8_t bits = gy < 8 ? g[gy] : 0;
        uint16_t *row = b + py * W;
        for (int px = 0; px < sz && x + px < W; px++)
            row[x + px] = (bits & (0x80 >> (px * 8 / sz))) ? fg : bg;
    }
}

#if CONFIG_PS_TOUCH_UI
#include "esp_timer.h"
#include "mascot.h"

static uint16_t sprite_color(char c);
static int64_t s_signy_happy_until;
static int64_t s_signy_blink_until;

void disp_signy_react(bool happy) {
    const int64_t now = esp_timer_get_time();
    if (happy) s_signy_happy_until = now + 550000;
    else s_signy_blink_until = now + 180000;
}

static void touch_footer(void) {
    static const char *const labels[3] = {"VOLTAR", "OK", "AVANCAR"};
    const uint16_t bg = sw(PAL[P_INK]), fg = sw(PAL[P_WHITE]);
    const int64_t now = esp_timer_get_time();
    const char *const *face = now < s_signy_blink_until || now % 4300000 < 180000 ? SIGNY_BLINK :
                              now < s_signy_happy_until ? SIGNY_HAPPY : SIGNY_OPEN;
    const int avatar_x = W / 2 - 46, avatar_y = H - 40;
    for (int y = H - TOUCH_FOOTER_HEIGHT; y < H; y += ROWPX) {
        uint16_t *b = s_band[s_cur];
        for (int i = 0; i < W * ROWPX; i++) b[i] = bg;
        for (int row = 0; row < ROWPX; row++) {
            const int jy = y + row - avatar_y;
            if (jy < 0 || jy >= 32) continue;
            for (int x = 0; x < 32; x++) {
                const char pixel = face[jy / 2][x / 2];
#if CONFIG_PS_BOARD_CYD_28
                b[row * W + avatar_x + x] = sw(pixel == '.' ? PAL[P_WHITE] : sprite_color(pixel));
#else
                if (pixel != '.') b[row * W + avatar_x + x] = sw(sprite_color(pixel));
#endif
            }
        }
        if (y == H - 2 * ROWPX) {
            const int glyph = ROWPX >= 14 ? 12 : ROWPX - 2;
            for (int z = 0; z < 3; z++) {
                int x = ((2 * z + 1) * W / 3 - (int)strlen(labels[z]) * glyph) / 2;
                for (int i = 0; labels[z][i]; i++)
                    put_tile(b + 2 * W, x + i * glyph, labels[z][i], glyph, fg, bg, 0, glyph);
            }
        }
        push(y, ROWPX);
    }
}
#if CONFIG_PS_BOARD_CYD_28
void disp_refresh_touch_footer(void) {
    if (!s_ready) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    touch_footer();
    xSemaphoreTake(s_done, portMAX_DELAY);
    xSemaphoreGive(s_done);
    xSemaphoreGive(s_lock);
}
#endif
#endif

static void fill_margin(int y, int h) {
    if (h <= 0) return;
    while (h > 0) {
        int n = h > ROWPX ? ROWPX : h;
        uint16_t *b = s_band[s_cur], c = sw(PAL[P_LAV]);
        for (int i = 0; i < W * n; i++) b[i] = c;
        push(y, n);
        y += n; h -= n;
    }
}

typedef struct {
    const uint16_t *pixels;
    int x, y, width, height;
} grid_sprite_t;

static void disp_grid_frame(const grid_t *g, const grid_sprite_t *sprite) {
    if (!s_ready) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    fill_margin(0, TOPM);
    for (int r = 0; r < GH; r++) {
        int big = g->big[r] && r + 1 < GH;
        for (int sub = 0; sub < (big ? 2 : 1); sub++) {
            uint16_t *b = s_band[s_cur];
            int rr = r + sub;
            for (int c = 0; c < GW; c++) {
                if (big && c > 0 && c < GW - 1) continue;
                put_tile(b, c * ROWPX, (unsigned char)g->ch[rr][c], TPX,
                         sw(PAL[g->fg[rr][c]]), sw(PAL[g->bg[rr][c]]), 0, ROWPX);
            }
            if (big) {
                // interior: text at BIGSC, centered between the two border columns
                uint16_t bg = sw(PAL[g->bg[r][1]]), fg = sw(PAL[g->fg[r][1]]);
                int inner = W - 2 * ROWPX, cw = BIGPX;
                for (int y = 0; y < ROWPX; y++)
                    for (int x = ROWPX; x < W - ROWPX; x++) b[y * W + x] = bg;
                char t[GW + 1]; int n = 0;
                for (int c = 1; c < GW - 1; c++) t[n++] = g->ch[r][c];
                while (n && t[n - 1] == ' ') n--;
                int s = 0; while (s < n && t[s] == ' ') s++;
                int len = n - s; if (len > inner / cw) len = inner / cw;
                int x0 = ROWPX + (inner - len * cw) / 2;
                for (int k = 0; k < len; k++)
                    put_tile(b, x0 + k * cw, (unsigned char)t[s + k], BIGPX, fg, bg, sub * ROWPX, ROWPX);
            }
            const int band_y = TOPM + rr * ROWPX;
            if (sprite) {
                const int first_y = sprite->y > band_y ? sprite->y : band_y;
                const int sprite_end = sprite->y + sprite->height;
                const int end_y = sprite_end < band_y + ROWPX ? sprite_end : band_y + ROWPX;
                for (int y = first_y; y < end_y; y++) {
                    memcpy(b + (y - band_y) * W + sprite->x,
                           sprite->pixels + (y - sprite->y) * sprite->width,
                           (size_t)sprite->width * sizeof(*b));
                }
            }
            push(band_y, ROWPX);
        }
        if (big) r++;
    }
#if CONFIG_PS_TOUCH_UI
    touch_footer();
#else
    fill_margin(TOPM + GH * ROWPX, H - TOPM - GH * ROWPX);
#endif
    xSemaphoreTake(s_done, portMAX_DELAY);
    xSemaphoreGive(s_done);
    xSemaphoreGive(s_lock);
}

void disp_grid(const grid_t *g) { disp_grid_frame(g, NULL); }

/* ------------------------------------------------------------ QR code */

// Whole screen, white background: QR modules of px pixels with the top-left corner at
// qx,qy, and up to 4 short text lines (8x8 font drawn at tsz px) starting at tx,ty.
void disp_qr(const uint8_t *qr, int qx, int qy, int px, int tx, int ty, int tsz,
             const char *const *lines, int nl) {
    if (!s_ready) return;
    int n = qrcodegen_getSize(qr);
    const uint16_t wht = 0xFFFF, blk = 0x0000, ink = sw(PAL[P_INK]);
    xSemaphoreTake(s_lock, portMAX_DELAY);
#if CONFIG_PS_TOUCH_UI
    const int image_height = H - TOUCH_FOOTER_HEIGHT;
#else
    const int image_height = H;
#endif
    for (int y0 = 0; y0 < image_height; y0 += ROWPX) {
        int h = image_height - y0 < ROWPX ? image_height - y0 : ROWPX;
        uint16_t *b = s_band[s_cur];
        for (int y = 0; y < h; y++) {
            int Y = y0 + y, my = Y >= qy ? (Y - qy) / px : n;
            uint16_t *row = b + y * W;
            for (int x = 0; x < W; x++) {
                int mx = x >= qx ? (x - qx) / px : n;
                row[x] = (my < n && mx < n && qrcodegen_getModule(qr, mx, my)) ? blk : wht;
            }
        }
        for (int i = 0; i < nl && tsz > 0; i++) {
            int ly = ty + i * (tsz + tsz / 2);
            int a = ly > y0 ? ly : y0, z = ly + tsz < y0 + h ? ly + tsz : y0 + h;
            if (a >= z) continue;
            for (int k = 0; lines[i][k] && tx + (k + 1) * tsz <= W; k++)
                put_tile(b + (a - y0) * W, tx + k * tsz, (unsigned char)lines[i][k], tsz, ink, wht, a - ly, z - a);
        }
        push(y0, h);
    }
#if CONFIG_PS_TOUCH_UI
    touch_footer();
#endif
    xSemaphoreTake(s_done, portMAX_DELAY);
    xSemaphoreGive(s_done);
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------ sprites */

static uint16_t sprite_color(char c) {
    switch (c) {
    case 'K': return 0x2108;   // outline (ink)
    case 'O': return 0xF4A3;   // bitcoin orange F7931A
    case 'L': return 0xFE0E;   // highlight FFC070
    case 'W': return 0xFFFF;   // eye white
    case 'Y': return 0xFE40;   // spark yellow
    case 'R': return 0xDA06;   // red D84030
    case 'S': return 0xCE59;   // silver C8C8D0
    case 'D': return 0x630E;   // dark grey 606070
    case 'T': return 0x8E98;   // screen teal 8BD3C7
    default:  return PAL[P_LAV];
    }
}

void disp_sprite(const grid_t *g, const char *const rows[16], int bx, int by, int bw, int bh,
                 int dx, int dy, int sc, int sparkle, int bg_pal) {
    if (!s_ready || bw <= 0 || bh <= 0) return;
#if CONFIG_PS_S3_JC3248W535C || CONFIG_PS_BOARD_CYD_28
    if (!g || bx < 0 || by < 0 || bx + bw > W || by + bh > H - TOUCH_FOOTER_HEIGHT) return;
#else
    (void)g;
#endif
    uint16_t *buf = malloc((size_t)bw * bh * 2);
    if (!buf) return;
    uint16_t bg = sw(PAL[bg_pal]);
    for (int i = 0; i < bw * bh; i++) buf[i] = bg;
    if (bg_pal == P_LAV) {   // same dotted pattern as the background tiles, aligned to the grid
        uint16_t dot = sw(PAL[P_PURPLE]);
        for (int y = 0; y < bh; y++)
            for (int x = 0; x < bw; x++) {
                int ty = ((by + y - TOPM) * 8 / TPX) & 7, tx = ((bx + x) * 8 / TPX) & 7;
                if (TILES[0x12][ty] & (0x80 >> tx)) buf[y * bw + x] = dot;
            }
    }
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
            char c = rows[y][x];
            if (c == '.') continue;
            uint16_t col = sw(sprite_color(c));
            for (int yy = 0; yy < sc; yy++)
                for (int xx = 0; xx < sc; xx++) {
                    int px = dx + x * sc + xx, py = dy + y * sc + yy;
                    if (px >= 0 && px < bw && py >= 0 && py < bh) buf[py * bw + px] = col;
                }
        }
    if (sparkle) {   // little stars around the sprite
        static const int8_t S[6][2] = {{-3, 2}, {18, 3}, {-2, 12}, {19, 11}, {2, -2}, {14, -1}};
        uint16_t y1 = sw(sprite_color('Y'));
        for (int k = 0; k < 6; k++) {
            if ((k + sparkle) % 2) continue;
            int cx = dx + S[k][0] * sc, cy = dy + S[k][1] * sc;
            for (int d = -sc; d <= sc; d++) {
                int pts[2][2] = {{cx + d, cy}, {cx, cy + d}};
                for (int q = 0; q < 2; q++)
                    if (pts[q][0] >= 0 && pts[q][0] < bw && pts[q][1] >= 0 && pts[q][1] < bh)
                        buf[pts[q][1] * bw + pts[q][0]] = y1;
            }
        }
    }
#if CONFIG_PS_S3_JC3248W535C || CONFIG_PS_BOARD_CYD_28
    // Compose the sprite into full-width strips on the originating grid.
    const grid_sprite_t sprite = {.pixels = buf, .x = bx, .y = by, .width = bw, .height = bh};
    disp_grid_frame(g, &sprite);
#else
    xSemaphoreTake(s_lock, portMAX_DELAY);
    xSemaphoreTake(s_done, portMAX_DELAY);
#if RAW_DCS
    dcs_window(bx, by, bx + bw - 1, by + bh - 1);
    esp_lcd_panel_io_tx_color(s_io, 0x2C, buf, (size_t)bw * bh * 2);
#else
    esp_lcd_panel_draw_bitmap(s_panel, bx, by, bx + bw, by + bh, buf);
#endif
    xSemaphoreTake(s_done, portMAX_DELAY);   // wait for the DMA before freeing
    xSemaphoreGive(s_done);
    xSemaphoreGive(s_lock);
#endif
    free(buf);
}

/* ------------------------------------------------------------ orientation */

void disp_set_orientation(uint8_t o) {
    if (!s_ready) return;
    o &= 3;
#if CONFIG_PS_S3_JC3248W535C
    (void)o;
#elif CONFIG_PS_TOUCH_UI
    // Fixed at build time so the pixel geometry and touch always agree.
    const uint8_t m = (PS_S3_LANDSCAPE ? 0x60 : 0x00) | BGR_BIT;
    xSemaphoreTake(s_done, portMAX_DELAY);
    tx(0x36, &m, 1);
    xSemaphoreGive(s_done);
#elif LCD_ST7735
    // MADCTL and RAM offsets for a 128x128 window on the 132x162 ST7735S RAM
    static const uint8_t MAD[4] = {0x00, 0x60, 0xC0, 0xA0};
    static const int8_t XO[4] = {2, 1, 2, 3}, YO[4] = {1, 2, 3, 2};
    uint8_t m = MAD[o] | BGR_BIT;
    xSemaphoreTake(s_done, portMAX_DELAY);
    tx(0x36, &m, 1);
    xSemaphoreGive(s_done);
    s_xoff = XO[o]; s_yoff = YO[o];
#else
    static const bool MX[4] = {true, false, false, true}, MY[4] = {false, true, false, true};
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, MX[o], MY[o]);
#if CONFIG_PS_BOARD_TDISPLAY_114
    // 135 px on a 240 px axis: offset is 52 or 53 depending on the column order
    esp_lcd_panel_set_gap(s_panel, CONFIG_PS_LCD_Y_GAP, CONFIG_PS_LCD_X_GAP + (MX[o] ? 1 : 0));
#else
    esp_lcd_panel_set_gap(s_panel, CONFIG_PS_LCD_Y_GAP, CONFIG_PS_LCD_X_GAP);
#endif
#endif
}

/* ------------------------------------------------------------ init */

#if LCD_ST7735
static void st7735_init(void) {
    static const uint8_t frm[] = {0x01, 0x2C, 0x2D}, frm3[] = {0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D};
    static const uint8_t gp[] = {0x02, 0x1c, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2d, 0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10};
    static const uint8_t gn[] = {0x03, 0x1d, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D, 0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10};
    uint8_t v;
    if (CONFIG_PS_LCD_RST >= 0) {
        gpio_set_level(CONFIG_PS_LCD_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(CONFIG_PS_LCD_RST, 1); vTaskDelay(pdMS_TO_TICKS(120));
    }
    tx(0x01, NULL, 0); vTaskDelay(pdMS_TO_TICKS(150));        // SWRESET
    tx(0x11, NULL, 0); vTaskDelay(pdMS_TO_TICKS(255));        // SLPOUT
    tx(0xB1, frm, 3); tx(0xB2, frm, 3); tx(0xB3, frm3, 6);    // frame rate
    v = 0x07; tx(0xB4, &v, 1);                                 // INVCTR
    tx(0xC0, (const uint8_t[]){0xA2, 0x02, 0x84}, 3);          // power
    v = 0xC5; tx(0xC1, &v, 1);
    tx(0xC2, (const uint8_t[]){0x0A, 0x00}, 2);
    tx(0xC3, (const uint8_t[]){0x8A, 0x2A}, 2);
    tx(0xC4, (const uint8_t[]){0x8A, 0xEE}, 2);
    v = 0x0E; tx(0xC5, &v, 1);                                 // VCOM
    tx(INV_CMD, NULL, 0);                                      // inversion
    v = 0x05; tx(0x3A, &v, 1);                                 // 16-bit color
    tx(0xE0, gp, 16); tx(0xE1, gn, 16);                        // gamma
    tx(0x13, NULL, 0); vTaskDelay(pdMS_TO_TICKS(10));          // NORON
    tx(0x29, NULL, 0); vTaskDelay(pdMS_TO_TICKS(100));         // DISPON
}
#endif

#if CONFIG_PS_TOUCH_UI && !CONFIG_PS_S3_JC3248W535C
static void touch_lcd_init(void) {
    if (PANEL_RST >= 0) {
        gpio_set_level(PANEL_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(PANEL_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    tx(0x01, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(150));
#if CONFIG_PS_BOARD_CYD_28
    // ILI9341 power and frame controls.
    tx(0xc0, (const uint8_t[]){0x23}, 1);
    tx(0xc1, (const uint8_t[]){0x10}, 1);
    tx(0xc5, (const uint8_t[]){0x3e, 0x28}, 2);
    tx(0xc7, (const uint8_t[]){0x86}, 1);
    tx(0xb1, (const uint8_t[]){0x00, 0x18}, 2);
    tx(0xb6, (const uint8_t[]){0x08, 0x82, 0x27}, 3);
#endif
    tx(0x11, NULL, 0);
    vTaskDelay(pdMS_TO_TICKS(120));
    tx(0x3a, (const uint8_t[]){0x55}, 1);
    tx(INV_CMD, NULL, 0);
    tx(0x13, NULL, 0);
    tx(0x29, NULL, 0);
}
#endif

int disp_init(uint8_t orientation) {
    s_done = xSemaphoreCreateBinary();
    s_lock = xSemaphoreCreateMutex();
    xSemaphoreGive(s_done);
    if (PANEL_BL >= 0) {
        gpio_config_t bl = {.pin_bit_mask = 1ULL << (PANEL_BL & 63), .mode = GPIO_MODE_OUTPUT};
        gpio_config(&bl);
        gpio_set_level(PANEL_BL, 0);
    }
#if CONFIG_PS_S3_JC3248W535C
#if PS_S3_LANDSCAPE
    s_native_frame = heap_caps_malloc(JC_FRAME_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_native_frame) return -1;
#endif
    const spi_bus_config_t bus = {
        .sclk_io_num = PS_S3_LCD_SCLK,
        .data0_io_num = PS_S3_LCD_D0, .data1_io_num = PS_S3_LCD_D1,
        .data2_io_num = PS_S3_LCD_D2, .data3_io_num = PS_S3_LCD_D3,
        .data4_io_num = -1, .data5_io_num = -1, .data6_io_num = -1, .data7_io_num = -1,
        .max_transfer_sz = W * ROWPX * 2,
    };
    const esp_lcd_panel_io_spi_config_t ioc = {
        .cs_gpio_num = PS_S3_LCD_CS, .dc_gpio_num = -1,
        .spi_mode = 3, .pclk_hz = PS_S3_LCD_HZ, .trans_queue_depth = 2,
        .on_color_trans_done = on_done, .lcd_cmd_bits = 32, .lcd_param_bits = 8,
        .flags.quad_mode = true,
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK ||
        esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &ioc, &s_io) != ESP_OK)
        return -1;
    if (jc_command(0x01, NULL, 0) != ESP_OK) return -1;
    vTaskDelay(pdMS_TO_TICKS(150));
    if (jc_command(0x11, NULL, 0) != ESP_OK) return -1;
    vTaskDelay(pdMS_TO_TICKS(120));
    if (jc_command(0x36, (const uint8_t[]){0x00}, 1) != ESP_OK ||
        jc_command(0x3a, (const uint8_t[]){0x55}, 1) != ESP_OK) return -1;
    for (size_t i = 0; i < sizeof(jc_lcd_init) / sizeof(jc_lcd_init[0]); i++) {
        const esp_err_t err = jc_command(jc_lcd_init[i].command, jc_lcd_init[i].data, jc_lcd_init[i].size);
        if (err != ESP_OK) return -1;
        if (jc_lcd_init[i].delay_ms) vTaskDelay(pdMS_TO_TICKS(jc_lcd_init[i].delay_ms));
    }
    if (jc_command(0x29, NULL, 0) != ESP_OK) return -1;
    s_ready = 1;
#else
    spi_bus_config_t bus = {
        .sclk_io_num = PANEL_SCLK, .mosi_io_num = PANEL_MOSI,
        .miso_io_num = -1, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = W * ROWPX * 2,
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return -1;
    esp_lcd_panel_io_spi_config_t ioc = {
        .dc_gpio_num = PANEL_DC, .cs_gpio_num = PANEL_CS,
        .pclk_hz = PANEL_HZ, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
        .spi_mode = 0, .trans_queue_depth = 4, .on_color_trans_done = on_done,
    };
    if (esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &ioc, &s_io) != ESP_OK) return -1;
#if RAW_DCS
    if (PANEL_RST >= 0) {
        gpio_config_t rst = {.pin_bit_mask = 1ULL << (PANEL_RST & 63), .mode = GPIO_MODE_OUTPUT};
        gpio_config(&rst);
    }
#if CONFIG_PS_TOUCH_UI
    touch_lcd_init();
#else
    st7735_init();
#endif
    s_ready = 1;
#else
    esp_lcd_panel_dev_config_t pc = {
        .reset_gpio_num = PANEL_RST,
#if CONFIG_PS_LCD_BGR
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
#else
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
#endif
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(s_io, &pc, &s_panel) != ESP_OK) return -1;
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
#if CONFIG_PS_LCD_INVERT
    esp_lcd_panel_invert_color(s_panel, true);
#endif
    esp_lcd_panel_disp_on_off(s_panel, true);
    s_ready = 1;
#endif
#endif
    disp_set_orientation(orientation);
    if (PANEL_BL >= 0) gpio_set_level(PANEL_BL, 1);
    return 0;
}
#endif
