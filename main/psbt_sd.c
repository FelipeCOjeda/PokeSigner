#include "psbt_sd.h"
#if CONFIG_PS_BOARD_S3_TOUCH
#include "board_config.h"
#include "ble.h"
#include "bs_encode.h"
#include "driver/spi_master.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#if CONFIG_PS_S3_JC3248W535C
#include "driver/sdmmc_host.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

#define PS_SD_ROOT "/psbtsd"

#define PS_SD_INPUT PS_SD_ROOT "/unsigned.psbt"
#define PS_SD_TEXT PS_SD_ROOT "/unsigned.txt"
#define PS_SD_TEXT_CAP (((PROTO_MAX_PAYLOAD + 2) / 3) * 4 + 1024)
#define PS_SD_OUTPUT PS_SD_ROOT "/signed.psbt"
#define PS_SD_TEMP PS_SD_ROOT "/signed.tmp"

static sdmmc_card_t *mount_card(void) {
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false,
        .max_files = 1,
    };
    sdmmc_card_t *card = NULL;
#if CONFIG_PS_S3_JC3248W535C
    const sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    const sdmmc_slot_config_t slot = {
        .clk = PS_S3_SD_CLK, .cmd = PS_S3_SD_CMD, .d0 = PS_S3_SD_D0,
        .d1 = -1, .d2 = -1, .d3 = -1, .d4 = -1, .d5 = -1, .d6 = -1, .d7 = -1,
        .cd = SDMMC_SLOT_NO_CD, .wp = SDMMC_SLOT_NO_WP, .width = 1,
        .flags = SDMMC_SLOT_FLAG_INTERNAL_PULLUP,
    };
    const esp_err_t mounted = esp_vfs_fat_sdmmc_mount(PS_SD_ROOT, &host, &slot, &config, &card);
#else
    const spi_bus_config_t bus = {
        .mosi_io_num = PS_S3_SD_MOSI,
        .miso_io_num = PS_S3_SD_MISO,
        .sclk_io_num = PS_S3_SD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    if (spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return NULL;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI3_HOST;
    slot.gpio_cs = PS_S3_SD_CS;
    const esp_err_t mounted = esp_vfs_fat_sdspi_mount(PS_SD_ROOT, &host, &slot, &config, &card);
#endif
    if (mounted == ESP_OK) return card;
#if !CONFIG_PS_S3_JC3248W535C
    spi_bus_free(SPI3_HOST);
#endif
    return NULL;
}

static void unmount_card(sdmmc_card_t *card) {
    esp_vfs_fat_sdcard_unmount(PS_SD_ROOT, card);
#if !CONFIG_PS_S3_JC3248W535C
    spi_bus_free(SPI3_HOST);
#endif
}

const char *psbt_sd_read(uint8_t **out, size_t *length) {
    *out = NULL;
    *length = 0;
    sdmmc_card_t *card = mount_card();
    if (!card) return "Cartao indisponivel.";
    FILE *in = fopen(PS_SD_INPUT, "rb");
    if (!in && errno == ENOENT) in = fopen(PS_SD_TEXT, "rb");
    const char *err = "Falta unsigned.psbt ou unsigned.txt.";
    if (in) {
        const long size = fseek(in, 0, SEEK_END) == 0 ? ftell(in) : -1;
        err = "Tamanho de PSBT invalido.";
        if (size >= 6 && size <= PS_SD_TEXT_CAP && fseek(in, 0, SEEK_SET) == 0) {
            uint8_t *buf = malloc((size_t)size);
            err = "Memoria insuficiente.";
            if (buf) {
                if (fread(buf, 1, (size_t)size, in) != (size_t)size || fgetc(in) != EOF || ferror(in)) {
                    err = "Falha ao ler arquivo PSBT.";
                } else {
                    int binary_size = (int)size;
                    if (memcmp(buf, "psbt\xff", 5) != 0) {
                        const size_t bom = size >= 3 && !memcmp(buf, "\xef\xbb\xbf", 3) ? 3 : 0;
                        binary_size = bs_base64_decode((const char *)buf + bom, (size_t)size - bom,
                                                       buf, (size_t)size);
                    }
                    if (binary_size < 6 || binary_size > PROTO_MAX_PAYLOAD ||
                        memcmp(buf, "psbt\xff", 5) != 0) {
                        err = "PSBT binaria ou Base64 invalida.";
                    } else {
                        *out = buf;
                        *length = (size_t)binary_size;
                        err = NULL;
                    }
                }
                if (err) free(buf);
            }
        }
        fclose(in);
    }
    unmount_card(card);
    return err;
}

const char *psbt_sd_write(const uint8_t *data, size_t size) {
    sdmmc_card_t *card = mount_card();
    if (!card) return "Cartao indisponivel.";
    const char *err;
    struct stat st;
    if (stat(PS_SD_OUTPUT, &st) == 0) {
        err = "signed.psbt ja existe.";
    } else if (errno != ENOENT) {
        err = "Falha ao acessar o cartao.";
    } else {
        const int fd = open(PS_SD_TEMP, O_WRONLY | O_CREAT | O_EXCL, 0600);
        err = "Falha ao criar signed.tmp.";
        if (fd >= 0) {
            FILE *out = fdopen(fd, "wb");
            err = "Falha ao salvar signed.psbt.";
            if (out) {
                const bool ok = fwrite(data, 1, size, out) == size && fflush(out) == 0 && fsync(fd) == 0;
                const int closed = fclose(out);
                if (ok && closed == 0 && rename(PS_SD_TEMP, PS_SD_OUTPUT) == 0) err = NULL;
            } else {
                close(fd);
            }
            if (err) unlink(PS_SD_TEMP);
        }
    }
    unmount_card(card);
    return err;
}
#endif
