// jsmbt: a small Bluetooth host stack for the JoyShockMapper dongle helper. Only what the helper needs, only for
// Realtek RTL8761B dongles (TP-Link UB600, Mercusys MA550H and the like):
//   hci.c      command queue, controller start-up, ACL in and out with flow control
//   realtek.c  Realtek firmware patch (both the old "Realtech" and the new "RTBTCore" file formats)
//   le.c       LE scanning and connecting, L2CAP LE fixed channels, the ATT plumbing a GATT client needs
// These are plain C with no operating system calls. The platform supplies the transport (usb_win.c: WinUSB; libusb
// or Android's USB host API elsewhere), the clock, and the log (main.c).
//
// The Realtek "Realtech" patch format follows Google's Bumble (Apache 2.0), bumble/drivers/rtk.py.
//
// Addresses are kept as HCI carries them: least significant byte first. bt_addr_str() prints them the usual way.

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t bt_addr_t[6];

// ---- From the platform ---------------------------------------------------------------------------------------------
void log_line(const char *format, ...);
void say(const char *key, const char *value);
uint64_t bt_now_ms(void);
int transport_send_command(const uint8_t *packet, int len); // 0 when sent
int transport_send_acl(const uint8_t *packet, int len);
// Intel's bootloader: Secure Send (0xFC09) goes on the bulk OUT pipe, and events may come on bulk IN
void transport_intel_boot(int on);
// A firmware file by name (Intel's ibt-*.sfi / .ddc), malloc'd, or NULL
uint8_t *app_firmware(const char *name, size_t *len);

// ---- Util ---------------------------------------------------------------------------------------------------------
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
const char *bt_addr_str(const bt_addr_t a);                       // "E4:43:CF:8D:F7:3A" (static buffer, 4 in rotation)
const char *bt_addr_str_delim(const bt_addr_t a, char delimiter); // "E4-43-CF-8D-F7-3A"
int bt_addr_parse(const char *text, bt_addr_t out);               // 1 when it is one
static inline int bt_addr_eq(const bt_addr_t a, const bt_addr_t b) { return memcmp(a, b, 6) == 0; }

// ---- HCI ----------------------------------------------------------------------------------------------------------
// Called with the command's status and, for Command Complete, its return parameters (status first); for Command
// Status, ret is NULL.
typedef void (*hci_done_t)(void *ctx, uint8_t status, const uint8_t *ret, int ret_len);
void hci_cmd(uint16_t opcode, const void *params, int len, hci_done_t done, void *ctx);
void hci_event_in(const uint8_t *packet, int len); // whole packets, from the transport
void hci_acl_in(const uint8_t *packet, int len);
// An L2CAP frame (header added here), split to fit the controller's buffers, queued while it has no room
void hci_l2cap_send(uint16_t handle, uint16_t cid, const uint8_t *data, int len);
void hci_poll(void); // command timeouts
void hci_cmd_unanswered(uint16_t opcode, const void *params, int len); // straight out, nothing waited for (Intel Reset)
void hci_abandon(uint16_t opcode);
void hci_disconnect(uint16_t handle, uint8_t reason);
void hci_power_off(void); // drops everything, resets the controller

// Start-up: reset, Realtek firmware when the chip is still on its ROM, reset, then the facts and settings the rest
// needs. done() at the end, from inside hci_event_in().
typedef struct
{
	const uint8_t *firmware; // the Realtek patch file's bytes (kept by the caller until done), or NULL
	size_t firmware_size;
	int intel; // an Intel chip: its firmware is loaded by intel.c, files through app_firmware()
	void (*done)(int ok, const char *why);
} hci_start_t;
void hci_start(const hci_start_t *start);
extern bt_addr_t hci_local_addr;
extern int hci_working;
extern char hci_chip[96]; // "hci=.. revision=.. lmp=.. subversion=.. manufacturer=.."

// Events the stack doesn't take (inquiry and the rest of Classic, later)
void app_hci_event(const uint8_t *packet, int len);

// ---- Realtek ------------------------------------------------------------------------------------------------------
// The patch to download for this ROM version, from a "Realtech" (v1) or "RTBTCore" (v2) file. Freed with free().
uint8_t *realtek_patch(const uint8_t *file, size_t size, uint8_t rom_version, size_t *out_len, char *why, size_t why_size);
int realtek_looks_like_patch(const uint8_t *file, size_t size);

// ---- Intel (intel.c) ----------------------------------------------------------------------------------------------
void intel_start(void (*done)(int ok, const char *why));
void intel_event(const uint8_t *packet, int len); // vendor events (0xFF)
int intel_loading(void);
void intel_poll(void);

