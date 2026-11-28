#pragma once
#include "bt.h"

void hid_init(const char *controllers_folder, const char *pairings_folder);
void hid_ready(void);
int hid_command(const char *line); // 1 when it was its own
void hid_poll(void);
void hid_close(void);
int hid_connected(void);
void hid_event(const uint8_t *packet, int len); // HCI events the stack passes on: mode change, names
void hid_disconnected(uint16_t handle, uint8_t reason);
