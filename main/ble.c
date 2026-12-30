#include <stdlib.h>
// BLE transport: NimBLE peripheral, one GATT service with RX (write) and TX
// (notify) characteristics. LE Secure Connections + MITM (passkey shown on the
// USB serial console) are required before any write is accepted.
#include "ble.h"
#include "ui.h"
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_random.h"
#include "esp_err.h"
#include "esp_bt.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

void ble_store_config_init(void);

// 6e400001-b5a3-f393-e0a9-50ca5e1d0001 style custom UUIDs (little-endian bytes)
static const ble_uuid128_t SVC_UUID = BLE_UUID128_INIT(
    0x01, 0x00, 0x1d, 0x5e, 0xca, 0x50, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x01, 0x00, 0x53, 0x50);
static const ble_uuid128_t RX_UUID = BLE_UUID128_INIT(
    0x01, 0x00, 0x1d, 0x5e, 0xca, 0x50, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x02, 0x00, 0x53, 0x50);
static const ble_uuid128_t TX_UUID = BLE_UUID128_INIT(
    0x01, 0x00, 0x1d, 0x5e, 0xca, 0x50, 0xa9, 0xe0, 0x93, 0xf3, 0xa3, 0xb5, 0x03, 0x00, 0x53, 0x50);

static ble_request_cb s_cb, s_ctrl_cb;
// small separate assembler for control frames that arrive while a request is busy
static uint8_t c_hdr[5], c_buf[16];
static size_t c_hdr_len, c_len, c_expect;
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_handle;
static uint16_t s_mtu = 23;
static uint8_t s_own_addr_type;
static char s_name[32];
static SemaphoreHandle_t s_tx_lock;
static uint8_t *s_read_tx;
static size_t s_read_len;
static bool s_read_mode;
static bool s_read_wait_worker;
static bool s_peer_ready;
#define READ_TX_CAP (PROTO_MAX_PAYLOAD + 8192u)

static void reset_read_mode(void) {
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    s_read_mode = false;
    s_peer_ready = false;
    s_read_wait_worker = false;
    if (s_read_tx) {
        memset(s_read_tx, 0, s_read_len);
        free(s_read_tx);
        s_read_tx = NULL;
    }
    s_read_len = 0;
    xSemaphoreGive(s_tx_lock);
}

typedef struct {
    ui_link_t link;
    bool show_passkey;
    uint32_t passkey;
} ble_ui_event_t;

static QueueHandle_t s_ui_queue;
static struct ble_npl_callout s_reconnect_security;
static volatile bool s_forgetting;
static volatile bool s_synced;

static void ble_ui_task(void *arg) {
    ble_ui_event_t event;
    for (;;) {
        xQueueReceive(s_ui_queue, &event, portMAX_DELAY);
        if (event.show_passkey) ui_passkey(event.passkey);
        else ui_idle(event.link);
    }
}
static void show_link(ui_link_t link) {
    const ble_ui_event_t event = {.link = link};
    xQueueOverwrite(s_ui_queue, &event);
}

static uint8_t *s_rx;   // PROTO_MAX_PAYLOAD bytes, on the heap (classic ESP32 has little static DRAM)
static uint8_t s_hdr[5];
static size_t s_hdr_len, s_rx_len, s_rx_expect;
static volatile int s_busy;

static void advertise(void);

static void rx_reset(void) { s_hdr_len = 0; s_rx_len = 0; s_rx_expect = 0; c_hdr_len = 0; c_len = 0; c_expect = 0; }

void ble_release_rx(void) {
    rx_reset();
    s_busy = 0;
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    s_read_wait_worker = false;
    xSemaphoreGive(s_tx_lock);
    if (!ble_connected() && !ble_gap_adv_active()) advertise();
}

int ble_connected(void) { return s_conn != BLE_HS_CONN_HANDLE_NONE; }

static void send_error_now(const char *msg) { ble_send(RSP_ERROR, (const uint8_t *)msg, strlen(msg)); }

static int is_control(uint8_t c) { return c >= CMD_CONFIRM && c <= CMD_PREV; }

