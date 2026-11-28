// Bluetooth Classic: connections in and out, Secure Simple Pairing ("Just Works", as a host with no screen and no
// keys), authentication and encryption on every link, and L2CAP basic-mode channels over the signalling channel.
// Plain C, no operating system calls.

#include "bt.h"

#include <stdio.h>

#define MAX_ACL 4
#define MAX_CHANNELS 12
#define OUR_MTU 1024
#define SECURE_TIMEOUT_MS 8000 // a link that isn't encrypted by then is dropped
#define CHANNEL_TIMEOUT_MS 6000

static void quiet(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ret, (void)len;
	if (status && ctx)
		log_line("classic: %s: status 0x%02x", (const char *)ctx, status);
}

// ---- Settings -----------------------------------------------------------------------------------------------------

void classic_start(void)
{
	const uint8_t on = 1;
	hci_cmd(0x0C56, &on, 1, quiet, (void *)"simple pairing mode");
	hci_cmd(0x0C7A, &on, 1, quiet, (void *)"secure connections host support"); // as BTstack: P-256 pairing
	const uint8_t inquiry_mode = 2; // results with signal strength and, often, the name
	hci_cmd(0x0C45, &inquiry_mode, 1, quiet, (void *)"inquiry mode");
	const uint8_t cod[3] = { 0x04, 0x01, 0x00 }; // a desktop computer, as controllers expect a host to be
	hci_cmd(0x0C24, cod, 3, quiet, (void *)"class of device");
	uint8_t name[248] = { 0 };
	memcpy(name, "MicroShock dongle", 17);
	hci_cmd(0x0C13, name, sizeof(name), quiet, (void *)"local name");
	// Sniff allowed (Agyro asks for it, and streams far worse refused) and role switch
	const uint8_t policy[2] = { 0x05, 0x00 };
	hci_cmd(0x080F, policy, 2, quiet, (void *)"link policy");
	// Our own calls kept short (2.5 s): while the dongle calls out it can't hear a controller calling in
	uint8_t page_timeout[2];
	wr16(page_timeout, 0x0FA0);
	hci_cmd(0x0C18, page_timeout, 2, quiet, (void *)"page timeout");
	const uint8_t interlaced = 1;
	hci_cmd(0x0C47, &interlaced, 1, quiet, (void *)"page scan type");
	classic_page_scan(0x0012, 0x0012);
	const uint8_t page_scan_only = 0x02; // connectable, not discoverable
	hci_cmd(0x0C1A, &page_scan_only, 1, quiet, (void *)"scan enable");
}

int page_scan_slow;

void classic_page_scan(uint16_t interval, uint16_t window)
{
	uint8_t p[4];
	// A Barrot chip (the UGREEN BT6.0, and the "CSR" clones) listening all of the time never starts an inquiry: it
	// listens as Bluetooth does by default
	if (page_scan_slow && interval < 0x0800)
		interval = 0x0800;
	wr16(p, interval);
	wr16(p + 2, window);
	hci_cmd(0x0C1C, p, 4, quiet, (void *)"page scan activity");
}

static int inquiry_active;

static void inquiry_started(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
	{
		log_line("classic: inquiry: status 0x%02x", status);
		const uint8_t done[3] = { 0x01, 0x01, status }; // as if it had ended, so the scan does
		app_hci_event(done, 3);
		return;
	}
	inquiry_active = 1;
}

void classic_inquiry(int units)
{
	const uint8_t p[5] = { 0x33, 0x8B, 0x9E, (uint8_t)units, 0 }; // general inquiry, no limit on answers
	hci_cmd(0x0401, p, 5, inquiry_started, NULL);
}

void classic_inquiry_cancel(void)
{
	if (!inquiry_active)
		return;
	inquiry_active = 0;
	hci_cmd(0x0402, NULL, 0, NULL, NULL);
	// A cancelled inquiry sends no Inquiry Complete: the scan hears of it as if it had, status 0xFF for "cancelled"
	const uint8_t done[3] = { 0x01, 0x01, 0xFF };
	app_hci_event(done, 3);
}

