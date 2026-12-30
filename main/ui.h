#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "bs_signer.h"

enum { BTN_TIMEOUT = -1, BTN_SHORT = 0, BTN_LONG = 1, BTN_REMOTE = 2, BTN_REJECT = 3 };

// Remote control from the phone (same codes as the BLE commands 0x04..0x07).
void ui_remote_event(uint8_t cmd, const uint8_t *payload, size_t len);
// Informative messages for the phone during a review (e.g. "codigo incorreto").
void ui_set_status_cb(void (*cb)(const char *msg));

// message colors for ui_msg
#define C_WHITE  0
#define C_GREEN  1
#define C_RED    2
#define C_YELLOW 3
#define C_ORANGE 4

void ui_init(uint8_t orientation);
void ui_rotate(uint8_t orientation);
int  ui_has_display(void);

// Waits for a press. BTN_LONG if held >= hold_ms. abort_cb may be NULL.
int  ui_wait_button(int hold_ms, int timeout_ms, int (*abort_cb)(void));
int  ui_home_action(int (*abort_cb)(void));
int  ui_button_down(void);   // any button currently pressed

typedef enum { UI_ADV, UI_CONNECTED, UI_AUTHENTICATED, UI_SECURE, UI_USB } ui_link_t;
void ui_set_identity(const char *name, uint32_t fingerprint);
void ui_idle(ui_link_t link);
void ui_refresh_idle(void);     // redraws idle screen unless a modal screen is up
void ui_passkey(uint32_t code);
void ui_msg(const char *title, const char *l1, const char *l2, uint16_t color);
void ui_seed_words(const char *mnemonic);
// Picker using only the device buttons (tap = next, hold = choose). Returns the chosen index.
// Signed PSBT as a UR crypto-psbt QR (animated if needed) until a button press.
void ui_qr_text(const char *value);
void ui_qr_psbt(const uint8_t *psbt, size_t len, int (*abort_cb)(void));
// Any UR (e.g. "CRYPTO-ACCOUNT") as QR with two side labels, until a button press.
void ui_qr_ur(const char *type, const uint8_t *cbor, size_t len, const char *l1, const char *l2);
int  ui_is_modal(void);
void ui_set_modal(int m);   // keeps BLE status updates off the screen (menus)
int  ui_pick(const char *title, const char *info, const char *const *opts, int n, int start);
int ui_pick_pass_key(const char *value, const char *characters, bool can_append, bool has_text);
int ui_pick_keyboard(const char *title, const char *value, bool numeric, uint32_t enabled);
int ui_pick_setup(const char *const *opts, int n);
int ui_pick_dice(const char *title, const char *info, const char *const *opts, int n);
void ui_celebrate(const char *l1, const char *l2);   // mascot animation after signing   // pages through the words with BOOT

// Paged review. 1 = approved, 0 = rejected, -1 = timeout/abort.
int  ui_review(const bs_psbt_t *p, int timeout_ms, int (*abort_cb)(void), bool remote_code);