static void ctrl_feed(const uint8_t *d, size_t n) {
    while (n) {
        if (c_hdr_len < 5) {
            size_t k = 5 - c_hdr_len < n ? 5 - c_hdr_len : n;
            memcpy(c_hdr + c_hdr_len, d, k); c_hdr_len += k; d += k; n -= k;
            if (c_hdr_len < 5) return;
            c_expect = c_hdr[1] | c_hdr[2] << 8 | c_hdr[3] << 16 | (uint32_t)c_hdr[4] << 24;
            c_len = 0;
            if (!is_control(c_hdr[0]) || c_expect > sizeof(c_buf)) {
                c_hdr_len = 0; send_error_now("ocupado"); return;
            }
        }
        size_t k = c_expect - c_len < n ? c_expect - c_len : n;
        memcpy(c_buf + c_len, d, k); c_len += k; d += k; n -= k;
        if (c_len == c_expect) {
            if (s_ctrl_cb) s_ctrl_cb(c_hdr[0], c_buf, c_len);
            c_hdr_len = 0; c_len = 0;
        }
    }
}

static void rx_feed(const uint8_t *d, size_t n) {
    while (n) {
        if (s_busy) { ctrl_feed(d, n); return; }
        if (s_hdr_len < 5) {
            size_t k = 5 - s_hdr_len < n ? 5 - s_hdr_len : n;
            memcpy(s_hdr + s_hdr_len, d, k); s_hdr_len += k; d += k; n -= k;
            if (s_hdr_len < 5) return;
            s_rx_expect = s_hdr[1] | s_hdr[2] << 8 | s_hdr[3] << 16 | (uint32_t)s_hdr[4] << 24;
            printf("[BLE] quadro: cmd=0x%02x tamanho=%u\n", s_hdr[0], (unsigned)s_rx_expect);
            if (s_rx_expect > PROTO_MAX_PAYLOAD) {
                printf("[BLE] ERRO: tamanho invalido. Primeiros bytes: %02x %02x %02x %02x %02x "
                       "(o app deve mandar [cmd][len 4 bytes LE][PSBT binario], nao base64/texto)\n",
                       s_hdr[0], s_hdr[1], s_hdr[2], s_hdr[3], s_hdr[4]);
                rx_reset(); send_error_now("quadro invalido: use [cmd][len LE][payload binario]"); return;
            }
            s_rx_len = 0;
        }
        size_t k = s_rx_expect - s_rx_len < n ? s_rx_expect - s_rx_len : n;
        memcpy(s_rx + s_rx_len, d, k); s_rx_len += k; d += k; n -= k;
        if (s_rx_len == s_rx_expect) {
            printf("[BLE] quadro completo (%u bytes)\n", (unsigned)s_rx_len);
            if (s_hdr[0] == CMD_READ_MODE && s_rx_len == 0) {
                xSemaphoreTake(s_tx_lock, portMAX_DELAY);
                s_read_mode = s_read_tx != NULL;
                xSemaphoreGive(s_tx_lock);
                if (s_read_mode) printf("[BLE] transporte TX por leitura autenticada\n");
                else send_error_now("transporte por leitura indisponivel");
                rx_reset();
                return;
            }
            // A read-mode PING is a transport handshake. Prepare the complete
            // reply before acknowledging the ATT write, without a worker or UI delay.
            if (s_hdr[0] == CMD_PING && s_rx_len == 0 && s_read_mode) {
                char pong[64];
                int len = snprintf(pong, sizeof(pong), "PokeSigner %s fp=%08" PRIx32,
                                   FW_VERSION, bs_signer_fingerprint());
                int rc = ble_send(RSP_PONG, (const uint8_t *)pong, len);
                ble_release_rx();
                printf("[BLE] PONG preparado: status=%d bytes=%d\n", rc, len);
                return;
            }
            s_busy = 1;
            s_cb(s_hdr[0], s_rx, s_rx_len);
            return;  // extra bytes after a complete frame are dropped
        }
    }
}

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg) {
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint8_t tmp[520];
        uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
        if (len > sizeof(tmp)) { printf("[BLE] escrita grande demais (%u)\n", len); return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN; }
        if (ble_hs_mbuf_to_flat(ctxt->om, tmp, sizeof(tmp), &len)) return BLE_ATT_ERR_UNLIKELY;
        rx_feed(tmp, len);
        return 0;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        xSemaphoreTake(s_tx_lock, portMAX_DELAY);
        int rc = 0;
        if (!s_read_mode) {
            // Reserve only when an authenticated client probes the capability.
            // Legacy clients and constrained boards retain the notify transport.
            if (!s_read_tx) s_read_tx = malloc(READ_TX_CAP);
            if (s_read_tx) rc = os_mbuf_append(ctxt->om, "PSREAD1", 7);
            printf("[BLE] leitura capacidade: status=%d heap=%s\n", rc, s_read_tx ? "ok" : "indisponivel");
        } else if (!s_read_wait_worker) {
            // Return less than one ATT read response to avoid long-read offsets.
            size_t limit = s_mtu > 2 ? s_mtu - 2 : 20;
            if (limit > 512) limit = 512;
            size_t count = s_read_len < limit ? s_read_len : limit;
            if (count) {
                rc = os_mbuf_append(ctxt->om, s_read_tx, count);
                if (!rc) {
                    memmove(s_read_tx, s_read_tx + count, s_read_len - count);
                    s_read_len -= count;
                    memset(s_read_tx + s_read_len, 0, count);
                    if (!s_peer_ready && s_read_len == 0) {
                        s_peer_ready = true;
                        printf("[BLE] resposta lida pelo celular\n");
                        show_link(UI_SECURE);
                    }
                }
            }
        }
        if (rc) printf("[BLE] erro na leitura TX: %d\n", rc);
        xSemaphoreGive(s_tx_lock);
        return rc ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &RX_UUID.u,
                .access_cb = chr_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP |
                         BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &TX_UUID.u,
                .access_cb = chr_access,
                .val_handle = &s_tx_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ |
                         BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN,
            },
            {0}},
    },
    {0}};