void classic_remote_name(const bt_addr_t addr, uint8_t psrm, uint16_t clock_offset)
{
	uint8_t p[10];
	memcpy(p, addr, 6);
	p[6] = psrm;
	p[7] = 0;
	wr16(p + 8, clock_offset);
	hci_cmd(0x0419, p, 10, quiet, (void *)"remote name request");
}

void classic_sniff(uint16_t handle, uint16_t min, uint16_t max, uint16_t attempt, uint16_t timeout)
{
	uint8_t p[10];
	wr16(p, handle);
	wr16(p + 2, max);
	wr16(p + 4, min);
	wr16(p + 6, attempt);
	wr16(p + 8, timeout);
	hci_cmd(0x0803, p, 10, quiet, (void *)"sniff mode");
}

// Active mode, polled at least every latency_us: QoS Setup, guaranteed service. Sniff is turned off on the link
// (link policy: role switch only) so it stays active. latency_us 0: sniff allowed again, best effort.
void classic_qos(uint16_t handle, uint32_t latency_us)
{
	uint8_t policy[4];
	wr16(policy, handle);
	wr16(policy + 2, latency_us ? 0x0001 : 0x0005);
	hci_cmd(0x080D, policy, 4, quiet, (void *)"link policy");
	uint8_t p[20];
	wr16(p, handle);
	p[2] = 0;                           // flags
	p[3] = latency_us ? 0x02 : 0x01;    // guaranteed, or best effort
	const uint32_t values[4] = { 0, 0, latency_us ? latency_us : 25000, 0xFFFFFFFF }; // token rate, peak, latency, delay variation
	for (int i = 0; i < 4; ++i)
	{
		p[4 + 4 * i] = (uint8_t)values[i];
		p[5 + 4 * i] = (uint8_t)(values[i] >> 8);
		p[6 + 4 * i] = (uint8_t)(values[i] >> 16);
		p[7 + 4 * i] = (uint8_t)(values[i] >> 24);
	}
	hci_cmd(0x0807, p, 20, quiet, (void *)"QoS setup");
}

void classic_sniff_exit(uint16_t handle)
{
	uint8_t p[2];
	wr16(p, handle);
	hci_cmd(0x0804, p, 2, quiet, (void *)"exit sniff mode");
}

// ---- Links --------------------------------------------------------------------------------------------------------

typedef struct
{
	int used;
	uint16_t handle;
	bt_addr_t addr;
	int incoming;
	int secure;
	int securing;   // authentication asked for: only once a channel other than SDP wants it, as BTstack does
	uint64_t since; // since securing started
	uint8_t next_id; // signalling identifiers
} acl_t;
static acl_t acls[MAX_ACL];

static acl_t *acl_by_handle(uint16_t handle)
{
	for (int i = 0; i < MAX_ACL; ++i)
		if (acls[i].used && acls[i].handle == handle)
			return &acls[i];
	return NULL;
}

int classic_handle_for(const bt_addr_t addr, uint16_t *handle)
{
	for (int i = 0; i < MAX_ACL; ++i)
		if (acls[i].used && bt_addr_eq(acls[i].addr, addr))
		{
			*handle = acls[i].handle;
			return 1;
		}
	return 0;
}

static void connect_status(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ret, (void)len;
	if (!status)
		return;
	// Refused outright: no Connection Complete follows
	bt_addr_t addr;
	memcpy(addr, ctx, 6);
	log_line("classic: calling %s refused (0x%02x)", bt_addr_str(addr), status);
	// "Already exists": an earlier call the chip is still making (given up on our side). Stopped, so the next can go
	if (status == 0x0B)
		classic_connect_cancel(addr);
	app_classic_connected(status, 0, addr, 0);
}

// Stops a call still in progress (Create Connection Cancel). Its Connection Complete then comes with status 0x02;
// an answer of "unknown connection" means there was none
void classic_connect_cancel(const bt_addr_t addr)
{
	log_line("classic: stopping the call to %s", bt_addr_str(addr));
	hci_cmd(0x0408, addr, 6, quiet, (void *)"call cancel");
}

