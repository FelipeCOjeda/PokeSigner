// PokeSigner — BLE PSBT signer for ESP32-C6 / ESP32-C3 / ESP32 boards with a screen.
// Seed setup and confirmations happen on the device (USB serial + BOOT button);
// the phone only sends PSBTs and receives signatures over an authenticated
// BLE link.
#include <stdio.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_system.h"
#include "esp_random.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "bootloader_random.h"
#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "soc/usb_serial_jtag_struct.h"
#define CON_USB 1
#else
// boards with a USB-UART bridge chip (e.g. ESP32 T-Display, CH9102): console on UART0
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#define CON_USB 0
#endif

#include "bs_signer.h"
#include "bs_bip39.h"
#include "bs_encode.h"
#include "bs_crypto.h"
#include "ble.h"
#include "ui.h"
#include "display.h"
#include "board.h"
#include "psbt_sd.h"

#define APPROVE_HOLD_MS 2000
#define CONFIRM_TIMEOUT_MS 120000
#if CONFIG_PS_BOARD_CYD_28
#define NVS_NS "ps_cyd_touch"
#elif CONFIG_PS_TOUCH_UI
#define NVS_NS "ps_s3_touch"
#else
#define NVS_NS "pokesigner"
#endif

void bs_platform_random(uint8_t *buf, size_t len) { esp_fill_random(buf, len); }

/* ------------------------------------------------------------ serial I/O */

static void console_init(void) {
    // The host must not be able to reset (or reboot into download mode) a
    // running signer by toggling DTR/RTS. Firmware updates use BOOT+RESET.
#if CON_USB
#if CONFIG_IDF_TARGET_ESP32C6
    USB_SERIAL_JTAG.chip_rst.usb_uart_chip_rst_dis = 1;   // (the C3 has no such switch)
#endif
    usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    cfg.rx_buffer_size = 1024;
    cfg.tx_buffer_size = 1024;
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&cfg));
    usb_serial_jtag_vfs_use_driver();   // stdout goes through the driver
#else
    // (a USB-UART bridge resets the chip on DTR/RTS; the web console keeps them low)
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0, 1024, 1024, 0, NULL, 0));
    uart_vfs_dev_use_driver(UART_NUM_0);
#endif
    setvbuf(stdout, NULL, _IONBF, 0);
}

// Reads one byte straight from the driver. Returns -1 on timeout.
static int con_getc(int timeout_ms) {
    uint8_t c;
    TickType_t t = timeout_ms < 0 ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
#if CON_USB
    return usb_serial_jtag_read_bytes(&c, 1, t) == 1 ? c : -1;
#else
    return uart_read_bytes(UART_NUM_0, &c, 1, t) == 1 ? c : -1;
#endif
}

#define RL_MASK  1   // echo '*'
#define RL_EMPTY 2   // accept an empty line
// Reads a line. timeout_ms applies only while nothing was typed yet
// (returns -1 then); -1 = wait forever.
static int read_line_t(char *buf, size_t cap, int flags, int timeout_ms) {
    int masked = flags & RL_MASK;
    size_t n = 0;
    for (;;) {
        int c = con_getc(n == 0 ? timeout_ms : -1);
        if (c < 0) { buf[0] = 0; return -1; }
        if (c == '\r' || c == '\n') {
            if (n == 0 && !(flags & RL_EMPTY)) continue;
            break;
        }
        if ((c == 8 || c == 127) && n) { n--; printf("\b \b"); continue; }
        if (c < 32 || c > 126 || n + 1 >= cap) continue;
        buf[n++] = (char)c;
        putchar(masked ? '*' : c);
    }
    buf[n] = 0;
    putchar('\n');
    return (int)n;
}

static size_t read_line(char *buf, size_t cap, int flags) {
    int n = read_line_t(buf, cap, flags, -1);
    return n < 0 ? 0 : (size_t)n;
}

/* ------------------------------------------------------------ storage */

typedef struct { uint8_t ent[32]; size_t ent_len; char pass[257]; } seed_store_t;

static int setup_seed(seed_store_t *s);
static int setup_seed_device(seed_store_t *s);

static int seed_load(seed_store_t *s) {
    nvs_handle_t h;
    const esp_err_t opened = nvs_open(NVS_NS, NVS_READONLY, &h);
#if CONFIG_PS_TOUCH_UI
    if (opened != ESP_OK) return opened == ESP_ERR_NVS_NOT_FOUND ? -1 : -2;
    uint8_t record[sizeof(s->ent) + sizeof(s->pass) + 1];
    size_t len = sizeof(record);
    const esp_err_t e = nvs_get_blob(h, "backup", record, &len);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND) { bs_wipe(record, sizeof(record)); return -1; }
    const size_t old_size = sizeof(record) - 1;
    if (e != ESP_OK || (len != old_size && len != sizeof(record)) ||
        !memchr(record + sizeof(s->ent), 0, sizeof(s->pass))) {
        bs_wipe(record, sizeof(record));
        return -2;
    }
    const size_t entropy_size = len == old_size ? sizeof(s->ent) : record[old_size];
    if (entropy_size < 16 || entropy_size > sizeof(s->ent) || entropy_size % 4 != 0) {
        bs_wipe(record, sizeof(record));
        return -2;
    }
    memcpy(s->ent, record, entropy_size);
    memcpy(s->pass, record + sizeof(s->ent), sizeof(s->pass));
    s->ent_len = entropy_size;
    bs_wipe(record, sizeof(record));
    return 0;
#else
    if (opened != ESP_OK) return -1;
    size_t l = sizeof(s->ent), pl = sizeof(s->pass);
    esp_err_t e1 = nvs_get_blob(h, "ent", s->ent, &l);
    esp_err_t e2 = nvs_get_str(h, "pass", s->pass, &pl);
    nvs_close(h);
    if (e1 != ESP_OK || (l != 16 && l != 20 && l != 24 && l != 28 && l != 32)) return -1;
    if (e2 != ESP_OK) s->pass[0] = 0;
    s->ent_len = l;
    return 0;
#endif
}

static int seed_save(const seed_store_t *s) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
#if CONFIG_PS_TOUCH_UI
    uint8_t record[sizeof(s->ent) + sizeof(s->pass) + 1] = {0};
    if (s->ent_len < 16 || s->ent_len > sizeof(s->ent) || s->ent_len % 4 != 0) {
        nvs_close(h);
        return -1;
    }
    const size_t old_size = sizeof(record) - 1;
    memcpy(record, s->ent, s->ent_len);
    memcpy(record + sizeof(s->ent), s->pass, strlen(s->pass));
    record[old_size] = (uint8_t)s->ent_len;
    const size_t stored_size = s->ent_len == sizeof(s->ent) ? old_size : sizeof(record);
    esp_err_t e = nvs_set_blob(h, "backup", record, stored_size);
    bs_wipe(record, sizeof(record));
#else
    esp_err_t e = nvs_set_blob(h, "ent", s->ent, s->ent_len);
    if (e == ESP_OK) e = nvs_set_str(h, "pass", s->pass);
#endif
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

static uint8_t orient_load(void) {
    nvs_handle_t h; uint8_t o = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "orient", &o); nvs_close(h); }
    return o & 3;
}

static void orient_save(uint8_t o) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "orient", o); nvs_commit(h); nvs_close(h); }
}

static int ble_load(void) {
    nvs_handle_t h;
    uint8_t v = 1;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) { nvs_get_u8(h, "ble", &v); nvs_close(h); }
    return v != 0;
}
static void ble_save(int on) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) { nvs_set_u8(h, "ble", on ? 1 : 0); nvs_commit(h); nvs_close(h); }
}

static int8_t txp_load(void) {
    nvs_handle_t h; int8_t v = -1;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) { nvs_get_i8(h, "txp", &v); nvs_close(h); }
    return v;
}

static void txp_save(int8_t v) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) { nvs_set_i8(h, "txp", v); nvs_commit(h); nvs_close(h); }
}

static void seed_erase(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) { nvs_erase_all(h); nvs_commit(h); nvs_close(h); }
}

/* ------------------------------------------------------------ wallets and PIN */

#define PIN_LEN         6
#define PIN_MAX_TRIES   5
#define MAX_WALLETS     4

static int s_current_wallet = -1;

typedef struct {
    uint8_t ent[32];
    uint32_t ent_len;
    char pass[257];
    uint8_t pin_salt[16];
    uint8_t pin_hash[32];
} wallet_blob_t;

static void wallet_key(int idx, char *out, size_t cap) {
    snprintf(out, cap, "wallet_%d", idx);
}

static int wallet_count(void) {
    nvs_handle_t h;
    uint8_t n = 0;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "wallet_count", &n);
        // A wallet blob written successfully must remain discoverable even
        // if power was lost before the separate count was committed.
        for (int i = 0; i < MAX_WALLETS; i++) {
            char key[16];
            wallet_key(i, key, sizeof(key));
            size_t len = 0;
            if (nvs_get_blob(h, key, NULL, &len) == ESP_OK && i + 1 > n)
                n = (uint8_t)(i + 1);
        }
        nvs_close(h);
    }
    return n > MAX_WALLETS ? MAX_WALLETS : (int)n;
}

static void wallet_count_set(int n) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "wallet_count", (uint8_t)(n > MAX_WALLETS ? MAX_WALLETS : n));
        nvs_commit(h);
        nvs_close(h);
    }
}

static int wallet_load_blob(int idx, wallet_blob_t *w) {
    if (idx < 0 || idx >= MAX_WALLETS) return -1;
    char key[16];
    wallet_key(idx, key, sizeof(key));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = sizeof(*w);
    esp_err_t e = nvs_get_blob(h, key, w, &len);
    nvs_close(h);
    if (e == ESP_ERR_NVS_NOT_FOUND) return -1;
    if (e != ESP_OK || len != sizeof(*w)) {
        bs_wipe(w, sizeof(*w));
        return -2;
    }
    if (w->ent_len < 16 || w->ent_len > sizeof(w->ent) || w->ent_len % 4 ||
        !memchr(w->pass, 0, sizeof(w->pass))) {
        bs_wipe(w, sizeof(*w));
        return -2;
    }
    return 0;
}

