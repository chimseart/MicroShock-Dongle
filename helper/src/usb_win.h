// WinUSB transport (Windows only). Implements transport_send_command / transport_send_acl from bt.h.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>

// filter: part of the device path to insist on (one dongle of several), or NULL. 0 when open.
int usb_open(uint16_t vendor, uint16_t product, const char *filter);
void usb_close(void);
// The wait handles: the oldest read on the event pipe (0) and on the ACL pipe (1). When one is signalled,
// usb_service() takes what came, hands whole packets to hci_event_in() / hci_acl_in(), and reads again.
// Returns 0 when the dongle is gone.
HANDLE usb_wait_handle(int pipe);
int usb_service(int pipe);
