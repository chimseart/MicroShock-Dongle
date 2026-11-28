// LE: scanning, connecting as central, the LE meta events, and the L2CAP LE fixed channels:
//   0x0004 ATT        client PDUs go to the helper; requests the peer makes of us are answered here (we hold no
//                      attributes), indications are confirmed here
//   0x0005 signaling  connection parameter update requests are accepted and applied, unless the helper wants its own
//                      (Joy-Con 2: kept at 7.5 ms, latency 0); anything else is rejected
//   0x0006 SMP        not used: Switch 2 controllers hang up if asked to pair at the Bluetooth level. A request from
//                      the peer is refused with "pairing not supported".

#include "bt.h"

#include <stdio.h>

static void quiet(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ret, (void)len;
	if (status && ctx)
		log_line("le: %s: status 0x%02x", (const char *)ctx, status);
}

// ---- Scanning -----------------------------------------------------------------------------------------------------

int le_off;

void le_scan(int on, int active, uint16_t interval, uint16_t window)
{
	if (le_off)
		return;
	const uint8_t off[2] = { 0, 0 };
	hci_cmd(0x200C, off, 2, NULL, NULL); // refused when already off: no matter
	if (!on)
		return;
	uint8_t params[7];
	params[0] = (uint8_t)(active ? 1 : 0);
	wr16(params + 1, interval);
	wr16(params + 3, window);
	params[5] = 0; // own address: public
	params[6] = 0; // every advertiser
	hci_cmd(0x200B, params, 7, quiet, (void *)"scan parameters");
	const uint8_t enable[2] = { 1, 0 }; // on, duplicates kept (a sleeping controller waking is heard each time)
	hci_cmd(0x200C, enable, 2, quiet, (void *)"scan enable");
}

// ---- Connecting ---------------------------------------------------------------------------------------------------

static void create_done(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
		app_le_create_failed(status);
}

void le_connect(const bt_addr_t addr, uint8_t addr_type, const le_conn_params_t *p)
{
	if (le_off)
	{
		app_le_create_failed(0x0C); // command disallowed: this dongle does Classic only
		return;
	}
	uint8_t c[25];
	wr16(c, p->scan_interval);
	wr16(c + 2, p->scan_window);
	c[4] = 0; // this address, not the accept list
	c[5] = addr_type;
	memcpy(c + 6, addr, 6);
	c[12] = 0; // own address: public
	wr16(c + 13, p->interval_min);
	wr16(c + 15, p->interval_max);
	wr16(c + 17, p->latency);
	wr16(c + 19, p->timeout);
	wr16(c + 21, 0); // connection event length: the controller's choice
	wr16(c + 23, 0);
	hci_cmd(0x200D, c, sizeof(c), create_done, NULL);
}

void le_connect_cancel(void)
{
	hci_cmd(0x200E, NULL, 0, NULL, NULL);
}

void le_update(uint16_t handle, uint16_t min, uint16_t max, uint16_t latency, uint16_t timeout)
{
	uint8_t c[14];
	wr16(c, handle);
	wr16(c + 2, min);
	wr16(c + 4, max);
	wr16(c + 6, latency);
	wr16(c + 8, timeout);
	wr16(c + 10, 0);
	wr16(c + 12, 0);
	hci_cmd(0x2013, c, sizeof(c), quiet, (void *)"connection update");
}

static void set_data_length(uint16_t handle)
{
	uint8_t c[6];
	wr16(c, handle);
	wr16(c + 2, 251);
	wr16(c + 4, 2120);
	hci_cmd(0x2022, c, sizeof(c), quiet, (void *)"data length");
}

// ---- Connections and their ATT MTU --------------------------------------------------------------------------------

#define MAX_LE 8
typedef struct
{
	uint16_t handle;
	int used;
	uint16_t mtu;
} le_link_t;
static le_link_t le_links[MAX_LE];