void classic_connect(const bt_addr_t addr, uint8_t psrm, uint16_t clock_offset)
{
	static bt_addr_t calling;
	memcpy(calling, addr, 6);
	// The dongle can't page while it inquires: the scan's inquiry gives way
	classic_inquiry_cancel();
	uint8_t p[13];
	memcpy(p, addr, 6);
	wr16(p + 6, 0xCC18); // DM1, DH1, DM3, DH3, DM5, DH5
	p[8] = psrm;
	p[9] = 0;
	wr16(p + 10, clock_offset ? (uint16_t)(clock_offset | 0x8000) : 0);
	p[12] = 1; // role switch allowed
	hci_cmd(0x0405, p, 13, connect_status, calling);
}

static void make_secure(acl_t *a)
{
	if (a->secure || a->securing)
		return;
	a->securing = 1;
	a->since = bt_now_ms();
	uint8_t p[2];
	wr16(p, a->handle);
	hci_cmd(0x0411, p, 2, quiet, (void *)"authentication request");
}

// ---- L2CAP channels -----------------------------------------------------------------------------------------------

enum
{
	CH_FREE,
	CH_WAIT_SECURE_OUT, // ours: asked for once the link is secure
	CH_WAIT_RESPONSE,   // ours: Connection Request sent
	CH_WAIT_SECURE_IN,  // theirs: answered "pending" until the link is secure
	CH_CONFIG,
	CH_OPEN,
	CH_CLOSING,
};

typedef struct
{
	int state;
	uint16_t handle, psm, local, remote;
	uint8_t their_request_id;
	int our_config_done, their_config_done;
	uint64_t since;
} channel_t;
static channel_t channels[MAX_CHANNELS];
static uint16_t next_cid = 0x0040;

static channel_t *channel_by_local(uint16_t cid)
{
	for (int i = 0; i < MAX_CHANNELS; ++i)
		if (channels[i].state != CH_FREE && channels[i].local == cid)
			return &channels[i];
	return NULL;
}

static channel_t *new_channel(uint16_t handle, uint16_t psm)
{
	for (int i = 0; i < MAX_CHANNELS; ++i)
		if (channels[i].state == CH_FREE)
		{
			channel_t *c = &channels[i];
			memset(c, 0, sizeof(*c));
			c->handle = handle;
			c->psm = psm;
			c->local = next_cid++;
			if (next_cid < 0x0040)
				next_cid = 0x0040;
			c->since = bt_now_ms();
			return c;
		}
	return NULL;
}

// The signalling channel both ways, for the log: what was asked and answered while a channel opens. The first 300
// commands, which covers several connections' setup
static void trace_signal(const char *way, uint16_t handle, uint8_t code, uint8_t id, const uint8_t *data, int len)
{
	static int traced;
	if (traced >= 300)
		return;
	++traced;
	char hex[3 * 12 + 1] = { 0 };
	for (int i = 0; i < len && i < 12; ++i)
		snprintf(hex + 3 * i, 4, "%02x ", data[i]);
	log_line("l2cap: 0x%03x %s code 0x%02x id %u: %s", handle, way, code, id, hex);
}

static void signal(uint16_t handle, uint8_t code, uint8_t id, const uint8_t *data, int len)
{
	trace_signal("out", handle, code, id, data, len);
	uint8_t s[4 + 64];
	s[0] = code;
	s[1] = id;
	wr16(s + 2, (uint16_t)len);
	memcpy(s + 4, data, len);
	hci_l2cap_send(handle, 0x0001, s, 4 + len);
}

static uint8_t new_id(uint16_t handle)
{
	acl_t *a = acl_by_handle(handle);
	if (!a)
		return 1;
	if (++a->next_id == 0)
		a->next_id = 1;
	return a->next_id;
}

static void send_config(channel_t *c)
{
	uint8_t p[8];
	wr16(p, c->remote);
	wr16(p + 2, 0); // flags
	p[4] = 0x01;    // MTU
	p[5] = 2;
	wr16(p + 6, OUR_MTU);
	signal(c->handle, 0x04, new_id(c->handle), p, 8);
}

static void send_connection_request(channel_t *c)
{
	uint8_t p[4];
	wr16(p, c->psm);
	wr16(p + 2, c->local);
	c->state = CH_WAIT_RESPONSE;
	c->since = bt_now_ms();
	signal(c->handle, 0x02, new_id(c->handle), p, 4);
}