int ble_send(uint8_t cmd, const uint8_t *payload, size_t len) {
    uint8_t hdr[5] = {cmd, (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16), (uint8_t)(len >> 24)};
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    if (s_read_mode) {
        int rc = -1;
        if (ble_connected() && READ_TX_CAP - s_read_len >= sizeof(hdr) &&
            len <= READ_TX_CAP - s_read_len - sizeof(hdr)) {
            memcpy(s_read_tx + s_read_len, hdr, sizeof(hdr));
            if (len) memcpy(s_read_tx + s_read_len + sizeof(hdr), payload, len);
            s_read_len += sizeof(hdr) + len;
            // The phone can send the next command as soon as it reads PONG/INFO.
            // Let the worker release the previous request first.
            if (cmd == RSP_PONG || cmd == RSP_INFO) s_read_wait_worker = true;
            rc = 0;
        }
        xSemaphoreGive(s_tx_lock);
        return rc;
    }
    xSemaphoreGive(s_tx_lock);
    size_t total = 5 + len, off = 0;
    while (off < total) {
        if (!ble_connected()) return -1;
        size_t chunk = s_mtu > 3 ? s_mtu - 3 : 20;
        if (chunk > 512) chunk = 512;
        if (chunk > total - off) chunk = total - off;
        uint8_t buf[512];
        for (size_t i = 0; i < chunk; i++) {
            size_t pos = off + i;
            buf[i] = pos < 5 ? hdr[pos] : payload[pos - 5];
        }
        int tries = 0, rc;
        for (;;) {
            struct os_mbuf *om = ble_hs_mbuf_from_flat(buf, chunk);
            rc = om ? ble_gatts_notify_custom(s_conn, s_tx_handle, om) : BLE_HS_ENOMEM;
            if (rc == 0) break;
            if ((rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY) || ++tries > 200) return -1;
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        off += chunk;
    }
    if ((cmd == RSP_PONG || cmd == RSP_INFO) && !s_peer_ready) {
        s_peer_ready = true;
        show_link(UI_SECURE);
    }
    return 0;
}

int ble_set_tx_power(int idx) {
    static const esp_power_level_t LV[5] = {ESP_PWR_LVL_N6, ESP_PWR_LVL_N0, ESP_PWR_LVL_P3, ESP_PWR_LVL_P6, ESP_PWR_LVL_P9};
    static const int DBM[5] = {-6, 0, 3, 6, 9};
    if (idx < 0 || idx > 4) idx = 1;
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT, LV[idx]);
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, LV[idx]);
    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_SCAN, LV[idx]);
    return DBM[idx];
}