static le_link_t *le_link(uint16_t handle, int make)
{
	for (int i = 0; i < MAX_LE; ++i)
		if (le_links[i].used && le_links[i].handle == handle)
			return &le_links[i];
	if (!make)
		return NULL;
	for (int i = 0; i < MAX_LE; ++i)
		if (!le_links[i].used)
		{
			le_links[i].used = 1;
			le_links[i].handle = handle;
			le_links[i].mtu = 23;
			return &le_links[i];
		}
	return NULL;
}

void le_disconnected(uint16_t handle)
{
	le_link_t *l = le_link(handle, 0);
	if (l)
		l->used = 0;
}

void le_meta_event(const uint8_t *p, int len)
{
	switch (p[2])
	{
	case 0x01: // Connection Complete
	{
		if (len < 21)
			return;
		const uint8_t status = p[3];
		const uint16_t handle = rd16(p + 4) & 0x0FFF;
		bt_addr_t addr;
		memcpy(addr, p + 8, 6);
		if (!status)
		{
			le_link(handle, 1);
			set_data_length(handle);
		}
		app_le_connected(status, handle, addr, p[7], rd16(p + 14));
		return;
	}
	case 0x02: // Advertising Report: one after another, as controllers send them
	{
		const int n = len >= 4 ? p[3] : 0;
		int at = 4;
		for (int i = 0; i < n && at + 9 <= len; ++i)
		{
			const uint8_t type = p[at + 1];
			bt_addr_t addr;
			memcpy(addr, p + at + 2, 6);
			const int data_len = p[at + 8];
			if (at + 9 + data_len + 1 > len)
				return;
			const int8_t rssi = (int8_t)p[at + 9 + data_len];
			app_le_advertisement(addr, type, rssi, p + at + 9, data_len);
			at += 9 + data_len + 1;
		}
		return;
	}
	case 0x03: // Connection Update Complete
		if (len >= 12)
			log_line("le: 0x%03x parameters now: interval %u, latency %u, timeout %u (status 0x%02x)",
			         rd16(p + 4) & 0x0FFF, rd16(p + 6), rd16(p + 8), rd16(p + 10), p[3]);
		if (len >= 8)
			app_le_updated(rd16(p + 4) & 0x0FFF, p[3], rd16(p + 6));
		return;
	case 0x06: // Remote Connection Parameter Request: taken as asked, unless the helper wants its own
	{
		if (len < 13)
			return;
		const uint16_t handle = rd16(p + 3) & 0x0FFF;
		uint16_t min = rd16(p + 5), max = rd16(p + 7), latency = rd16(p + 9), timeout = rd16(p + 11);
		log_line("le: 0x%03x asks for interval %u-%u, latency %u, timeout %u", handle, min, max, latency, timeout);
		app_le_param_request(handle, &min, &max, &latency, &timeout);
		uint8_t c[14];
		wr16(c, handle);
		wr16(c + 2, min);
		wr16(c + 4, max);
		wr16(c + 6, latency);
		wr16(c + 8, timeout);
		wr16(c + 10, 0);
		wr16(c + 12, 0);
		hci_cmd(0x2020, c, sizeof(c), quiet, (void *)"connection parameter reply");
		return;
	}
	case 0x07: // Data Length Change
		if (len >= 13)
			log_line("le: 0x%03x data length: out %u, in %u bytes", rd16(p + 3) & 0x0FFF, rd16(p + 5), rd16(p + 9));
		return;
	default:
		return;
	}
}

// ---- L2CAP LE -----------------------------------------------------------------------------------------------------

void att_send(uint16_t handle, const uint8_t *pdu, int len)
{
	hci_l2cap_send(handle, 0x0004, pdu, len);
}

static void att_error(uint16_t handle, uint8_t request, uint16_t attribute, uint8_t error)
{
	uint8_t e[5] = { 0x01, request };
	wr16(e + 2, attribute);
	e[4] = error;
	att_send(handle, e, 5);
}

