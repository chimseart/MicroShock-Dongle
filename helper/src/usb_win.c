// WinUSB transport for a Bluetooth dongle (the USB Bluetooth class: interface 0 has an interrupt IN pipe for HCI
// events, a bulk IN and a bulk OUT pipe for ACL data; HCI commands go as class requests on the control pipe).
//
// Several reads stay queued on each IN pipe, each one USB packet long, so whatever the dongle sends is taken at once.
// Packets are put back together here by their HCI headers.

#include "bt.h"
#include "usb_win.h"

#include <initguid.h>
#include <setupapi.h>
#include <usbiodef.h>
#include <winusb.h>

#include <stdio.h>
#include <stdlib.h>

#define READS 8 // queued on each IN pipe

typedef struct
{
	UCHAR id;
	USHORT max_packet;
	OVERLAPPED ov[READS];
	uint8_t *buf[READS];
	int next; // the oldest read: they finish in the order they were queued
	uint8_t pending[2048 + 8];
	int have;
} pipe_t;

static HANDLE file = INVALID_HANDLE_VALUE;
static WINUSB_INTERFACE_HANDLE usb;
static pipe_t pipes[2]; // 0: events (interrupt), 1: ACL (bulk)
static UCHAR bulk_out;
static OVERLAPPED write_ov;

static int queue_read(pipe_t *p, int i)
{
	ResetEvent(p->ov[i].hEvent);
	if (WinUsb_ReadPipe(usb, p->id, p->buf[i], p->max_packet, NULL, &p->ov[i]))
		return 1;
	return GetLastError() == ERROR_IO_PENDING;
}

int usb_open(uint16_t vendor, uint16_t product, const char *filter)
{
	char want[32];
	snprintf(want, sizeof(want), "vid_%04x&pid_%04x", vendor, product);
	HDEVINFO set = SetupDiGetClassDevsA(&GUID_DEVINTERFACE_USB_DEVICE, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
	if (set == INVALID_HANDLE_VALUE)
		return -1;
	SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
	int result = -2;
	for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &GUID_DEVINTERFACE_USB_DEVICE, i, &iface); ++i)
	{
		char storage[1024];
		SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)storage;
		detail->cbSize = sizeof(*detail);
		if (!SetupDiGetDeviceInterfaceDetailA(set, &iface, detail, sizeof(storage), NULL, NULL))
			continue;
		char path[1024];
		snprintf(path, sizeof(path), "%s", detail->DevicePath);
		_strlwr(path);
		if (!strstr(path, want))
			continue;
		if (filter && filter[0])
		{
			char f[512];
			snprintf(f, sizeof(f), "%s", filter);
			_strlwr(f);
			if (!strstr(path, f))
				continue;
		}
		file = CreateFileA(detail->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
		  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
		if (file == INVALID_HANDLE_VALUE)
		{
			log_line("usb: couldn't open %s (error %lu)", detail->DevicePath, GetLastError());
			result = -3;
			continue;
		}
		if (!WinUsb_Initialize(file, &usb))
		{
			log_line("usb: WinUsb_Initialize failed (error %lu): not on WinUSB?", GetLastError());
			CloseHandle(file);
			file = INVALID_HANDLE_VALUE;
			result = -4;
			continue;
		}
		log_line("usb: opened %s", detail->DevicePath);
		result = 0;
		break;
	}
	SetupDiDestroyDeviceInfoList(set);
	if (result)
		return result;

	USB_INTERFACE_DESCRIPTOR desc;
	if (!WinUsb_QueryInterfaceSettings(usb, 0, &desc))
	{
		usb_close();
		return -5;
	}
	for (UCHAR i = 0; i < desc.bNumEndpoints; ++i)
	{
		WINUSB_PIPE_INFORMATION info;
		if (!WinUsb_QueryPipe(usb, 0, i, &info))
			continue;
		const int in = (info.PipeId & 0x80) != 0;
		if (info.PipeType == UsbdPipeTypeInterrupt && in)
			pipes[0].id = info.PipeId, pipes[0].max_packet = info.MaximumPacketSize;
		else if (info.PipeType == UsbdPipeTypeBulk && in)
			pipes[1].id = info.PipeId, pipes[1].max_packet = info.MaximumPacketSize;
		else if (info.PipeType == UsbdPipeTypeBulk)
			bulk_out = info.PipeId;
	}
	if (!pipes[0].id || !pipes[1].id || !bulk_out)
	{
		log_line("usb: not a Bluetooth dongle's pipes");
		usb_close();
		return -6;
	}
	log_line("usb: events on 0x%02x (%u), ACL in 0x%02x (%u), out 0x%02x", pipes[0].id, pipes[0].max_packet, pipes[1].id, pipes[1].max_packet, bulk_out);
	write_ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
	for (int p = 0; p < 2; ++p)
	{
		WinUsb_FlushPipe(usb, pipes[p].id);
		for (int i = 0; i < READS; ++i)
		{
			pipes[p].ov[i].hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
			pipes[p].buf[i] = malloc(pipes[p].max_packet);
			if (!queue_read(&pipes[p], i))
			{
				log_line("usb: couldn't read pipe 0x%02x (error %lu)", pipes[p].id, GetLastError());
				usb_close();
				return -7;
			}
		}
	}
	return 0;
}