static void answer_request(channel_t *c, uint16_t result, uint16_t status)
{
	uint8_t p[8];
	wr16(p, result == 0 || result == 1 ? c->local : 0);
	wr16(p + 2, c->remote);
	wr16(p + 4, result);
	wr16(p + 6, status);
	signal(c->handle, 0x03, c->their_request_id, p, 8);
}

static void channel_failed(channel_t *c, int why)
{
	const uint16_t cid = c->local, handle = c->handle, psm = c->psm;
	c->state = CH_FREE;
	app_l2cap_open(cid, handle, psm, why);
}

static void config_progress(channel_t *c)
{
	if (c->state == CH_CONFIG && c->our_config_done && c->their_config_done)
	{
		c->state = CH_OPEN;
		app_l2cap_open(c->local, c->handle, c->psm, 0);
	}
}

// Their request, now that we can decide it
static void decide_request(channel_t *c)
{
	if (!app_l2cap_request(c->handle, c->psm, c->local))
	{
		answer_request(c, 0x0004, 0); // refused: no resources
		c->state = CH_FREE;
		return;
	}
	answer_request(c, 0x0000, 0);
	c->state = CH_CONFIG;
	c->since = bt_now_ms();
	send_config(c);
}

uint16_t l2cap_connect(uint16_t handle, uint16_t psm)
{
	acl_t *a = acl_by_handle(handle);
	if (!a)
		return 0;
	channel_t *c = new_channel(handle, psm);
	if (!c)
		return 0;
	if (a->secure || psm == 0x0001)
		send_connection_request(c);
	else
	{
		c->state = CH_WAIT_SECURE_OUT;
		make_secure(a);
	}
	return c->local;
}

void l2cap_send(uint16_t cid, const uint8_t *data, int len)
{
	channel_t *c = channel_by_local(cid);
	if (c && c->state == CH_OPEN)
		hci_l2cap_send(c->handle, c->remote, data, len);
}

void l2cap_disconnect(uint16_t cid)
{
	channel_t *c = channel_by_local(cid);
	if (!c)
		return;
	if (c->state == CH_OPEN || c->state == CH_CONFIG)
	{
		uint8_t p[4];
		wr16(p, c->remote);
		wr16(p + 2, c->local);
		c->state = CH_CLOSING;
		c->since = bt_now_ms();
		signal(c->handle, 0x06, new_id(c->handle), p, 4);
		return;
	}
	c->state = CH_FREE;
}