// ---- LE -----------------------------------------------------------------------------------------------------------
typedef struct
{
	uint16_t scan_interval, scan_window;
	uint16_t interval_min, interval_max, latency, timeout;
} le_conn_params_t;

// Set for a dongle used for Classic only (a CSR): no LE scanning nor connecting at all
extern int le_off;
// Set for a Barrot chip: it listens for controllers 11.25 ms of every 1.28 s at most, or it never starts an inquiry
extern int page_scan_slow;
void le_scan(int on, int active, uint16_t interval, uint16_t window);
void le_connect(const bt_addr_t addr, uint8_t addr_type, const le_conn_params_t *p);
void le_connect_cancel(void);
void le_update(uint16_t handle, uint16_t min, uint16_t max, uint16_t latency, uint16_t timeout);
void le_meta_event(const uint8_t *packet, int len);
void le_l2cap_in(uint16_t handle, uint16_t cid, const uint8_t *data, int len);
void le_disconnected(uint16_t handle);
void att_send(uint16_t handle, const uint8_t *pdu, int len);

// What the LE side tells the helper (joycon2.c and main.c)
void app_le_advertisement(const bt_addr_t addr, uint8_t addr_type, int8_t rssi, const uint8_t *data, int len);
void app_le_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, uint8_t addr_type, uint16_t interval);
void app_le_updated(uint16_t handle, uint8_t status, uint16_t interval);
// The peripheral asks for other connection parameters. 1: the helper wants its own (filled in) instead
int app_le_param_request(uint16_t handle, uint16_t *min, uint16_t *max, uint16_t *latency, uint16_t *timeout);
void app_le_create_failed(uint8_t status); // LE Create Connection refused outright
void app_disconnected(uint16_t handle, uint8_t reason);
// ATT PDUs for the client: responses, errors, notifications (indications are confirmed here first)
void app_att_in(uint16_t handle, const uint8_t *pdu, int len);

#define ATT_MTU_WANTED 512

int hci_is_le(uint16_t handle);

// ---- Classic (classic.c) ------------------------------------------------------------------------------------------
// Connections, pairing (Secure Simple Pairing, "Just Works": no screen, no keys) with link keys the helper keeps,
// authentication and encryption on every link, and L2CAP basic-mode channels. One link is "secure" once encrypted;
// HID channels only open on a secure link. SDP (PSM 1) opens without.

void classic_start(void); // the settings, sent during hci_start
void classic_event(const uint8_t *packet, int len);
void classic_l2cap_in(uint16_t handle, uint16_t cid, const uint8_t *data, int len);
void classic_disconnected(uint16_t handle);
void classic_poll(void);

void classic_connect(const bt_addr_t addr, uint8_t page_scan_repetition_mode, uint16_t clock_offset);
void classic_connect_cancel(const bt_addr_t addr); // a call still being made
void classic_inquiry(int units_of_1280ms);
void classic_inquiry_cancel(void);
void classic_remote_name(const bt_addr_t addr, uint8_t page_scan_repetition_mode, uint16_t clock_offset);
void classic_page_scan(uint16_t interval, uint16_t window);
void classic_sniff(uint16_t handle, uint16_t min, uint16_t max, uint16_t attempt, uint16_t timeout);
void classic_sniff_exit(uint16_t handle);
void classic_qos(uint16_t handle, uint32_t latency_us); // active mode polled that often; 0 back to normal
int classic_handle_for(const bt_addr_t addr, uint16_t *handle); // 1 when connected

uint16_t l2cap_connect(uint16_t handle, uint16_t psm); // our channel ID, 0 if it can't; app_l2cap_open() follows
void l2cap_send(uint16_t cid, const uint8_t *data, int len);
void l2cap_disconnect(uint16_t cid);

// What Classic tells the helper
int app_classic_accept(const bt_addr_t addr, uint32_t class_of_device); // a call in: take it?
void app_classic_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, int incoming);
void app_classic_secure(uint16_t handle); // encrypted: HID channels may open now
int app_link_key(const bt_addr_t addr, uint8_t key[16]);   // 1 when one is kept
void app_link_key_new(const bt_addr_t addr, const uint8_t key[16], uint8_t type);
void app_link_key_bad(const bt_addr_t addr); // the controller turned it down: pairing again
// A peer opens a channel: 1 take it, 0 refuse. Asked once the link is secure (SDP: at once).
int app_l2cap_request(uint16_t handle, uint16_t psm, uint16_t cid);
void app_l2cap_open(uint16_t cid, uint16_t handle, uint16_t psm, int status); // 0 open, else the reason it isn't
void app_l2cap_data(uint16_t cid, const uint8_t *data, int len);
void app_l2cap_closed(uint16_t cid);