void usb_close(void)
{
	if (usb)
	{
		for (int p = 0; p < 2; ++p)
			if (pipes[p].id)
				WinUsb_AbortPipe(usb, pipes[p].id);
		WinUsb_Free(usb);
	}
	usb = NULL;
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
	file = INVALID_HANDLE_VALUE;
}

static int wait_write(BOOL started)
{
	if (!started && GetLastError() != ERROR_IO_PENDING)
		return -1;
	DWORD done = 0;
	return GetOverlappedResult(file, &write_ov, &done, TRUE) ? 0 : -1;
}

// Intel's bootloader: Secure Send goes on the bulk OUT pipe, events come on bulk IN as well as on the interrupt pipe
static int intel_boot;

void transport_intel_boot(int on)
{
	if (intel_boot != on)
		log_line("usb: Intel boot mode %s", on ? "on" : "off");
	intel_boot = on;
}

int transport_send_command(const uint8_t *packet, int len)
{
	if (!usb)
		return -1;
	if (intel_boot && len >= 2 && rd16(packet) == 0xFC09)
		return transport_send_acl(packet, len);
	WINUSB_SETUP_PACKET setup = { 0x20, 0, 0, 0, (USHORT)len }; // class request to the interface
	ULONG sent = 0;
	ResetEvent(write_ov.hEvent);
	return wait_write(WinUsb_ControlTransfer(usb, setup, (PUCHAR)packet, len, &sent, &write_ov));
}

int transport_send_acl(const uint8_t *packet, int len)
{
	if (!usb)
		return -1;
	ULONG sent = 0;
	ResetEvent(write_ov.hEvent);
	return wait_write(WinUsb_WritePipe(usb, bulk_out, (PUCHAR)packet, len, &sent, &write_ov));
}

HANDLE usb_wait_handle(int pipe)
{
	return pipes[pipe].ov[pipes[pipe].next].hEvent;
}

// Whole packets out of what has come so far
static void deliver(int pipe)
{
	pipe_t *p = &pipes[pipe];
	const int events = pipe == 0 || intel_boot;
	for (;;)
	{
		int need;
		if (events)
			need = p->have >= 2 ? 2 + p->pending[1] : -1;
		else
			need = p->have >= 4 ? 4 + rd16(p->pending + 2) : -1;
		if (need < 0 || p->have < need)
		{
			if (need > (int)sizeof(p->pending))
			{
				log_line("usb: packet too long on pipe %d (%d), dropped", pipe, need);
				p->have = 0;
			}
			return;
		}
		if (events)
			hci_event_in(p->pending, need);
		else
			hci_acl_in(p->pending, need);
		memmove(p->pending, p->pending + need, p->have - need);
		p->have -= need;
	}
}

int usb_service(int pipe)
{
	pipe_t *p = &pipes[pipe];
	while (WaitForSingleObject(p->ov[p->next].hEvent, 0) == WAIT_OBJECT_0)
	{
		const int i = p->next;
		DWORD got = 0;
		if (!GetOverlappedResult(file, &p->ov[i], &got, FALSE))
		{
			const DWORD error = GetLastError();
			log_line("usb: read on pipe 0x%02x failed (error %lu)", p->id, error);
			return 0;
		}
		if (got && p->have + (int)got <= (int)sizeof(p->pending))
		{
			memcpy(p->pending + p->have, p->buf[i], got);
			p->have += got;
		}
		p->next = (i + 1) % READS;
		if (!queue_read(p, i))
		{
			log_line("usb: couldn't read pipe 0x%02x again (error %lu)", p->id, GetLastError());
			return 0;
		}
		deliver(pipe);
		// An event ends with a packet shorter than the pipe's: what's left of one then was cut short by the chip (a
		// Barrot does that to some LE events). Dropped, or the next event would be read as its rest and every one after
		// it misread, answers to commands among them
		if (pipe == 0 && !intel_boot && got < p->max_packet && p->have > 0)
		{
			static unsigned dropped;
			if (dropped++ < 20)
			{
				char hex[3 * 16 + 1] = { 0 };
				for (int b = 0; b < p->have && b < 16; ++b)
					snprintf(hex + 3 * b, 4, "%02x ", p->pending[b]);
				log_line("usb: event cut short (%d of %d bytes), dropped: %s", p->have, p->have >= 2 ? 2 + p->pending[1] : -1, hex);
			}
			p->have = 0;
		}
	}
	return 1;
}