static void signalling_in(uint16_t handle, const uint8_t *d, int len)
{
	// Several commands can share one frame
	while (len >= 4)
	{
		const uint8_t code = d[0], id = d[1];
		const int n = rd16(d + 2);
		if (4 + n > len)
			return;
		const uint8_t *p = d + 4;
		trace_signal("in", handle, code, id, p, n);
		switch (code)
		{
		case 0x02: // Connection Request
		{
			if (n < 4)
				break;
			const uint16_t psm = rd16(p), scid = rd16(p + 2);
			channel_t *c = new_channel(handle, psm);
			if (!c)
			{
				uint8_t r[8] = { 0 };
				wr16(r + 2, scid);
				wr16(r + 4, 0x0004);
				signal(handle, 0x03, id, r, 8);
				break;
			}
			c->remote = scid;
			c->their_request_id = id;
			acl_t *a = acl_by_handle(handle);
			log_line("classic: 0x%03x opens PSM 0x%04x (their channel 0x%04x)", handle, psm, scid);
			if (psm == 0x0001 || (a && a->secure))
				decide_request(c);
			else
			{
				c->state = CH_WAIT_SECURE_IN;
				answer_request(c, 0x0001, 0x0001); // pending: authentication
				if (a)
					make_secure(a);
			}
			break;
		}
		case 0x03: // Connection Response
		{
			if (n < 8)
				break;
			channel_t *c = channel_by_local(rd16(p + 2));
			if (!c || c->state != CH_WAIT_RESPONSE)
				break;
			const uint16_t result = rd16(p + 4);
			if (result == 0x0001)
				break; // pending
			if (result != 0)
			{
				log_line("classic: PSM 0x%04x refused (result 0x%04x)", c->psm, result);
				channel_failed(c, result);
				break;
			}
			c->remote = rd16(p);
			c->state = CH_CONFIG;
			c->since = bt_now_ms();
			send_config(c);
			break;
		}
		case 0x04: // Configuration Request: taken as it comes
		{
			if (n < 4)
				break;
			channel_t *c = channel_by_local(rd16(p));
			if (!c)
			{
				uint8_t r[6] = { 0 };
				wr16(r, 0x0002); // invalid channel
				wr16(r + 2, rd16(p));
				signal(handle, 0x01, id, r, 6);
				break;
			}
			uint8_t r[6];
			wr16(r, c->remote);
			wr16(r + 2, 0);
			wr16(r + 4, 0); // success
			signal(handle, 0x05, id, r, 6);
			if (!(rd16(p + 2) & 1)) // not continued
				c->their_config_done = 1;
			config_progress(c);
			break;
		}
		case 0x05: // Configuration Response
		{
			if (n < 6)
				break;
			channel_t *c = channel_by_local(rd16(p));
			if (!c)
				break;
			if (rd16(p + 4) != 0)
				log_line("classic: PSM 0x%04x configuration answered 0x%04x: going on", c->psm, rd16(p + 4));
			c->our_config_done = 1;
			config_progress(c);
			break;
		}
		case 0x06: // Disconnection Request
		{
			if (n < 4)
				break;
			uint8_t r[4];
			memcpy(r, p, 4);
			signal(handle, 0x07, id, r, 4);
			channel_t *c = channel_by_local(rd16(p));
			if (c)
			{
				const int was_open = c->state == CH_OPEN;
				const uint16_t cid = c->local;
				c->state = CH_FREE;
				if (was_open)
					app_l2cap_closed(cid);
			}
			break;
		}
		case 0x07: // Disconnection Response
		{
			if (n < 4)
				break;
			channel_t *c = channel_by_local(rd16(p + 2));
			if (c && c->state == CH_CLOSING)
			{
				const uint16_t cid = c->local;
				c->state = CH_FREE;
				app_l2cap_closed(cid);
			}
			break;
		}
		case 0x08: // Echo Request
			signal(handle, 0x09, id, p, n < 60 ? n : 60);
			break;
		case 0x0A: // Information Request
		{
			if (n < 2)
				break;
			const uint16_t type = rd16(p);
			uint8_t r[12];
			wr16(r, type);
			if (type == 0x0002) // extended features: fixed channels
			{
				wr16(r + 2, 0);
				r[4] = 0x80, r[5] = r[6] = r[7] = 0;
				signal(handle, 0x0B, id, r, 8);
			}
			else if (type == 0x0003) // fixed channels: signalling only
			{
				wr16(r + 2, 0);
				memset(r + 4, 0, 8);
				r[4] = 0x02;
				signal(handle, 0x0B, id, r, 12);
			}
			else
			{
				wr16(r + 2, 1); // not supported
				signal(handle, 0x0B, id, r, 4);
			}
			break;
		}
		case 0x01: // Command Reject: whatever we asked of them with this ID isn't coming
		case 0x09:
		case 0x0B:
			break;
		default:
		{
			uint8_t r[2] = { 0 }; // not understood
			signal(handle, 0x01, id, r, 2);
			break;
		}
		}
		d += 4 + n;
		len -= 4 + n;
	}
}

void classic_l2cap_in(uint16_t handle, uint16_t cid, const uint8_t *data, int len)
{
	if (cid == 0x0001)
	{
		signalling_in(handle, data, len);
		return;
	}
	channel_t *c = channel_by_local(cid);
	if (c && c->state == CH_OPEN && c->handle == handle)
		app_l2cap_data(cid, data, len);
}

static void link_secure(acl_t *a)
{
	if (a->secure)
		return;
	a->secure = 1;
	log_line("classic: link to %s is encrypted", bt_addr_str(a->addr));
	app_classic_secure(a->handle);
	for (int i = 0; i < MAX_CHANNELS; ++i)
	{
		channel_t *c = &channels[i];
		if (c->handle != a->handle)
			continue;
		if (c->state == CH_WAIT_SECURE_OUT)
			send_connection_request(c);
		else if (c->state == CH_WAIT_SECURE_IN)
			decide_request(c);
	}
}