int ble_forget_bonds(void) {
    if (!s_synced) return BLE_HS_ENOTSYNCED;
    s_forgetting = true;
    if (ble_gap_adv_active()) ble_gap_adv_stop();
    if (ble_connected()) {
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        for (int i = 0; i < 100 && ble_connected(); i++) vTaskDelay(pdMS_TO_TICKS(20));
    }
    int rc = ble_connected() ? BLE_HS_EBUSY : ble_store_clear();
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    if (!rc) rc = ble_store_util_bonded_peers(peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);
    if (!rc && count) rc = BLE_HS_EBUSY;
    printf("[BLE] apagar pareamentos: status=0x%X, restantes=%d\n", rc, count);
    s_forgetting = false;
    if (!ble_connected() && !s_busy) advertise();
    return rc;
}

static void request_security(uint16_t conn) {
    int rc = ble_gap_security_initiate(conn);
    printf("[BLE] inicio da seguranca: 0x%X\n", rc);
}

static bool has_saved_bond(uint16_t conn) {
    struct ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) != 0) return false;
    const struct ble_store_key_sec key = {.peer_addr = desc.peer_id_addr};
    struct ble_store_value_sec value;
    return ble_store_read_our_sec(&key, &value) == 0 && value.ltk_present;
}

static void reconnect_security(struct ble_npl_event *event) {
    struct ble_gap_conn_desc desc;
    if (ble_connected() && ble_gap_conn_find(s_conn, &desc) == 0 && !desc.sec_state.encrypted) {
        request_security(s_conn);
    }
}

