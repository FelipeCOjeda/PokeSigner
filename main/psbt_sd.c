#include "psbt_sd.h"
#if CONFIG_PS_BOARD_S3_TOUCH
#include "board_config.h"
#include "ble.h"
#include "driver/spi_master.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include <stdio.h>
#include <string.h>

#define PS_SD_ROOT "/psbtsd"

int psbt_sd_inspect(void) {
    const spi_bus_config_t bus = {
        .mosi_io_num = PS_S3_SD_MOSI,
        .miso_io_num = PS_S3_SD_MISO,
        .sclk_io_num = PS_S3_SD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };
    if (spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return -1;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI3_HOST;
    slot.gpio_cs = PS_S3_SD_CS;
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false,
        .max_files = 1,
    };
    sdmmc_card_t *card = NULL;
    int result = -1;
    if (esp_vfs_fat_sdspi_mount(PS_SD_ROOT, &host, &slot, &config, &card) == ESP_OK) {
        FILE *input = fopen(PS_SD_ROOT "/unsigned.psbt", "rb");
        if (input) {
            unsigned char header[5];
            if (fseek(input, 0, SEEK_END) == 0) {
                const long length = ftell(input);
                if (length >= 6 && length <= PROTO_MAX_PAYLOAD &&
                    fseek(input, 0, SEEK_SET) == 0 &&
                    fread(header, 1, sizeof(header), input) == sizeof(header) &&
                    memcmp(header, "psbt\xff", sizeof(header)) == 0) {
                    result = 0;
                }
            }
            fclose(input);
        }
        esp_vfs_fat_sdcard_unmount(PS_SD_ROOT, card);
    }
    spi_bus_free(SPI3_HOST);
    return result;
}
#endif