void classic_disconnected(uint16_t handle)
{
	for (int i = 0; i < MAX_CHANNELS; ++i)
		if (channels[i].state != CH_FREE && channels[i].handle == handle)
		{
			const int state = channels[i].state;
			const uint16_t cid = channels[i].local, psm = channels[i].psm;
			channels[i].state = CH_FREE;
			if (state == CH_OPEN || state == CH_CLOSING)
				app_l2cap_closed(cid);
			else if (state == CH_WAIT_SECURE_OUT || state == CH_WAIT_RESPONSE || state == CH_CONFIG)
				app_l2cap_open(cid, handle, psm, 0x100); // the link went
		}
	acl_t *a = acl_by_handle(handle);
	if (a)
		a->used = 0;
}

void classic_poll(void)
{
	const uint64_t now = bt_now_ms();
	for (int i = 0; i < MAX_ACL; ++i)
		if (acls[i].used && acls[i].securing && !acls[i].secure && now - acls[i].since > SECURE_TIMEOUT_MS)
		{
			log_line("classic: link to %s never got encrypted: dropped", bt_addr_str(acls[i].addr));
			acls[i].since = now;
			hci_disconnect(acls[i].handle, 0x05); // authentication failure
		}
	for (int i = 0; i < MAX_CHANNELS; ++i)
	{
		channel_t *c = &channels[i];
		if ((c->state == CH_WAIT_RESPONSE || c->state == CH_CONFIG) && now - c->since > CHANNEL_TIMEOUT_MS)
		{
			log_line("classic: PSM 0x%04x never opened: given up", c->psm);
			channel_failed(c, 0x101);
		}
		else if (c->state == CH_CLOSING && now - c->since > 2000)
		{
			const uint16_t cid = c->local;
			c->state = CH_FREE;
			app_l2cap_closed(cid);
		}
	}
}

// ---- Events -------------------------------------------------------------------------------------------------------