static void att_in(uint16_t handle, const uint8_t *d, int len)
{
	if (len < 1)
		return;
	const uint8_t op = d[0];
	le_link_t *l = le_link(handle, 0);
	switch (op)
	{
	case 0x02: // Exchange MTU Request: theirs and ours, the smaller counts
	{
		const uint16_t theirs = len >= 3 ? rd16(d + 1) : 23;
		uint8_t r[3] = { 0x03 };
		wr16(r + 1, ATT_MTU_WANTED);
		att_send(handle, r, 3);
		if (l)
			l->mtu = theirs < ATT_MTU_WANTED ? theirs : ATT_MTU_WANTED;
		return;
	}
	case 0x04: // Find Information
	case 0x06: // Find By Type Value
	case 0x08: // Read By Type
	case 0x10: // Read By Group Type
		att_error(handle, op, len >= 3 ? rd16(d + 1) : 0, 0x0A); // attribute not found: we have none
		return;
	case 0x0A: // Read
	case 0x0C: // Read Blob
	case 0x12: // Write
	case 0x16: // Prepare Write
		att_error(handle, op, len >= 3 ? rd16(d + 1) : 0, 0x01); // invalid handle
		return;
	case 0x0E: // Read Multiple
	case 0x18: // Execute Write
	case 0x20: // Read Multiple Variable
		att_error(handle, op, 0, 0x06); // not supported
		return;
	case 0x52: // Write Command, Signed Write: nothing to answer
	case 0xD2:
		return;
	case 0x1D: // Indication: confirmed, then handed on like a notification
	{
		const uint8_t confirm = 0x1E;
		att_send(handle, &confirm, 1);
		app_att_in(handle, d, len);
		return;
	}
	case 0x03: // Exchange MTU Response
		if (l && len >= 3)
			l->mtu = rd16(d + 1) < ATT_MTU_WANTED ? rd16(d + 1) : ATT_MTU_WANTED;
		app_att_in(handle, d, len);
		return;
	default:
		app_att_in(handle, d, len);
		return;
	}
}

static void signaling_in(uint16_t handle, const uint8_t *d, int len)
{
	if (len < 4)
		return;
	const uint8_t code = d[0], id = d[1];
	if (code == 0x12 && len >= 12) // Connection Parameter Update Request
	{
		uint16_t min = rd16(d + 4), max = rd16(d + 6), latency = rd16(d + 8), timeout = rd16(d + 10);
		log_line("le: 0x%03x asks (L2CAP) for interval %u-%u, latency %u, timeout %u", handle, min, max, latency, timeout);
		const int ours = app_le_param_request(handle, &min, &max, &latency, &timeout);
		uint8_t r[6] = { 0x13, id };
		wr16(r + 2, 2);
		wr16(r + 4, ours ? 1 : 0); // rejected (we keep ours) or accepted
		hci_l2cap_send(handle, 0x0005, r, 6);
		if (!ours)
			le_update(handle, min, max, latency, timeout);
		return;
	}
	if (code == 0x01 || code == 0x13 || (code & 1)) // rejects and responses: nothing asked of us
		return;
	uint8_t reject[6] = { 0x01, id };
	wr16(reject + 2, 2);
	wr16(reject + 4, 0); // command not understood
	hci_l2cap_send(handle, 0x0005, reject, 6);
}

static void smp_in(uint16_t handle, const uint8_t *d, int len)
{
	if (len < 1)
		return;
	log_line("le: 0x%03x asks to pair (SMP 0x%02x): refused", handle, d[0]);
	if (d[0] == 0x01 || d[0] == 0x0B) // Pairing Request, Security Request
	{
		const uint8_t failed[2] = { 0x05, 0x05 }; // Pairing Failed: pairing not supported
		hci_l2cap_send(handle, 0x0006, failed, 2);
	}
}

void le_l2cap_in(uint16_t handle, uint16_t cid, const uint8_t *data, int len)
{
	switch (cid)
	{
	case 0x0004:
		att_in(handle, data, len);
		return;
	case 0x0005:
		signaling_in(handle, data, len);
		return;
	case 0x0006:
		smp_in(handle, data, len);
		return;
	default:
		return;
	}
}