static int gap_event(struct ble_gap_event *ev, void *arg) {
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            s_conn = ev->connect.conn_handle; s_mtu = 23; rx_reset();
            printf("[BLE] conectado\n");
            show_link(UI_CONNECTED);
            reset_read_mode();
            if (s_forgetting) {
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
                break;
            }
            // Signy reads the authenticated TX capability before subscribing.
            // Start encryption immediately for a stored bond, before that read.
            if (has_saved_bond(s_conn)) {
                printf("[BLE] reconexao: restaurando criptografia\n");
                request_security(s_conn);
                break;
            }
#if !CONFIG_PS_TOUCH_UI
            // Give the central a chance to initiate its first bond itself.
            // The peripheral still requests security if the central does not.
            if (ble_npl_callout_reset(&s_reconnect_security, ble_npl_time_ms_to_ticks32(1000)) == 0) break;
#endif
            request_security(s_conn);
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ble_npl_callout_stop(&s_reconnect_security);
        printf("[BLE] desconectado (motivo=0x%X)\n", ev->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE; rx_reset();
        reset_read_mode();
        show_link(UI_ADV);
        if (s_busy) break; // the previous worker must finish before another client connects
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        break;
    case BLE_GAP_EVENT_MTU:
        s_mtu = ev->mtu.value;
        printf("[BLE] MTU=%u\n", (unsigned)s_mtu);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (ev->subscribe.attr_handle == s_tx_handle && ev->subscribe.cur_notify) {
            printf("[BLE] notificacoes ativas (%s)\n",
                   ev->subscribe.reason == BLE_GAP_SUBSCRIBE_REASON_RESTORE ? "restauradas" : "solicitadas");
            if (ble_npl_callout_is_active(&s_reconnect_security)) {
                // Run after the current ATT write handler has sent its response.
                ble_npl_callout_reset(&s_reconnect_security, ble_npl_time_ms_to_ticks32(100));
            }
        }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE: {
        struct ble_gap_conn_desc d;
        if (ev->enc_change.status == 0 && ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0) {
            ble_npl_callout_stop(&s_reconnect_security);
            printf("[BLE] canal cifrado (autenticado=%d, pareado=%d)\n",
                   d.sec_state.authenticated, d.sec_state.bonded);
            show_link(d.sec_state.authenticated ? UI_AUTHENTICATED : UI_CONNECTED);
        } else {
            printf("[BLE] falha na criptografia/pareamento (status=0x%X)\n", ev->enc_change.status);
            show_link(UI_CONNECTED);
        }
        break;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (ev->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP, .passkey = esp_random() % 1000000};
            int rc = ble_sm_inject_io(ev->passkey.conn_handle, &io);
            if (rc) {
                printf("[BLE] codigo de pareamento recusado pelo host (status=0x%X)\n", rc);
                break;
            }
            printf("[BLE] codigo de pareamento solicitado na tela\n");
            const ble_ui_event_t event = {.show_passkey = true, .passkey = io.passkey};
            xQueueOverwrite(s_ui_queue, &event);
            if (!ui_has_display()) printf("[BLE] codigo %06" PRIu32 "\n", io.passkey);
        } else {
            printf("[BLE] acao de pareamento inesperada (%u)\n", ev->passkey.params.action);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc d;
        int rc = ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d);
        if (!rc) rc = ble_store_util_delete_peer(&d.peer_id_addr);
        printf("[BLE] renovar pareamento anterior: status=0x%X\n", rc);
        return rc ? BLE_GAP_REPEAT_PAIRING_IGNORE : BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

static void advertise(void) {
    if (!s_synced || s_forgetting) return;
    struct ble_hs_adv_fields f = {0}, rsp = {0};
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = (ble_uuid128_t *)&SVC_UUID; f.num_uuids128 = 1; f.uuids128_is_complete = 1;
    // short name in the advertisement itself (fits in 31 bytes), full name in the scan response,
    // so the device shows up even in scanners that only listen passively
    static char shortname[12];
    const char *sfx = strchr(s_name, '-');
    snprintf(shortname, sizeof(shortname), "PS-%s", sfx ? sfx + 1 : "");
    f.name = (uint8_t *)shortname; f.name_len = strlen(shortname); f.name_is_complete = 0;
    rsp.name = (uint8_t *)s_name; rsp.name_len = strlen(s_name); rsp.name_is_complete = 1;
    ble_gap_adv_set_fields(&f);
    ble_gap_adv_rsp_set_fields(&rsp);
    struct ble_gap_adv_params p = {.conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN};
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY) printf("[BLE] erro ao anunciar: %d\n", rc);
    else if (!rc) printf("[BLE] anuncio ativo\n");
}

/* ---- diagnostico: o proprio signer procura aparelhos BLE por perto ---- */
#define SCAN_MAX 40
static uint8_t s_seen[SCAN_MAX][6];
static int8_t s_seen_rssi[SCAN_MAX];
static int s_seen_n;
static volatile int s_scanning;

static int scan_event(struct ble_gap_event *ev, void *arg) {
    if (ev->type == BLE_GAP_EVENT_DISC) {
        const uint8_t *a = ev->disc.addr.val;
        for (int i = 0; i < s_seen_n; i++)
            if (!memcmp(s_seen[i], a, 6)) { if (ev->disc.rssi > s_seen_rssi[i]) s_seen_rssi[i] = ev->disc.rssi; return 0; }
        if (s_seen_n < SCAN_MAX) { memcpy(s_seen[s_seen_n], a, 6); s_seen_rssi[s_seen_n++] = ev->disc.rssi; }
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        s_scanning = 0;
    }
    return 0;
}

void ble_scan_test(void) {
    if (ble_connected()) { printf("Desconecte o celular antes do teste.\n"); return; }
    ble_gap_adv_stop();
    s_seen_n = 0; s_scanning = 1;
    struct ble_gap_disc_params dp = {.itvl = 0x50, .window = 0x30, .passive = 1, .filter_duplicates = 0};
    int rc = ble_gap_disc(s_own_addr_type, 6000, &dp, scan_event, NULL);
    if (rc) { printf("[BLE] erro ao iniciar busca: %d\n", rc); s_scanning = 0; advertise(); return; }
    printf("Procurando aparelhos BLE por 6 s...\n");
    while (s_scanning) vTaskDelay(pdMS_TO_TICKS(100));
    int best = -127;
    for (int i = 0; i < s_seen_n; i++) {
        printf("  %02x:%02x:%02x:%02x:%02x:%02x  %d dBm\n", s_seen[i][5], s_seen[i][4], s_seen[i][3],
               s_seen[i][2], s_seen[i][1], s_seen[i][0], s_seen_rssi[i]);
        if (s_seen_rssi[i] > best) best = s_seen_rssi[i];
    }
    printf("Total: %d aparelhos. Sinal mais forte: %d dBm.\n", s_seen_n, s_seen_n ? best : 0);
    if (!s_seen_n) printf("=> O radio nao ouviu nada: provavel problema de antena/hardware desta placa.\n");
    else if (best < -80) printf("=> Recepcao muito fraca mesmo de perto: antena ruim ou placa com defeito.\n");
    else printf("=> O radio recebe bem. Procure no celular pelo endereco acima do signer (comando 'mac').\n");
    advertise();
}

void ble_print_addr(void) {
    uint8_t a[6] = {0};
    ble_hs_id_copy_addr(s_own_addr_type, a, NULL);
    printf("[BLE] endereco do signer: %02X:%02X:%02X:%02X:%02X:%02X (tipo %s)\n", a[5], a[4], a[3], a[2], a[1], a[0],
           s_own_addr_type == BLE_OWN_ADDR_PUBLIC ? "publico" : "aleatorio");
}

static void on_sync(void) {
    s_synced = true;
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    ble_print_addr();
    advertise();
    printf("[BLE] anunciando como \"%s\"\n", s_name);
}

static void on_reset(int reason) {
    s_synced = false;
    printf("[BLE] ERRO: reset do host BLE (%d)\n", reason);
}

static void host_task(void *arg) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_start(const char *name, ble_request_cb cb, ble_request_cb control_cb) {
    s_cb = cb; s_ctrl_cb = control_cb;
    strncpy(s_name, name, sizeof(s_name) - 1);
    if (!s_rx) s_rx = malloc(PROTO_MAX_PAYLOAD);
    if (!s_rx) { printf("[BLE] ERRO: sem memoria para o buffer\n"); return; }
    // Keep LCD transfers off the NimBLE host while Android negotiates security.
    if (!s_ui_queue) {
        s_ui_queue = xQueueCreate(1, sizeof(ble_ui_event_t));
        if (!s_ui_queue) { printf("[BLE] ERRO: sem memoria para a fila da tela\n"); return; }
        if (xTaskCreate(ble_ui_task, "ble_ui", 4096, NULL, 3, NULL) != pdPASS) {
            vQueueDelete(s_ui_queue);
            s_ui_queue = NULL;
            printf("[BLE] ERRO: sem memoria para a tarefa da tela\n");
            return;
        }
    }
    if (!s_tx_lock) s_tx_lock = xSemaphoreCreateMutex();
    if (!s_tx_lock) {
        printf("[BLE] ERRO: sem memoria para transporte TX\n");
        return;
    }
    esp_err_t e = nimble_port_init();
    if (e != ESP_OK) { printf("[BLE] ERRO ao iniciar o Bluetooth: %s\n", esp_err_to_name(e)); return; }
    ble_npl_callout_init(&s_reconnect_security, nimble_port_get_dflt_eventq(), reconnect_security, NULL);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(s_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(s_svcs));
    ble_svc_gap_device_name_set(s_name);
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
}