void classic_event(const uint8_t *e, int len)
{
	bt_addr_t addr;
	switch (e[0])
	{
	case 0x01: // Inquiry Complete
		inquiry_active = 0;
		return;
	case 0x04: // Connection Request
	{
		if (len < 12)
			return;
		memcpy(addr, e + 2, 6);
		const uint32_t cod = e[8] | e[9] << 8 | e[10] << 16;
		uint8_t p[7];
		memcpy(p, addr, 6);
		if (e[11] == 0x01 && app_classic_accept(addr, cod))
		{
			p[6] = 0x00; // we become central: the host runs the link, sniff included
			hci_cmd(0x0409, p, 7, quiet, (void *)"accept connection");
		}
		else
		{
			p[6] = 0x0D; // limited resources
			hci_cmd(0x040A, p, 7, quiet, (void *)"reject connection");
		}
		return;
	}
	case 0x03: // Connection Complete
	{
		if (len < 13 || e[11] != 0x01)
			return;
		const uint8_t status = e[2];
		const uint16_t handle = rd16(e + 3) & 0x0FFF;
		memcpy(addr, e + 5, 6);
		int incoming = 1;
		// Ours if we were calling it: the helper knows; classic.c only tells it
		if (!status)
		{
			acl_t *a = NULL;
			for (int i = 0; i < MAX_ACL && !a; ++i)
				if (!acls[i].used)
					a = &acls[i];
			if (!a)
			{
				hci_disconnect(handle, 0x0D);
				return;
			}
			memset(a, 0, sizeof(*a));
			a->used = 1;
			a->handle = handle;
			memcpy(a->addr, addr, 6);
			a->since = bt_now_ms();
			a->incoming = incoming;
		}
		app_classic_connected(status, handle, addr, -1); // -1: the helper decides whether it called
		return;
	}
	case 0x06: // Authentication Complete
	{
		if (len < 5)
			return;
		acl_t *a = acl_by_handle(rd16(e + 3) & 0x0FFF);
		if (!a)
			return;
		log_line("classic: authentication with %s: status 0x%02x", bt_addr_str(a->addr), e[2]);
		if (e[2] == 0x06) // PIN or key missing: it forgot us. Our key goes, so the next connection pairs again.
		{
			app_link_key_bad(a->addr);
			hci_disconnect(a->handle, 0x05);
			return;
		}
		if (e[2] == 0)
		{
			uint8_t p[3];
			wr16(p, a->handle);
			p[2] = 1;
			hci_cmd(0x0413, p, 3, quiet, (void *)"set encryption");
		}
		return;
	}
	case 0x08: // Encryption Change
	{
		if (len < 6)
			return;
		acl_t *a = acl_by_handle(rd16(e + 3) & 0x0FFF);
		if (a && e[2] == 0 && e[5])
			link_secure(a);
		else if (a)
			log_line("classic: encryption with %s: status 0x%02x, on %u", bt_addr_str(a->addr), e[2], e[5]);
		return;
	}
	case 0x17: // Link Key Request
	{
		if (len < 8)
			return;
		memcpy(addr, e + 2, 6);
		uint8_t key[16];
		if (app_link_key(addr, key))
		{
			uint8_t p[22];
			memcpy(p, addr, 6);
			memcpy(p + 6, key, 16);
			hci_cmd(0x040B, p, 22, quiet, (void *)"link key reply");
			log_line("classic: %s's pairing key asked for: kept", bt_addr_str(addr));
		}
		else
		{
			hci_cmd(0x040C, addr, 6, quiet, (void *)"link key negative reply");
			log_line("classic: %s's pairing key asked for: none kept, pairing", bt_addr_str(addr));
		}
		return;
	}
	case 0x18: // Link Key Notification
		if (len < 25)
			return;
		memcpy(addr, e + 2, 6);
		// Only from a pairing on a link to it: a Barrot chip (the UGREEN BT6.0, the "CSR" clones) also reports
		// leftovers of its own memory, a mostly-empty key for a device it isn't connected to, which would then be
		// called at every start
		{
			uint16_t linked;
			if (!classic_handle_for(addr, &linked))
			{
				log_line("classic: pairing key for %s with no link to it (type %u): ignored", bt_addr_str(addr), e[24]);
				return;
			}
		}
		log_line("classic: new pairing key for %s, type %u", bt_addr_str(addr), e[24]);
		app_link_key_new(addr, e + 8, e[24]);
		return;
	case 0x16: // PIN Code Request: an old controller without Simple Pairing
	{
		if (len < 8)
			return;
		uint8_t p[23] = { 0 };
		memcpy(p, e + 2, 6);
		p[6] = 4;
		memcpy(p + 7, "0000", 4);
		log_line("classic: pin code asked by %s: 0000", bt_addr_str(e + 2));
		hci_cmd(0x040D, p, 23, quiet, (void *)"pin code reply");
		return;
	}
	case 0x31: // IO Capability Request: no screen, no keys; bonding
	{
		if (len < 8)
			return;
		uint8_t p[9];
		memcpy(p, e + 2, 6);
		p[6] = 0x03; // NoInputNoOutput
		p[7] = 0x00; // no out-of-band data
		p[8] = 0x04; // general bonding, no MITM
		hci_cmd(0x042B, p, 9, quiet, (void *)"io capability reply");
		return;
	}
	case 0x32: // IO Capability Response
		if (len >= 11)
			log_line("classic: %s pairs with io capability %u, authentication requirements 0x%02x", bt_addr_str(e + 2), e[8], e[10]);
		return;
	case 0x33: // User Confirmation Request: accepted as it comes
		if (len < 8)
			return;
		log_line("classic: pairing confirmation asked by %s: accepted", bt_addr_str(e + 2));
		hci_cmd(0x042C, e + 2, 6, quiet, (void *)"user confirmation reply");
		return;
	case 0x34: // User Passkey Request: we have no keys
		if (len >= 8)
			hci_cmd(0x042F, e + 2, 6, quiet, (void *)"passkey negative reply");
		return;
	case 0x36: // Simple Pairing Complete
		if (len >= 9)
		{
			log_line("classic: pairing with %s: status 0x%02x", bt_addr_str(e + 3), e[2]);
			if (e[2])
			{
				memcpy(addr, e + 3, 6);
				app_link_key_bad(addr);
			}
		}
		return;
	default:
		return;
	}
}
