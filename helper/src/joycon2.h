#pragma once
#include "bt.h"

void joycon2_init(const char *controllers_folder);
void joycon2_ready(void);
// Its Nintendo advertisement: 1 if it's a Switch 2 controller (name filled in), 0 if not
int joycon2_advertisement(const bt_addr_t addr, uint8_t addr_type, const uint8_t *data, int len, char *name, size_t name_size);
int joycon2_command(const char *line); // 1 when the command was its own
void joycon2_poll(void);
void joycon2_close(void);
void joycon2_scan_owner(int mainc); // main.c's discovery scan starts (1) or ends (0)
void joycon2_listen(void);
int joycon2_owns(uint16_t handle);
void joycon2_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, uint16_t interval);
void joycon2_create_failed(uint8_t status);
void joycon2_updated(uint16_t handle, uint8_t status, uint16_t interval);
int joycon2_param_request(uint16_t handle, uint16_t *min, uint16_t *max, uint16_t *latency, uint16_t *timeout);
void joycon2_disconnected(uint16_t handle, uint8_t reason);
void joycon2_att(uint16_t handle, const uint8_t *pdu, int len);