static int wallet_save_blob(int idx, const wallet_blob_t *w) {
    if (idx < 0 || idx >= MAX_WALLETS) return -1;
    char key[16];
    wallet_key(idx, key, sizeof(key));
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
    esp_err_t e = nvs_set_blob(h, key, w, sizeof(*w));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

static int wallet_find_free(void) {
    for (int i = 0; i < MAX_WALLETS; i++) {
        wallet_blob_t w;
        int r = wallet_load_blob(i, &w);
        bs_wipe(&w, sizeof(w));
        if (r == -1) return i;
        if (r == -2) return -2;
    }
    return -1;
}

static void pin_hash(const char *pin, uint8_t salt[16], uint8_t hash[32]) {
    uint8_t mix[16 + PIN_LEN];
    esp_fill_random(salt, 16);
    memcpy(mix, salt, 16);
    memcpy(mix + 16, pin, PIN_LEN);
    bs_sha256(mix, sizeof(mix), hash);
    bs_wipe(mix, sizeof(mix));
}

static int pin_matches(const wallet_blob_t *w, const char *pin) {
    uint8_t mix[16 + PIN_LEN], hash[32];
    memcpy(mix, w->pin_salt, sizeof(w->pin_salt));
    memcpy(mix + sizeof(w->pin_salt), pin, PIN_LEN);
    bs_sha256(mix, sizeof(mix), hash);
    int ok = memcmp(hash, w->pin_hash, sizeof(hash)) == 0;
    bs_wipe(mix, sizeof(mix));
    bs_wipe(hash, sizeof(hash));
    return ok;
}

static int pin_entry(const char *title, const char *info, char out[PIN_LEN + 1]) {
    char buf[PIN_LEN + 1] = {0};
    int n = 0;
    if (ui_has_display()) {
#if CONFIG_PS_TOUCH_UI
        for (;;) {
            uint32_t enabled = 0;
            if (n < PIN_LEN) {
                for (int d = 0; d < 10; d++) enabled |= UINT32_C(1) << (d ? d - 1 : 10);
            }
            if (n) enabled |= UINT32_C(1) << 9;
            if (n == PIN_LEN) enabled |= UINT32_C(1) << 11;
            const int key = ui_pick_keyboard(title, buf, true, enabled);
            if (key < 0) { bs_wipe(buf, sizeof(buf)); return -1; }
            if (key == 11 && n == PIN_LEN) break;
            if (key == 9) {
                if (n) buf[--n] = 0;
            } else if (n < PIN_LEN && key >= 0 && (key < 9 || key == 10)) {
                buf[n++] = (char)(key == 10 ? '0' : '1' + key);
                buf[n] = 0;
            }
        }
#else
        static const char *const KEYS[] = {"0","1","2","3","4","5","6","7","8","9","<","OK"};
        for (;;) {
            char line[GW];
            const size_t tail = TW - 4;
            snprintf(line, sizeof(line), "%s%s", n > tail ? ".." : "",
                     n > tail ? buf + n - tail : buf);
            const int key = ui_pick(title, line, KEYS, 12, 0);
            if (key < 0) { bs_wipe(buf, sizeof(buf)); return -1; }
            if (key == 11 && n == PIN_LEN) break;
            if (key == 10) {
                if (n) buf[--n] = 0;
            } else if (n < PIN_LEN) {
                buf[n++] = KEYS[key][0];
                buf[n] = 0;
            }
        }
#endif
    } else {
        for (;;) {
            if (info && info[0]) printf("%s\n", info);
            printf("%s (%d digitos): ", title, PIN_LEN);
            if (read_line(buf, sizeof(buf), RL_MASK) == PIN_LEN) break;
            printf("Use exatamente %d digitos.\n", PIN_LEN);
        }
    }
    memcpy(out, buf, PIN_LEN + 1);
    bs_wipe(buf, sizeof(buf));
    return 0;
}

static bool pin_in_use(const char *pin, int except_wallet) {
    for (int i = 0; i < MAX_WALLETS; i++) {
        if (i == except_wallet) continue;
        wallet_blob_t w;
        const int result = wallet_load_blob(i, &w);
        const bool matches = result == 0 && pin_matches(&w, pin);
        bs_wipe(&w, sizeof(w));
        if (matches) return true;
    }
    return false;
}

static int pin_choose_new(char out[PIN_LEN + 1], int except_wallet) {
    char a[PIN_LEN + 1] = {0}, b[PIN_LEN + 1] = {0};
    for (;;) {
        ui_msg("CRIE UM PIN", "Digite 6 digitos.", NULL, C_WHITE);
        if (pin_entry("NOVO PIN", NULL, a) != 0) { bs_wipe(a, sizeof(a)); return -1; }
        ui_msg("CONFIRME O PIN", "Repita os 6 digitos.", NULL, C_WHITE);
        if (pin_entry("REPITA O PIN", NULL, b) != 0) {
            bs_wipe(a, sizeof(a)); bs_wipe(b, sizeof(b)); return -1;
        }
        if (memcmp(a, b, PIN_LEN) == 0) {
            if (pin_in_use(a, except_wallet)) {
                ui_msg("PIN JA USADO", "Escolha outro PIN.", NULL, C_RED);
                bs_wipe(a, sizeof(a)); bs_wipe(b, sizeof(b));
                vTaskDelay(pdMS_TO_TICKS(1400));
                continue;
            }
            memcpy(out, a, PIN_LEN + 1);
            bs_wipe(a, sizeof(a)); bs_wipe(b, sizeof(b));
            return 0;
        }
        ui_msg("NAO CONFERE", "Tente novamente.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1200));
        bs_wipe(a, sizeof(a)); bs_wipe(b, sizeof(b));
    }
}

static int wallet_save_seed(int idx, const seed_store_t *s, const char *pin) {
    if (idx < 0 || idx >= MAX_WALLETS || !s || !pin) return -1;
    if (s->ent_len < 16 || s->ent_len > sizeof(s->ent) || s->ent_len % 4 != 0) return -1;
    wallet_blob_t w;
    memset(&w, 0, sizeof(w));
    memcpy(w.ent, s->ent, s->ent_len);
    w.ent_len = (uint32_t)s->ent_len;
    memcpy(w.pass, s->pass, sizeof(w.pass));
    pin_hash(pin, w.pin_salt, w.pin_hash);
    int r = wallet_save_blob(idx, &w);
    bs_wipe(&w, sizeof(w));
    if (r == 0 && idx + 1 > wallet_count()) wallet_count_set(idx + 1);
    return r;
}

static void seed_from_wallet(seed_store_t *s, const wallet_blob_t *w) {
    memset(s, 0, sizeof(*s));
    s->ent_len = w->ent_len;
    memcpy(s->ent, w->ent, w->ent_len);
    memcpy(s->pass, w->pass, sizeof(s->pass));
}

static int derive_wallet_keys(const seed_store_t *s) {
    char mnemonic[400];
    uint8_t seed[64];
    int result = BS_ERR_CRYPTO;
    if (bs_bip39_from_entropy(s->ent, s->ent_len, mnemonic, sizeof(mnemonic)) == 0) {
        bs_bip39_seed(mnemonic, s->pass, seed);
        result = bs_signer_init(seed);
    }
    bs_wipe(mnemonic, sizeof(mnemonic));
    bs_wipe(seed, sizeof(seed));
    return result;
}

// Only called during enrollment, before any BLE or signing worker starts.
// Reject both a repeated root and the rare fingerprint collision so a PIN
// selects an unambiguous wallet in the companion app.
static int wallet_identity_conflict(const seed_store_t *candidate) {
    if (derive_wallet_keys(candidate) != BS_OK) { bs_signer_wipe(); return -1; }
    const uint32_t fingerprint = bs_signer_fingerprint();
    char descriptor[256];
    int result = bs_signer_account_watch(0, 0, 0, 2, descriptor, sizeof(descriptor));
    bs_signer_wipe();
    if (result != BS_OK) return -1;
    for (int i = 0; i < MAX_WALLETS; i++) {
        wallet_blob_t blob;
        const int loaded = wallet_load_blob(i, &blob);
        if (loaded != 0) {
            bs_wipe(&blob, sizeof(blob));
            if (loaded == -2) return -1;
            continue;
        }
        seed_store_t previous;
        seed_from_wallet(&previous, &blob);
        bs_wipe(&blob, sizeof(blob));
        result = derive_wallet_keys(&previous);
        bs_wipe(&previous, sizeof(previous));
        if (result != BS_OK) { bs_signer_wipe(); return -1; }
        if (bs_signer_fingerprint() == fingerprint) {
            char other[256];
            result = bs_signer_account_watch(0, 0, 0, 2, other, sizeof(other));
            bs_signer_wipe();
            if (result != BS_OK) return -1;
            return strcmp(descriptor, other) == 0 ? 1 : 2;
        }
        bs_signer_wipe();
    }
    return 0;
}

static int unlock_wallet(seed_store_t *s) {
    char entered[PIN_LEN + 1] = {0};
    const int count = wallet_count();
    if (count == 0) {
        ui_msg("CRIE UM PIN", "Este PIN abre a", "primeira carteira.", C_WHITE);
        if (pin_choose_new(entered, -1) != 0) return -1;
        seed_store_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        if (seed_load(&tmp) == 0) {
            // carteira criada por versao anterior do firmware
        } else if (ui_has_display()) {
            puts("Configure a carteira na tela touch.");
            if (setup_seed_device(&tmp) != 0) { bs_wipe(&tmp, sizeof(tmp)); bs_wipe(entered, sizeof(entered)); return -1; }
        } else {
            if (setup_seed(&tmp) != 0) { bs_wipe(&tmp, sizeof(tmp)); bs_wipe(entered, sizeof(entered)); return -1; }
        }
        if (wallet_save_seed(0, &tmp, entered) != 0) {
            ui_msg("ERRO", "Falha ao gravar.", NULL, C_RED);
            vTaskDelay(pdMS_TO_TICKS(1600));
            bs_wipe(&tmp, sizeof(tmp));
            bs_wipe(entered, sizeof(entered));
            return -1;
        }
        s_current_wallet = 0;
        memcpy(s, &tmp, sizeof(tmp));
        bs_wipe(&tmp, sizeof(tmp));
        bs_wipe(entered, sizeof(entered));
        return 0;
    }
    for (int tries = 0; tries < PIN_MAX_TRIES; tries++) {
        ui_msg("DIGITE O PIN", "Acesso a carteira.", NULL, C_WHITE);
        if (pin_entry("PIN", NULL, entered) != 0) { bs_wipe(entered, sizeof(entered)); return -1; }
        int matches[MAX_WALLETS], found = 0;
        for (int i = 0; i < MAX_WALLETS; i++) {
            wallet_blob_t w;
            if (wallet_load_blob(i, &w) == 0 && pin_matches(&w, entered)) matches[found++] = i;
            bs_wipe(&w, sizeof(w));
        }
        if (found > 0) {
            int chosen = 0;
            if (found > 1) {
                char labels[MAX_WALLETS][20];
                const char *options[MAX_WALLETS];
                for (int i = 0; i < found; i++) {
                    snprintf(labels[i], sizeof(labels[i]), "CARTEIRA %d", matches[i] + 1);
                    options[i] = labels[i];
                }
                chosen = ui_pick("PIN REPETIDO", "Escolha a carteira.", options, found, found - 1);
            }
            if (chosen >= 0 && chosen < found) {
                wallet_blob_t w;
                const int selected = matches[chosen];
                if (wallet_load_blob(selected, &w) == 0 && pin_matches(&w, entered)) {
                    seed_from_wallet(s, &w);
                    s_current_wallet = selected;
                    bs_wipe(&w, sizeof(w));
                    bs_wipe(entered, sizeof(entered));
                    return 0;
                }
                bs_wipe(&w, sizeof(w));
            }
        }
        ui_msg("PIN ERRADO", "Tente novamente.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(900));
        bs_wipe(entered, sizeof(entered));
    }
    ui_msg("BLOQUEADO", "Muitas tentativas.", NULL, C_RED);
    vTaskDelay(pdMS_TO_TICKS(2000));
    return -1;
}

static void change_pin(void) {
    if (s_current_wallet < 0) return;
    wallet_blob_t w;
    if (wallet_load_blob(s_current_wallet, &w) != 0) {
        ui_msg("SEM PIN", "Carteira ilegivel.", NULL, C_YELLOW);
        vTaskDelay(pdMS_TO_TICKS(1400));
        return;
    }
    char current[PIN_LEN + 1] = {0};
    char next[PIN_LEN + 1] = {0};
    ui_msg("PIN ATUAL", "Digite o PIN atual.", NULL, C_WHITE);
    if (pin_entry("PIN ATUAL", NULL, current) != 0 || !pin_matches(&w, current)) {
        ui_msg("PIN ERRADO", "PIN nao alterado.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1400));
        bs_wipe(current, sizeof(current));
        bs_wipe(&w, sizeof(w));
        return;
    }
    if (pin_choose_new(next, s_current_wallet) != 0) {
        bs_wipe(current, sizeof(current));
        bs_wipe(&w, sizeof(w));
        return;
    }
    pin_hash(next, w.pin_salt, w.pin_hash);
    if (wallet_save_blob(s_current_wallet, &w) != 0) {
        ui_msg("ERRO", "Falha ao gravar.", NULL, C_RED);
    } else {
        ui_msg("PIN ATUALIZADO", "Guarde bem.", NULL, C_GREEN);
    }
    bs_wipe(current, sizeof(current));
    bs_wipe(next, sizeof(next));
    bs_wipe(&w, sizeof(w));
    vTaskDelay(pdMS_TO_TICKS(1400));
}

static bool request_new_wallet(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(h, "new_wallet", 1);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

static bool take_new_wallet_request(void) {
    nvs_handle_t h;
    uint8_t pending = 0;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_get_u8(h, "new_wallet", &pending);
    if (err == ESP_OK && pending) {
        err = nvs_erase_key(h, "new_wallet");
        if (err == ESP_OK) err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK && pending;
}

// Runs before the BLE stack and the transaction worker are initialized.
// After enrollment, the main boot path derives and exports this wallet's keys.
static int create_wallet_before_ble(seed_store_t *active) {
    if (wallet_count() >= MAX_WALLETS) {
        ui_msg("LIMITE", "Maximo de carteiras.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1400));
        return -1;
    }
    int idx = wallet_find_free();
    if (idx < 0) {
        ui_msg("ERRO", "Sem espaco no", "armazenamento.", C_RED);
        vTaskDelay(pdMS_TO_TICKS(1400));
        return -1;
    }
    char pin[PIN_LEN + 1] = {0};
    ui_msg("NOVA CARTEIRA", "Defina um PIN para", "esta carteira.", C_WHITE);
    if (pin_choose_new(pin, -1) != 0) return -1;
    seed_store_t s;
    memset(&s, 0, sizeof(s));
    if (ui_has_display()) {
        puts("Configure a carteira na tela touch.");
        if (setup_seed_device(&s) != 0) { bs_wipe(&s, sizeof(s)); bs_wipe(pin, sizeof(pin)); return -1; }
    } else {
        if (setup_seed(&s) != 0) { bs_wipe(&s, sizeof(s)); bs_wipe(pin, sizeof(pin)); return -1; }
    }
    ui_msg("VALIDANDO CARTEIRA", "Conferindo identidade.", NULL, C_WHITE);
    const int conflict = wallet_identity_conflict(&s);
    if (conflict != 0) {
        if (conflict == 1)
            ui_msg("CARTEIRA JA EXISTE", "Use o PIN anterior.", NULL, C_RED);
        else if (conflict == 2)
            ui_msg("FINGERPRINT REPETIDO", "Escolha outra carteira.", NULL, C_RED);
        else ui_msg("ERRO", "Falha ao validar.", NULL, C_RED);
        bs_wipe(&s, sizeof(s));
        bs_wipe(pin, sizeof(pin));
        vTaskDelay(pdMS_TO_TICKS(2200));
        return -1;
    }
    const int saved = wallet_save_seed(idx, &s, pin);
    if (saved != 0) {
        ui_msg("ERRO", "Falha ao gravar.", NULL, C_RED);
    } else {
        s_current_wallet = idx;
        memcpy(active, &s, sizeof(s));
        ui_msg("NOVA CARTEIRA ATIVA", "Chaves desta carteira.", NULL, C_GREEN);
    }
    bs_wipe(&s, sizeof(s));
    bs_wipe(pin, sizeof(pin));
    vTaskDelay(pdMS_TO_TICKS(1600));
    return saved;
}

static void add_wallet(void) {
    if (wallet_find_free() < 0) {
        ui_msg("LIMITE", "Sem espaco livre.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1400));
        return;
    }
    if (!request_new_wallet()) {
        ui_msg("ERRO", "Falha ao iniciar.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1400));
        return;
    }
    ui_msg("NOVA CARTEIRA", "Reiniciando para", "criar com BLE off.", C_GREEN);
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
}

/* ------------------------------------------------------------ seed setup */

// SHA-256(hardware RNG pool || extra || time). Same recipe as the PokeWallet dice
// option: the extra input (dice) can only add entropy, never remove it.
static void mix_entropy(uint8_t out[32], const uint8_t *extra, size_t n) {
    // True RNG needs an entropy source: enable the SAR ADC noise source while
    // the radio is still off, then whiten with SHA-256 over plenty of samples.
    uint8_t pool[256];
    bootloader_random_enable();
    esp_fill_random(pool, sizeof(pool));
    bootloader_random_disable();
    int64_t t = esp_timer_get_time();
    bs_sha256_ctx ctx;
    bs_sha256_init(&ctx);
    bs_sha256_update(&ctx, pool, sizeof(pool));
    if (n) bs_sha256_update(&ctx, extra, n);
    bs_sha256_update(&ctx, &t, sizeof(t));
    bs_sha256_final(&ctx, out);
    bs_wipe(pool, sizeof(pool)); bs_wipe(&ctx, sizeof(ctx));
}

static void gen_entropy(uint8_t out[32]) {   // serial-only boards (no screen)
    uint8_t pool[256];
    bootloader_random_enable();
    esp_fill_random(pool, sizeof(pool));
    bootloader_random_disable();
    printf("Digite caracteres aleatorios para misturar entropia extra (ou ENTER para pular):\n> ");
    char extra[128] = {0};
    int c; size_t n = 0;
    while ((c = con_getc(-1)) != '\r' && c != '\n') {
        if (n < sizeof(extra) - 1) { extra[n++] = (char)c; putchar('*'); }
    }
    putchar('\n');
    int64_t t = esp_timer_get_time();
    bs_sha256_ctx ctx;
    bs_sha256_init(&ctx);
    bs_sha256_update(&ctx, pool, sizeof(pool));
    bs_sha256_update(&ctx, extra, n);
    bs_sha256_update(&ctx, &t, sizeof(t));
    bs_sha256_final(&ctx, out);
    bs_wipe(pool, sizeof(pool)); bs_wipe(extra, sizeof(extra));
}

static int setup_seed(seed_store_t *s) {
    char line[400], mn[400];
    for (;;) {
        printf("\n===== PokeSigner: configuracao inicial =====\n"
               "[g] gerar nova seed (24 palavras)\n"
               "[i] importar seed existente\n> ");
        if (read_line_t(line, sizeof(line), RL_EMPTY, 5000) < 0) continue;  // reprint menu every 5 s
        if (line[0] == 'g') {
            gen_entropy(s->ent); s->ent_len = 32;
            bs_bip39_from_entropy(s->ent, 32, mn, sizeof(mn));
            char tmp[400];
            int on_serial = !ui_has_display();
#if CONFIG_PS_SEED_SERIAL_ECHO
            on_serial = 1;
#endif
            if (on_serial) {
                printf("\nANOTE EM PAPEL, NA ORDEM. Nao fotografe.\n\n");
                strcpy(tmp, mn);
                int i = 1;
                for (char *w = strtok(tmp, " "); w; w = strtok(NULL, " "), i++)
                    printf("%2d. %-10s%s", i, w, i % 4 == 0 ? "\n" : "  ");
                bs_wipe(tmp, sizeof(tmp));
            }
            if (ui_has_display()) {
                printf("\nAs palavras estao NA TELA do dispositivo. Anote e avance com o botao BOOT.\n");
                ui_seed_words(mn);
            } else {
                printf("\nDepois de anotar, pressione ENTER.");
                read_line(line, sizeof(line), RL_EMPTY);
            }
            printf("\033[2J\033[H");  // clear terminal
            // verify two random words
            int ok = 1;
            for (int k = 0; k < 2 && ok; k++) {
                int idx = esp_random() % 24;
                strcpy(tmp, mn);
                char *w = strtok(tmp, " ");
                for (int j = 0; j < idx; j++) w = strtok(NULL, " ");
                printf("Confirme a palavra #%d: ", idx + 1);
                read_line(line, sizeof(line), 0);
                ok = strcmp(line, w) == 0;
                bs_wipe(tmp, sizeof(tmp));
            }
            if (!ok) { printf("Palavra errada. Recomecando.\n"); bs_wipe(mn, sizeof(mn)); continue; }
        } else if (line[0] == 'i') {
            printf("Digite as palavras separadas por espaco:\n> ");
            read_line(line, sizeof(line), 0);
            int r = bs_bip39_to_entropy(line, s->ent, &s->ent_len);
            bs_wipe(line, sizeof(line));
            printf("\033[2J\033[H");
            if (r) { printf("Seed invalida (%s).\n", r == -2 ? "palavra desconhecida" : r == -3 ? "checksum" : "formato"); continue; }
        } else {
            continue;
        }
        printf("Passphrase BIP39 (ENTER para nenhuma). Ex.: pokemon:74:Geodude\n> ");
        read_line(s->pass, sizeof(s->pass), RL_MASK | RL_EMPTY);
        if (s->pass[0]) {
            printf("Repita a passphrase:\n> ");
            read_line(line, sizeof(line), RL_MASK | RL_EMPTY);
            if (strcmp(line, s->pass)) { printf("Nao confere. Recomecando.\n"); bs_wipe(s, sizeof(*s)); continue; }
            bs_wipe(line, sizeof(line));
        }
        bs_wipe(mn, sizeof(mn));
        printf("Carteira preparada.\n");
        return 0;
    }
}

/* ------------------------------------------------------------ on-device setup */
// Everything happens on the device screen and buttons: the computer never sees
// or types the words or the passphrase.

#define DICE_MIN 20
#define DICE_REC 99

static int dice_rolls(uint8_t *rolls) {
    static const char *const F[6] = {"1", "2", "3", "4", "5", "6"};
    int n = 0;
    for (;;) {
        const char *o[8]; int k = 0, undo = -1, fim = -1;
        for (int i = 0; i < 6; i++) o[k++] = F[i];
        if (n > 0) { undo = k; o[k++] = "DESFAZER"; }
        if (n >= DICE_MIN) { fim = k; o[k++] = "FIM"; }
        char title[24], info[48];
        snprintf(title, sizeof(title), "DADO %d/%d", n + 1, DICE_REC);
        if (n) snprintf(info, sizeof(info), "Ult:%d  %d bits", rolls[n - 1], n * 2585 / 1000);
        else snprintf(info, sizeof(info), "Jogue o dado e escolha o numero.");
        int r = ui_pick(title, info, o, k, 0);
        if (r < 6) { rolls[n++] = (uint8_t)(r + 1); if (n >= DICE_REC) return n; }
        else if (r == undo) rolls[--n] = 0;
        else if (r == fim) return n;
    }
}

static int split_words(const char *mn, char w[24][12]) {
    int n = 0;
    while (*mn && n < 24) {
        int k = 0;
        while (*mn == ' ') mn++;
        while (*mn && *mn != ' ' && k < 11) w[n][k++] = *mn++;
        w[n][k] = 0;
        if (k) n++;
    }
    return n;
}

// Select independent, distinct backup positions before asking their words.
#if CONFIG_PS_TOUCH_UI
#define BACKUP_QUESTIONS 4
#else
#define BACKUP_QUESTIONS 3
#endif
static int verify_words(const char *mn) {
    char w[24][12];
    int n = split_words(mn, w), ok = 1, used[BACKUP_QUESTIONS];
    if (n < BACKUP_QUESTIONS) { bs_wipe(w, sizeof(w)); return 0; }
    for (int q = 0; q < BACKUP_QUESTIONS && ok; q++) {
        int idx, duplicate;
        do {
            idx = esp_random() % n;
            duplicate = 0;
            for (int i = 0; i < q; i++) duplicate |= idx == used[i];
        } while (duplicate);
        used[q] = idx;
        const char *o[4];
        int good = esp_random() % 4;
        for (int j = 0; j < 4; j++) {
            if (j == good) { o[j] = w[idx]; continue; }
            const char *d;
            int dup;
            do {
                d = BS_BIP39_WORDS[esp_random() % 2048];
                dup = !strcmp(d, w[idx]);
                for (int m = 0; m < j; m++) if (o[m] == d) dup = 1;
            } while (dup);
            o[j] = d;
        }
        char title[24];
        snprintf(title, sizeof(title), "PALAVRA #%d?", idx + 1);
        ok = ui_pick(title, "Qual voce anotou?", o, 4, 0) == good;
    }
    bs_wipe(w, sizeof(w));
    return ok;
}

// Types one BIP39 word with the buttons: only letters that lead to a valid word
// are offered, and the word list appears as soon as it is short.
static bool word_allowed(const uint8_t *allowed, int index) {
    return index >= 0 && index < 2048 && (!allowed || (allowed[index / 8] & (1u << (index % 8))));
}

static bool number_range_allowed(const uint8_t *allowed, int lo, int hi) {
    if (lo < 1) lo = 1;
    if (hi > 2048) hi = 2048;
    if (lo > hi) return false;
    if (!allowed) return true;
    for (int number = lo; number <= hi; number++)
        if (word_allowed(allowed, number - 1)) return true;
    return false;
}

static int enter_word(int pos, int total, char out[12], const uint8_t *allowed) {
#if CONFIG_PS_TOUCH_UI
    char pre[12] = {0}, title[32], info[32];
    size_t length = 0;
    if (allowed) snprintf(title, sizeof(title), "ULTIMA - CHECKSUM");
    else snprintf(title, sizeof(title), "PALAVRA %d/%d POR LETRAS", pos, total);
    for (;;) {
        uint32_t enabled = length ? UINT32_C(1) << 26 : 0;
        const char *candidate = NULL;
        unsigned matches = 0;
        for (int i = 0; i < 2048; i++) {
            if (!word_allowed(allowed, i)) continue;
            const char *word = BS_BIP39_WORDS[i];
            if (strncmp(word, pre, length) != 0) continue;
            matches++;
            if (!candidate) candidate = word;
            if (word[length]) enabled |= UINT32_C(1) << (word[length] - 'a');
        }
        const int exact = length ? bs_bip39_word_index(pre, length) : -1;
        if (word_allowed(allowed, exact)) candidate = BS_BIP39_WORDS[exact];
        else if (matches != 1) candidate = NULL;
        if (candidate) {
            enabled |= UINT32_C(1) << 27;
            snprintf(info, sizeof(info), "%s  OK: %s", pre, candidate);
        } else snprintf(info, sizeof(info), "%s_", pre);
        const int key = ui_pick_keyboard(title, info, false, enabled);
        if (key < 0) {
            bs_wipe(pre, sizeof(pre));
            bs_wipe(info, sizeof(info));
            return -1;
        }
        if (key == 27 && candidate) {
            strcpy(out, candidate);
            bs_wipe(pre, sizeof(pre));
            bs_wipe(info, sizeof(info));
            return 0;
        }
        if (key == 26 && length) pre[--length] = 0;
        else if (key >= 0 && key < 26 && length < sizeof(pre) - 1) {
            pre[length++] = (char)('a' + key);
            pre[length] = 0;
        }
    }
#else
    static char L[26][2];
    char pre[12] = {0}, title[24], info[24];
    int pl = 0;
    if (allowed) snprintf(title, sizeof(title), "ULTIMA - CHECKSUM");
    else snprintf(title, sizeof(title), "PALAVRA %d/%d", pos, total);
    for (;;) {
        int cnt = 0;
        uint32_t letters = 0;
        for (int i = 0; i < 2048; i++)
            if (word_allowed(allowed, i) && !strncmp(BS_BIP39_WORDS[i], pre, pl)) {
                cnt++;
                if ((int)strlen(BS_BIP39_WORDS[i]) > pl) letters |= 1u << (BS_BIP39_WORDS[i][pl] - 'a');
            }
        snprintf(info, sizeof(info), "%s_", pre);
        const char *o[28];
        int k = 0;
        if (pl > 0 && cnt <= 8) {
            for (int i = 0; i < 2048; i++)
                if (word_allowed(allowed, i) && !strncmp(BS_BIP39_WORDS[i], pre, pl)) o[k++] = BS_BIP39_WORDS[i];
            o[k++] = "<APAGAR";
            int r = ui_pick(title, info, o, k, 0);
            if (r == k - 1) { pre[--pl] = 0; continue; }
            strcpy(out, o[r]);
            return 0;
        }
        int exact = pl ? bs_bip39_word_index(pre, pl) : -1;
        if (!word_allowed(allowed, exact)) exact = -1;
        if (exact >= 0) o[k++] = BS_BIP39_WORDS[exact];
        int nl = k;
        for (int c = 0; c < 26; c++)
            if (letters & (1u << c)) { L[c][0] = (char)('a' + c); L[c][1] = 0; o[k++] = L[c]; }
        if (pl > 0) o[k++] = "<APAGAR";
        int r = ui_pick(title, info, o, k, 0);
        if (exact >= 0 && r == 0) { strcpy(out, BS_BIP39_WORDS[exact]); return 0; }
        if (pl > 0 && r == k - 1) { pre[--pl] = 0; continue; }
        (void)nl;
        pre[pl++] = o[r][0]; pre[pl] = 0;
    }
#endif
}

// Types a word by its number in the official BIP39 list (1..2048 = line number
// of english.txt): 4 digits, only digits that can still give 1..2048 are offered,
// then the word is shown for confirmation.
static int enter_word_num(int pos, int total, char out[12], const uint8_t *allowed) {
    static const int P10[5] = {1, 10, 100, 1000, 10000};
#if CONFIG_PS_TOUCH_UI
    char title[32], info[32];
    int value = 0, digits = 0;
    if (allowed) snprintf(title, sizeof(title), "ULTIMA - CHECKSUM");
    else snprintf(title, sizeof(title), "PALAVRA %d/%d POR NUMERO", pos, total);
    for (;;) {
        uint32_t enabled = 0;
        if (digits < 4) {
            for (int d = 0; d < 10; d++) {
                for (int rem = 0; rem <= 3 - digits; rem++) {
                    int lo = (value * 10 + d) * P10[rem];
                    if (number_range_allowed(allowed, lo, lo + P10[rem] - 1)) {
                        enabled |= UINT32_C(1) << (d ? d - 1 : 10);
                        break;
                    }
                }
            }
        }
        if (digits) enabled |= UINT32_C(1) << 9;
        if (digits && word_allowed(allowed, value - 1)) {
            enabled |= UINT32_C(1) << 11;
            snprintf(info, sizeof(info), "%0*d = %s", digits, value, BS_BIP39_WORDS[value - 1]);
        } else snprintf(info, sizeof(info), "1-2048: %0*d_", digits, value);
        const int key = ui_pick_keyboard(title, info, true, enabled);
        if (key < 0) { bs_wipe(info, sizeof(info)); return -1; }
        if (key == 11 && digits && word_allowed(allowed, value - 1)) {
            strcpy(out, BS_BIP39_WORDS[value - 1]);
            bs_wipe(info, sizeof(info));
            return 0;
        }
        if (key == 9 && digits) { value /= 10; digits--; }
        else if (digits < 4 && key >= 0 && (key < 9 || key == 10)) {
            value = value * 10 + (key == 10 ? 0 : key + 1);
            digits++;
        }
    }
#else
    static const char *const D[10] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
    char title[24], info[24];
    if (allowed) snprintf(title, sizeof(title), "ULTIMA - CHECKSUM");
    else snprintf(title, sizeof(title), "PALAVRA %d/%d", pos, total);
    for (;;) {
        int v = 0, nd = 0;
        while (nd < 4) {
            const char *o[11]; int dig[11], k = 0;
            int rem = 3 - nd;
            for (int d = 0; d < 10; d++) {
                int lo = (v * 10 + d) * P10[rem], hi = lo + P10[rem] - 1;
                if (number_range_allowed(allowed, lo, hi)) { dig[k] = d; o[k++] = D[d]; }
            }
            if (nd) { dig[k] = -1; o[k++] = "<APAGAR"; }
            char shown[8];
            snprintf(shown, sizeof(shown), "%0*d", nd, v);
            snprintf(info, sizeof(info), "Numero: %s%s", nd ? shown : "", "____" + nd);
            int r = ui_pick(title, info, o, k, 0);
            if (dig[r] < 0) { v /= 10; nd--; continue; }
            v = v * 10 + dig[r]; nd++;
        }
        snprintf(info, sizeof(info), "%04d = %s", v, BS_BIP39_WORDS[v - 1]);
        static const char *const OK[2] = {"OK", "REFAZER"};
        if (ui_pick(title, info, OK, 2, 0) == 0) { strcpy(out, BS_BIP39_WORDS[v - 1]); return 0; }
    }
#endif
}

static int join_words(char w[24][12], int n, char *mn, size_t cap) {
    size_t o = 0;
    for (int i = 0; i < n; i++) o += snprintf(mn + o, cap - o, "%s%s", i ? " " : "", w[i]);
    return (int)o;
}

static int last_word_filter(char w[24][12], int nw, uint8_t allowed[256]) {
    uint16_t indices[23];
    for (int i = 0; i < nw - 1; i++)
        indices[i] = (uint16_t)bs_bip39_word_index(w[i], strlen(w[i]));
    const int result = bs_bip39_last_words(indices, nw - 1, allowed);
    bs_wipe(indices, sizeof(indices));
    return result;
}

static int import_device(seed_store_t *s) {
#if CONFIG_PS_TOUCH_UI
    static const char *const NW[] = {"12", "15", "18", "21", "24", "VOLTAR"};
    const int length = ui_pick("RESGATAR CARTEIRA", "Quantas palavras?", NW, 6, 0);
    if (length < 0 || length == 5) return -1;
    const int nw = 12 + 3 * length;
#else
    static const char *const NW[2] = {"12", "24"};
    int nw = ui_pick("IMPORTAR", "Quantas palavras?", NW, 2, 1) == 0 ? 12 : 24;
#endif
    static const char *const HOW[2] = {"NUMEROS", "LETRAS"};
    int by_num = ui_pick("DIGITAR POR", "Numero 1-2048 da lista ou letras", HOW, 2, 0) == 0;
    char w[24][12], mn[400];
    uint8_t allowed[256];
    memset(w, 0, sizeof(w));
    for (int i = 0; i < nw;) {
        const uint8_t *filter = NULL;
        if (i == nw - 1) {
            if (last_word_filter(w, nw, allowed) < 0) { bs_wipe(w, sizeof(w)); return -1; }
            filter = allowed;
        }
        const int entered = (by_num ? enter_word_num : enter_word)(i + 1, nw, w[i], filter);
        bs_wipe(allowed, sizeof(allowed));
        if (entered == 0) i++;
        else if (i > 0) i--;
        else { bs_wipe(w, sizeof(w)); return -1; }
    }
    for (;;) {
        join_words(w, nw, mn, sizeof(mn));
        int r = bs_bip39_to_entropy(mn, s->ent, &s->ent_len);
        if (r == 0) { bs_wipe(w, sizeof(w)); bs_wipe(mn, sizeof(mn)); return 0; }
        static const char *const FIX[3] = {"CORRIGIR", "REVISAR", "RECOMECAR"};
        int c = ui_pick("CHECKSUM ERRADO", "Alguma palavra esta errada.", FIX, 3, 0);
        if (c == 0) {
            char lab[24][16]; const char *o[24];
            for (int i = 0; i < nw; i++) { snprintf(lab[i], sizeof(lab[i]), "%d %s", i + 1, w[i]); o[i] = lab[i]; }
            int i = ui_pick("QUAL PALAVRA?", NULL, o, nw, 0);
            bs_wipe(lab, sizeof(lab));
            if (i < 0 || i >= nw) continue;
            const uint8_t *filter = NULL;
            if (i == nw - 1) {
                if (last_word_filter(w, nw, allowed) < 0) continue;
                filter = allowed;
            }
            (by_num ? enter_word_num : enter_word)(i + 1, nw, w[i], filter);
            bs_wipe(allowed, sizeof(allowed));
        } else if (c == 1) {
            ui_seed_words(mn);
        } else {
            bs_wipe(w, sizeof(w)); bs_wipe(mn, sizeof(mn));
            return -1;
        }
        bs_wipe(mn, sizeof(mn));
    }
}

static int pass_type(char *out, size_t cap) {
#if CONFIG_PS_TOUCH_UI
    static const char *const sets[] = {"abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
                                       "0123456789.-_:!@#$%&*?/+=,;()"};
    size_t n = 0;
    unsigned mode = 0;
    out[0] = 0;
    for (;;) {
        char info[GW];
        const size_t tail = TW - 4;
        snprintf(info, sizeof(info), "%s%s_", n > tail ? ".." : "", n > tail ? out + n - tail : out);
        const int key = ui_pick_pass_key(info, sets[mode], n + 1 < cap, n != 0);
        bs_wipe(info, sizeof(info));
        if (key < 0) { bs_wipe(out, cap); return -1; }
        if (key == 34 && n) return 0;
        if (key == 30) mode = mode == 0 ? 1 : 0;
        else if (key == 31) mode = mode == 2 ? 0 : 2;
        else if (key == 33 && n) out[--n] = 0;
        else if (n + 1 < cap && (key == 32 || (key >= 0 && (size_t)key < strlen(sets[mode])))) {
            out[n++] = key == 32 ? ' ' : sets[mode][key];
            out[n] = 0;
        }
    }
#else
    static const char *const SETS[4] = {"abcdefghijklmnopqrstuvwxyz", "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
                                        "0123456789", ".-_:!@#$%&*?/+=,;()"};
    static const char *const GRP[7] = {"abc", "ABC", "123", "simbolos", "espaco", "<APAGAR", "FIM"};
    static char CH[32][2];
    for (;;) {
        size_t n = 0;
        out[0] = 0;
        for (;;) {
            char info[GW];
            const size_t tail = TW - 4;   // keep the line on one row
            snprintf(info, sizeof(info), "%s%s_", n > tail ? ".." : "", n > tail ? out + n - tail : out);
            int g = ui_pick("PASSPHRASE", info, GRP, 7, 0);
            if (g < 4) {
                const char *set = SETS[g], *o[32];
                int k = 0;
                for (; set[k]; k++) { CH[k][0] = set[k]; CH[k][1] = 0; o[k] = CH[k]; }
                int c = ui_pick("LETRA", info, o, k, 0);
                if (n + 1 < cap) { out[n++] = set[c]; out[n] = 0; }
            } else if (g == 4) {
                if (n + 1 < cap) { out[n++] = ' '; out[n] = 0; }
            } else if (g == 5) {
                if (n) out[--n] = 0;
            } else {
                break;
            }
        }
        static const char *const OK[2] = {"CONFIRMO", "REFAZER"};
        if (ui_pick("CONFIRA", n ? out : "(vazia)", OK, 2, 0) == 0) return 0;
        bs_wipe(out, cap);
    }
#endif
}

#if CONFIG_PS_TOUCH_UI
static int pass_device(char *out, size_t cap) {
    static const char *const modes[] = {"NENHUMA", "PERSONALIZADA"};
    const int mode = ui_pick("PASSPHRASE BIP39", "Escolha uma opcao", modes, 2, 0);
    if (mode == 0) { out[0] = 0; return 0; }
    if (mode != 1) return -1;
    char check[257] = {0};
    if (pass_type(out, cap) != 0) return -1;
    for (;;) {
        ui_msg("CONFIRME O BACKUP", "Digite a mesma passphrase.", NULL, C_WHITE);
        while (ui_wait_button(100000, 0, NULL) != BTN_SHORT) {}
        if (pass_type(check, sizeof(check)) != 0) {
            bs_wipe(out, cap);
            return -1;
        }
        int match = strcmp(check, out) == 0;
        bs_wipe(check, sizeof(check));
        if (match) return 0;
        ui_msg("NAO CONFERE", "Confira o que anotou.", NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
}

static void physical_entropy(uint8_t out[32], int dice) {
    static const char *const faces[] = {"1","2","3","4","5","6"};
    static const char *const coins[] = {"CARA","COROA"};
    const int values = dice ? 6 : 2;
    const int min = dice ? 3 : 12;
    const int max = dice ? 48 : 144;
    uint8_t transcript[146] = {dice ? 0xd6 : 0x02, 0};
    int n = 0;
    while (n < max) {
        const char *options[8];
        for (int i = 0; i < values; i++) options[i] = dice ? faces[i] : coins[i];
        int k = values;
        const int undo = n ? k : -1;
        if (n) options[k++] = "DESFAZER";
        const int done = n >= min ? k : -1;
        if (n >= min) options[k++] = "FINALIZAR";
        char title[32], info[48];
        snprintf(title, sizeof(title), "%s %d/%d", dice ? "DADO" : "MOEDA", n, max);
        snprintf(info, sizeof(info), "%s Minimo %d.", dice ? "Toque na face." : "Toque no resultado.", min);
        int action = dice ? ui_pick_dice(title, info, options, k) : ui_pick(title, info, options, k, 0);
        if (action >= 0 && action < values) transcript[2 + n++] = (uint8_t)(action + 1);
        else if (action == undo && undo >= 0) transcript[2 + --n] = 0;
        else if (action == done && done >= 0) break;
    }
    transcript[1] = (uint8_t)n;
    mix_entropy(out, transcript, 2 + n);
    bs_wipe(transcript, sizeof(transcript));
}
#else
static void pass_device(char *out, size_t cap) {
    static const char *const modes[] = {"NENHUMA", "DIGITAR"};
    if (ui_pick("PASSPHRASE", "Opcional (BIP39).", modes, 2, 0) == 0) out[0] = 0;
    else pass_type(out, cap);
}
#endif

// Import through the installer's virtual keyboard. Chosen ON THE DEVICE (the
// computer cannot switch to this mode by itself). Prompts carry @@ markers that
// the installer page recognizes; typed text is never echoed (only '*').
static int setup_seed_pc(seed_store_t *s) {
    char line[400];
    ui_msg("MODO PC", "Use o teclado virtual", "do instalador. BOOT=sair", C_YELLOW);
    for (;;) {
        int n, waits = 0;
        do {
            if (waits++ % 25 == 0)   // (re)print so a page that connects later still sees it
                printf("\n@@SEEDPC@@ Digite as palavras (12 ou 24) no teclado virtual do instalador:\n> ");
            n = read_line_t(line, sizeof(line), RL_MASK, 200);
            if (n < 0 && ui_button_down()) { bs_wipe(line, sizeof(line)); return -1; }
        } while (n < 0);
        int r = bs_bip39_to_entropy(line, s->ent, &s->ent_len);
        if (r) {
            bs_wipe(line, sizeof(line));
            printf("@@SEEDERR@@ Seed invalida (%s).\n", r == -2 ? "palavra desconhecida" : r == -3 ? "checksum" : "formato");
            continue;
        }
        // let the user check, on the trusted screen, what actually arrived
        char mn[400];
        bs_bip39_from_entropy(s->ent, s->ent_len, mn, sizeof(mn));
        bs_wipe(line, sizeof(line));
        printf("@@SEEDOK@@ Confira as palavras NA TELA do dispositivo (avance com o botao).\n");
        ui_seed_words(mn);
        bs_wipe(mn, sizeof(mn));
        static const char *const OK[2] = {"CONFERE", "REFAZER"};
        if (ui_pick("AS PALAVRAS", "conferem com o papel?", OK, 2, 0) != 0) continue;
        printf("@@PASS@@ Passphrase BIP39 (vazio = nenhuma):\n> ");
        read_line(s->pass, sizeof(s->pass), RL_MASK | RL_EMPTY);
        if (s->pass[0]) {
            printf("@@PASS2@@ Repita a passphrase:\n> ");
            read_line(line, sizeof(line), RL_MASK | RL_EMPTY);
            int same = !strcmp(line, s->pass);
            bs_wipe(line, sizeof(line));
            if (!same) { printf("@@SEEDERR@@ Passphrases diferentes. Recomecando.\n"); bs_wipe(s, sizeof(*s)); continue; }
        }
        printf("@@SEEDDONE@@\n");
        return 0;
    }
}

static int setup_seed_device(seed_store_t *s) {
    char mn[400];
    for (;;) {
#if CONFIG_PS_TOUCH_UI
        static const char *const setup[] = {"NOVA CARTEIRA", "RESGATAR CARTEIRA"};
        const bool restore = ui_pick_setup(setup, 2) == 1;
        if (restore) {
            if (import_device(s) != 0) { bs_wipe(s, sizeof(*s)); continue; }
        } else {
            static const char *const modes[] = {"DADOS", "MOEDA"};
            const int method = ui_pick("NOVA CARTEIRA", "Backup de 24 palavras", modes, 2, 0);
            physical_entropy(s->ent, method == 0);
            s->ent_len = 32;
            if (bs_bip39_from_entropy(s->ent, 32, mn, sizeof(mn)) != 0) abort();
            do { ui_seed_words(mn); } while (!verify_words(mn));
            bs_wipe(mn, sizeof(mn));
        }
        if (pass_device(s->pass, sizeof(s->pass)) != 0) { bs_wipe(s, sizeof(*s)); continue; }
#else
        static const char *const M[4] = {"GERAR", "DADOS", "IMPORTAR", "VIA PC"};
        int m = ui_pick("NOVA CARTEIRA", "Aperte: troca. Segure: escolhe.", M, 4, 0);
        if (m == 3) {
            if (setup_seed_pc(s)) continue;
            return 0;
        }
        if (m <= 1) {
            uint8_t rolls[DICE_REC];
            int n = m == 1 ? dice_rolls(rolls) : 0;
            mix_entropy(s->ent, rolls, n);
            s->ent_len = 32;
            bs_wipe(rolls, sizeof(rolls));
            bs_bip39_from_entropy(s->ent, 32, mn, sizeof(mn));
            for (;;) {
                ui_seed_words(mn);
                if (verify_words(mn)) break;
                ui_msg("ERROU!", "Veja as palavras", "de novo e anote.", C_RED);
                vTaskDelay(pdMS_TO_TICKS(1800));
            }
            bs_wipe(mn, sizeof(mn));
        } else if (import_device(s)) {
            continue;
        }
        pass_device(s->pass, sizeof(s->pass));
#endif
        return 0;
    }
}

/* ------------------------------------------------------------ worker */

enum { SRC_BLE = 0, SRC_USB = 1, SRC_SD = 2 };
// payload: BLE receive buffer (released with ble_release_rx) or, for USB, a heap
// buffer owned by the job (freed after it).
typedef struct { uint8_t cmd; const uint8_t *payload; size_t len; uint8_t src; } job_t;
static int s_src;                // source of the job being handled
static volatile int s_menu;      // device menu open
static int s_ble_on = 1;
static QueueHandle_t s_jobs;
#if CONFIG_PS_TOUCH_UI
static SemaphoreHandle_t s_screen_action;
#endif
static uint8_t s_out[PROTO_MAX_PAYLOAD + 4096];
static char s_text[4096];
static bs_psbt_t s_psbt;

static void on_request(uint8_t cmd, const uint8_t *payload, size_t len) {
    job_t j = {cmd, payload, len, SRC_BLE};
    if (xQueueSend(s_jobs, &j, 0) != pdTRUE) ble_release_rx();
}

static int disconnected(void) { return s_src == SRC_BLE && !ble_connected(); }

static void on_control(uint8_t cmd, const uint8_t *payload, size_t len) { ui_remote_event(cmd, payload, len); }

static void phone_status(const char *m) {
    if (s_src != SRC_BLE) printf("[placa] %s\n", m);
    else ble_send(RSP_STATUS, (const uint8_t *)m, strlen(m));
}

static void reply_err(const char *msg) {
    if (s_src == SRC_USB) printf("\n@@PSBTERR@@ %s\n", msg);
    else if (s_src == SRC_BLE) ble_send(RSP_ERROR, (const uint8_t *)msg, strlen(msg));
    else {
        ui_msg("PSBT RECUSADA", msg, NULL, C_RED);
        vTaskDelay(pdMS_TO_TICKS(1600));
        ui_refresh_idle();
    }
}

static size_t s_qr_len;   // signed PSBT in s_out to show as QR (0 = none)

static void handle_sign(const uint8_t *psbt, size_t len) {
    printf("[PSBT] recebido %u bytes, analisando...\n", (unsigned)len);
    if (len >= 5 && memcmp(psbt, "cHNi", 4) == 0) {
        printf("[PSBT] veio em base64: o app deve mandar os bytes binarios\n");
        reply_err("PSBT veio em base64; envie os bytes binarios (decode antes)");
        return;
    }
    int r = bs_psbt_analyze(psbt, len, &s_psbt);
    if (r) {
        char why[200];
        const char *d = bs_psbt_detail();
        snprintf(why, sizeof(why), "%s%s%s", bs_strerror(r), d[0] ? ": " : "", d);
        printf("[PSBT] recusado: %s\n", why);
        reply_err(why);
        uint32_t ffp;
        char l1[24], l2[24];
        if (r == BS_ERR_NOTHING_TO_SIGN && bs_psbt_foreign_fp(&ffp)) {
            snprintf(l1, sizeof(l1), "PSBT %08" PRIX32, ffp);
            snprintf(l2, sizeof(l2), "SIGN %08" PRIX32, bs_signer_fingerprint());
            ui_msg("OUTRA CARTEIRA!", l1, l2, C_RED);
        } else if (r == BS_ERR_NOTHING_TO_SIGN && bs_psbt_zero_fp()) {
            ui_msg("SEM FINGERPRINT", "Importe a carteira", "pelo PokeSigner.", C_RED);
        } else {
            ui_msg("PSBT RECUSADO", bs_strerror(r), NULL, C_RED);
        }
        vTaskDelay(pdMS_TO_TICKS(2500));
        ui_refresh_idle();
        return;
    }
#if CONFIG_PS_TOUCH_UI
    if (!s_psbt.fee_known) { reply_err("taxa desconhecida"); return; }
    const unsigned count = s_psbt.n_out;
    for (unsigned i = 0; i < count; i++) {
        const bs_output_t *out = &s_psbt.out[i];
        char address[100];
        if (!out->is_change && bs_script_to_addr(out->spk, out->spk_len, s_psbt.testnet,
                                                address, sizeof(address)) != 0) {
            reply_err("saida sem endereco verificavel");
            return;
        }
    }
    puts(s_src == SRC_BLE ? "Revise no touch. Na ultima pagina, digite o codigo no Signy."
                         : "Revise no touch. Na ultima pagina, segure OK por 2 segundos.");
#endif
    bs_psbt_summary(&s_psbt, s_text, sizeof(s_text));
    printf("\n%s\n", s_text);
#if !CONFIG_PS_TOUCH_UI
    if (ui_has_display())
        printf("Revise na tela. BOOT (ou o celular) avanca as paginas; na ultima: segure BOOT 2s ou digite no celular o codigo da tela = APROVAR.\n");
    else
        printf("SEGURE o botao BOOT por 2s para APROVAR. Toque rapido = REJEITAR. (expira em 2 min)\n");
#endif
    phone_status("aguardando confirmacao no dispositivo");
    int ok = ui_review(&s_psbt, CONFIRM_TIMEOUT_MS, disconnected, s_src == SRC_BLE);
    if (ok != 1) {
        printf(ok == 0 ? "[PSBT] REJEITADO\n" : "[PSBT] cancelado (timeout ou desconexao)\n");
        reply_err(ok == 0 ? "rejeitado no dispositivo" : "tempo esgotado");
        ui_refresh_idle();
        return;
    }
#if CONFIG_PS_TOUCH_UI
    if (disconnected()) { ui_refresh_idle(); return; }
#endif
    size_t olen;
    r = bs_psbt_sign(&s_psbt, s_out, sizeof(s_out), &olen);
    if (r) { printf("[PSBT] erro ao assinar: %s\n", bs_strerror(r)); reply_err(bs_strerror(r)); ui_refresh_idle(); return; }
    printf("[PSBT] assinado (%u entradas), enviando %u bytes\n", (unsigned)s_psbt.n_sign, (unsigned)olen);
#if CONFIG_PS_TOUCH_UI
    if (s_src == SRC_SD) {
        const char *err = psbt_sd_write(s_out, olen);
        if (!err) ui_celebrate("Salva no microSD.", "Escaneie o QR.");
        else {
            ui_msg("LEIA O QR NA TELA", err, NULL, C_YELLOW);
            vTaskDelay(pdMS_TO_TICKS(1800));
        }
        s_qr_len = olen;
        return;
    }
#endif
    int sent;
    if (s_src == SRC_USB) {
        size_t cap = (olen + 2) / 3 * 4 + 1;
        char *b64 = malloc(cap);
        sent = b64 && bs_base64_encode(s_out, olen, b64, cap) ? 0 : -1;
        if (!sent) printf("\n@@PSBTOUT@@ %s\n", b64);
        else reply_err("sem memoria para responder pelo cabo (leia o QR)");
        free(b64);
    } else {
        sent = ble_send(RSP_SIGNED, s_out, olen);
    }
    if (sent == 0) ui_celebrate(s_src == SRC_USB ? "Enviado pelo cabo." : "Enviado ao celular.", NULL);
    else { ui_msg("FALHA BLE", "Leia o QR com outra", "carteira.", C_RED); vTaskDelay(pdMS_TO_TICKS(1500)); }
    s_qr_len = olen;   // the worker shows the QR after releasing the BLE receiver
}

static int job_pending(void) { return uxQueueMessagesWaiting(s_jobs) > 0; }

static void job_done(job_t *j) {
    if (j->src != SRC_BLE) free((void *)j->payload);
    else ble_release_rx();
    s_src = SRC_BLE;
}

static void handle_job(job_t *jp) {
    job_t j = *jp;
    s_src = j.src;
    switch (j.cmd) {
    case CMD_PING: {
        int n = snprintf(s_text, sizeof(s_text), "PokeSigner %s fp=%08" PRIx32, FW_VERSION, bs_signer_fingerprint());
        ble_send(RSP_PONG, (uint8_t *)s_text, n);
        break;
    }
    case CMD_GET_INFO: {
        int testnet = j.len >= 1 ? j.payload[0] != 0 : 0;
        uint32_t acct = j.len >= 5 ? (j.payload[1] | j.payload[2] << 8 | j.payload[3] << 16 | (uint32_t)j.payload[4] << 24) : 0;
        if (acct >= 0x80000000u) { reply_err("conta invalida"); break; }
        if (bs_signer_get_info(testnet, acct, s_text, sizeof(s_text))) { reply_err("erro"); break; }
        printf("[BLE] xpubs enviados (%s, conta %" PRIu32 ")\n", testnet ? "testnet" : "mainnet", acct);
        ble_send(RSP_INFO, (uint8_t *)s_text, strlen(s_text));
        break;
    }
    case CMD_SIGN_PSBT:
#if CONFIG_PS_TOUCH_UI
        if (xSemaphoreTake(s_screen_action, 0) != pdTRUE) {
            reply_err("tela ocupada: feche o menu e tente de novo");
            break;
        }
        handle_sign(j.payload, j.len);
        xSemaphoreGive(s_screen_action);
#else
        if (s_menu) { reply_err("menu aberto na placa: feche e tente de novo"); break; }
        handle_sign(j.payload, j.len);
#endif
        break;
    case CMD_CONFIRM: case CMD_CANCEL: case CMD_NEXT: case CMD_PREV:
        reply_err("nada para confirmar agora");
        break;
    default:
        reply_err("comando desconhecido");
    }
}

// While the QR is on screen: answer quick requests (ping, info, ...) right away and
// keep the QR; a new PSBT to sign ends the QR screen.
static int qr_poll(void) {
    job_t j;
    if (xQueuePeek(s_jobs, &j, 0) != pdTRUE) return 0;
    if (j.cmd == CMD_SIGN_PSBT) return 1;
    if (xQueueReceive(s_jobs, &j, 0) == pdTRUE) { handle_job(&j); job_done(&j); }
    return 0;
}

static void worker_task(void *arg) {
    job_t j;
    for (;;) {
        if (xQueueReceive(s_jobs, &j, portMAX_DELAY) != pdTRUE) continue;
        handle_job(&j);
        job_done(&j);
        if (s_qr_len) {
#if CONFIG_PS_TOUCH_UI
            if (xSemaphoreTake(s_screen_action, 0) == pdTRUE) {
                ui_qr_psbt(s_out, s_qr_len, qr_poll);
                xSemaphoreGive(s_screen_action);
            }
#else
            ui_qr_psbt(s_out, s_qr_len, qr_poll);
#endif
            s_qr_len = 0;
            if (!job_pending()) ui_refresh_idle();
        }
    }
}

/* ------------------------------------------------------------ serial commands */

/* ------------------------------------------------------------ device menu */

static void show_bip84_qr(void) {
    char descriptor[256];
    if (bs_signer_account_watch(0, 0, 0, 2, descriptor, sizeof(descriptor)) == BS_OK) {
        printf("[QR] BIP84 carteira=%d fingerprint=%08" PRIx32 "\n",
               s_current_wallet + 1, bs_signer_fingerprint());
        ui_qr_text(descriptor);
    }
}

#if CONFIG_PS_TOUCH_UI
static int home_interrupted(void) {
    return ui_is_modal() || job_pending();
}

static void show_home_qr(void) {
    if (xSemaphoreTake(s_screen_action, 0) != pdTRUE) return;
    ui_set_modal(1);
    show_bip84_qr();
    ui_set_modal(0);
    ui_refresh_idle();
    xSemaphoreGive(s_screen_action);
}
#endif

// Opened by holding the button on the idle screen.
static void reset_ble_pairing(void) {
    if (!s_ble_on) {
        ui_msg("BLUETOOTH OFF", "Ligue BLE e reinicie.", NULL, C_YELLOW);
    } else {
        const char *choices[] = {"APAGAR", "VOLTAR"};
        if (ui_pick("APAGAR PAREAMENTOS?", "Somente Bluetooth.", choices, 2, 1) != 0) return;
        const int rc = ble_forget_bonds();
        if (!rc) ui_msg("PAREAMENTOS APAGADOS", "Esqueca no celular", "e conecte pelo Signy.", C_GREEN);
        else ui_msg("FALHA BLUETOOTH", "Confira o log USB.", NULL, C_RED);
    }
    while (ui_wait_button(100000, 0, NULL) != BTN_SHORT) {}
}

static void device_menu(void) {
#if CONFIG_PS_TOUCH_UI
    uint8_t *card_psbt = NULL;
    size_t card_len = 0;
    if (xSemaphoreTake(s_screen_action, 0) != pdTRUE) return;
#endif
    s_menu = 1;
    ui_set_modal(1);
    for (;;) {
#if CONFIG_PS_TOUCH_UI
        const char *o[] = {"QR CODE - XPUB BIP 84", s_ble_on ? "DESLIGAR BLE" : "LIGAR BLE", "MICROSD", "TROCAR PIN", "NOVA CARTEIRA", "APAGAR PAREAMENTOS", "TROCAR CARTEIRA", "SAIR"};
        int r = ui_pick("POKESIGNER", "Watch-only e transporte", o, 8, 0);
        if (r == 2) {
            const char *err = s_ble_on ? "Desligue BLE e reinicie." : psbt_sd_read(&card_psbt, &card_len);
            if (!err) break;
            ui_msg("MICROSD", err, "AVANCAR: voltar", C_RED);
            while (ui_wait_button(100000, 0, NULL) != BTN_SHORT) {}
            continue;
        }
#else
        const char *o[] = {"QR CODE - XPUB BIP 84", s_ble_on ? "DESLIGAR BLE" : "LIGAR BLE", "TROCAR PIN", "NOVA CARTEIRA", "APAGAR PAREAMENTOS", "TROCAR CARTEIRA", "SAIR"};
        int r = ui_pick("MENU", "Sparrow e BlueWallet", o, 7, 0);
#endif
        if (r == 0) { show_bip84_qr(); continue; }
        if (r == 1) {
            static const char *const YN[2] = {"REINICIAR", "VOLTAR"};
            if (ui_pick(s_ble_on ? "DESLIGAR BLE?" : "LIGAR BLE?",
#if CONFIG_PS_TOUCH_UI
                        "A mudanca reinicia a placa.", YN, 2, 0) == 0) {
#else
                        s_ble_on ? "Assinar so pelo cabo USB." : "Volta a falar com o celular.", YN, 2, 0) == 0) {
#endif
                ble_save(!s_ble_on);
                ui_msg("REINICIANDO", NULL, NULL, C_YELLOW);
                vTaskDelay(pdMS_TO_TICKS(600));
                esp_restart();
            }
            continue;
        }
#if CONFIG_PS_TOUCH_UI
        if (r == 3) { change_pin(); continue; }
        if (r == 4) { add_wallet(); continue; }
        if (r == 5) { reset_ble_pairing(); break; }
        if (r == 6) {
#else
        if (r == 2) { change_pin(); continue; }
        if (r == 3) { add_wallet(); continue; }
        if (r == 4) { reset_ble_pairing(); break; }
        if (r == 5) {
#endif
            ui_msg("TROCAR CARTEIRA", "Use o PIN da carteira.", NULL, C_WHITE);
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
        break;
    }
    ui_set_modal(0);
    s_menu = 0;
    ui_refresh_idle();
#if CONFIG_PS_TOUCH_UI
    xSemaphoreGive(s_screen_action);
    if (card_psbt) {
        job_t j = {CMD_SIGN_PSBT, card_psbt, card_len, SRC_SD};
        if (xQueueSend(s_jobs, &j, 0) != pdTRUE) {
            free(card_psbt);
            ui_msg("TENTE NOVAMENTE", "Assinador ocupado.", NULL, C_RED);
            vTaskDelay(pdMS_TO_TICKS(1500));
            ui_refresh_idle();
        }
    }
#endif
}

// "assinar": receives a base64 PSBT on the serial line (from the installer page) and
// queues it like a BLE request; the result goes back as "@@PSBTOUT@@ <base64>".
static void usb_sign(void) {
    size_t cap = PROTO_MAX_PAYLOAD / 3 * 4 + 8;
    char *b = malloc(cap);
    if (!b) { printf("\n@@PSBTERR@@ sem memoria\n"); return; }
    printf("\n@@PSBTIN@@ envie o PSBT em base64 e Enter\n");
    size_t n = 0;
    for (;;) {
        int c = con_getc(n ? 3000 : 30000);
        if (c < 0) { free(b); printf("\n@@PSBTERR@@ tempo esgotado\n"); return; }
        if (c == '\r' || c == '\n') { if (n) break; else continue; }
        if (n + 1 >= cap) { free(b); printf("\n@@PSBTERR@@ PSBT grande demais\n"); return; }
        b[n++] = (char)c;
    }
    int len = bs_base64_decode(b, n, (uint8_t *)b, cap);   // in place
    if (len < 16) { free(b); printf("\n@@PSBTERR@@ base64 invalido\n"); return; }
    printf("[cabo] PSBT recebido: %d bytes\n", len);
    job_t j = {CMD_SIGN_PSBT, (const uint8_t *)b, (size_t)len, SRC_USB};
    if (xQueueSend(s_jobs, &j, 0) != pdTRUE) { free(b); printf("\n@@PSBTERR@@ ocupado\n"); }
}

static void console_task(void *arg) {
    char line[64];
    for (;;) {
        printf("\nComandos: info | assinar | girar | potencia | mac | scan | unpair | wipe\n> ");
        read_line(line, sizeof(line), RL_EMPTY);
        if (!strcmp(line, "info")) {
            if (bs_signer_get_info(0, 0, s_text, sizeof(s_text)) == 0) printf("%s\n", s_text);
        } else if (!strcmp(line, "girar")) {
#if CONFIG_PS_TOUCH_UI
            puts("Configure PS_S3_LANDSCAPE em main/board_config.h.");
#else
            static uint8_t o = 0xff;
            if (o == 0xff) o = orient_load();
            o = (o + 1) & 3;
            orient_save(o);
            ui_rotate(o);
            printf("Orientacao %u salva. Repita 'girar' ate o texto ficar certo.\n", o);
#endif
        } else if (!strcmp(line, "potencia")) {
            int8_t t = txp_load();
            t = (int8_t)((t < 0 ? 1 : t + 1) % 5);
            txp_save(t);
            printf("Potencia BLE agora: %d dBm (salvo). Repita para trocar; teste a busca no celular.\n", ble_set_tx_power(t));
        } else if (!strcmp(line, "assinar")) {
            usb_sign();
        } else if (!strcmp(line, "mac")) {
            ble_print_addr();
        } else if (!strcmp(line, "scan")) {
            ble_scan_test();
        } else if (!strcmp(line, "unpair")) {
            if (ble_forget_bonds() == 0) printf("Pareamentos BLE apagados.\n");
            else printf("Falha ao apagar pareamentos BLE. Confira o status ou religue o Bluetooth.\n");
        } else if (!strcmp(line, "wipe")) {
            printf("APAGAR SEED E PAREAMENTOS? Segure BOOT por 5s para confirmar.\n");
            ui_msg("APAGAR TUDO?", "segure BOOT 5s", "para confirmar", C_RED);
            if (ui_wait_button(5000, 30000, NULL) == BTN_LONG) {
                seed_erase(); ble_forget_bonds(); bs_signer_wipe();
                printf("Apagado. Reiniciando...\n");
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_restart();
            }
            printf("Cancelado.\n");
            ui_refresh_idle();
        }
    }
}

/* ------------------------------------------------------------ main */

void app_main(void) {
    esp_err_t e = nvs_flash_init();
#if !CONFIG_PS_TOUCH_UI
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        e = nvs_flash_init();
    }
#endif
    ESP_ERROR_CHECK(e);
    console_init();
    uint8_t orient = orient_load();
    ui_init(orient);
    vTaskDelay(pdMS_TO_TICKS(1500));  // time for the serial monitor to attach
    printf("\nPokeSigner %s (%s)\n", FW_VERSION, BOARD_NAME);
    esp_reset_reason_t why = esp_reset_reason();
    if (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT || why == ESP_RST_BROWNOUT)
        printf("ATENCAO: a placa reiniciou por erro (motivo %d: %s). Me mande este log.\n", (int)why,
               why == ESP_RST_PANIC ? "panic/excecao" : why == ESP_RST_BROWNOUT ? "queda de energia" : "watchdog");

    seed_store_t st;
    memset(&st, 0, sizeof(st));
#if CONFIG_PS_TOUCH_UI
    if (!ui_has_display()) {
        printf("Tela ou touch indisponivel. Confira main/board_config.h.\n");
        return;
    }
#endif
    const bool created = take_new_wallet_request() && create_wallet_before_ble(&st) == 0;
    if (!created && unlock_wallet(&st) != 0) {
        bs_wipe(&st, sizeof(st));
        return;
    }
    ui_msg("CARREGANDO", "Derivando as chaves...", NULL, C_WHITE);

    printf("Derivando chaves (PBKDF2)...\n");
    const int derived = derive_wallet_keys(&st);
    bs_wipe(&st, sizeof(st));
    if (derived != BS_OK) { printf("Falha ao iniciar o signer\n"); abort(); }
    printf("Carteira ativa: %d | Fingerprint: %08" PRIx32 "\n",
           s_current_wallet + 1, bs_signer_fingerprint());

    s_jobs = xQueueCreate(1, sizeof(job_t));
#if CONFIG_PS_TOUCH_UI
    s_screen_action = xSemaphoreCreateMutex();
    if (!s_jobs || !s_screen_action) abort();
#endif
    xTaskCreate(worker_task, "signer", 12288, NULL, 5, NULL);

    uint8_t mac[6]; char name[24];
    esp_read_mac(mac, ESP_MAC_BT);
    snprintf(name, sizeof(name), "PokeSigner-%02X%02X", mac[4], mac[5]);
    ui_set_identity(name, bs_signer_fingerprint());
    s_ble_on = ble_load();
    if (!s_ble_on) {
        ui_idle(UI_USB);
#if CONFIG_PS_TOUCH_UI
        puts("Bluetooth desligado. Use o menu touch para religar.");
#else
        printf("Bluetooth DESLIGADO (o menu da placa liga de novo). Assine pelo cabo: comando 'assinar' / instalador.\n");
#endif
    } else {
    ui_idle(UI_ADV);
    ui_set_status_cb(phone_status);
    ble_start(name, on_request, on_control);
    {
#if CONFIG_IDF_TARGET_ESP32C3
        int8_t def = 1;   // 0 dBm on the C3
#else
        int8_t def = 2;   // +3 dBm
#endif
        int8_t t = txp_load();
        printf("[BLE] potencia de transmissao: %d dBm (comando 'potencia' troca)\n", ble_set_tx_power(t >= 0 ? t : def));
    }
    }
    printf("Memoria livre: %u bytes (minimo %u)\n", (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());

#if !CONFIG_PS_TOUCH_UI
    xTaskCreate(console_task, "console", 8192, NULL, 3, NULL);
#endif

    for (;;) {
#if CONFIG_PS_TOUCH_UI
        if (home_interrupted()) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
        const int action = ui_home_action(home_interrupted);
        if (home_interrupted()) continue;
        if (action == BTN_SHORT) show_home_qr();
        else if (action == BTN_LONG) device_menu();
#else
        // Hold the button on the idle screen (~0.7 s) to open the menu.
        vTaskDelay(pdMS_TO_TICKS(50));
        if (!ui_has_display() || ui_is_modal() || uxQueueMessagesWaiting(s_jobs) || !ui_button_down()) continue;
        int64_t t0 = esp_timer_get_time();
        while (ui_button_down() && (esp_timer_get_time() - t0) < 700000) vTaskDelay(pdMS_TO_TICKS(20));
        if (!ui_button_down() || ui_is_modal()) continue;
        while (ui_button_down()) vTaskDelay(pdMS_TO_TICKS(20));
        device_menu();
#endif
    }
}
