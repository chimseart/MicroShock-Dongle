// HCI: commands one at a time (each waits for its Command Complete or Command Status), the controller's start-up
// with the Realtek patch, ACL data both ways with the controller's flow control, and L2CAP reassembly.

#include "bt.h"

#include <stdio.h>
#include <stdlib.h>

// ---- Util ---------------------------------------------------------------------------------------------------------

const char *bt_addr_str_delim(const bt_addr_t a, char d)
{
	static char text[4][18];
	static int next;
	char *t = text[next++ & 3];
	snprintf(t, 18, "%02X%c%02X%c%02X%c%02X%c%02X%c%02X", a[5], d, a[4], d, a[3], d, a[2], d, a[1], d, a[0]);
	return t;
}

const char *bt_addr_str(const bt_addr_t a)
{
	return bt_addr_str_delim(a, ':');
}

int bt_addr_parse(const char *text, bt_addr_t out)
{
	unsigned v[6];
	char s[5];
	if (!text || sscanf(text, "%2x%c%2x%c%2x%c%2x%c%2x%c%2x", &v[0], &s[0], &v[1], &s[1], &v[2], &s[2], &v[3], &s[3], &v[4], &s[4], &v[5]) != 11)
		return 0;
	for (int i = 0; i < 5; ++i)
		if (s[i] != ':' && s[i] != '-')
			return 0;
	for (int i = 0; i < 6; ++i)
		out[5 - i] = (uint8_t)v[i];
	return 1;
}

// ---- Commands -----------------------------------------------------------------------------------------------------

#define COMMAND_TIMEOUT_MS 3000
#define MAX_QUEUED 96

typedef struct
{
	uint16_t opcode;
	uint8_t len;
	uint8_t params[255];
	hci_done_t done;
	void *ctx;
} command_t;

static command_t queue[MAX_QUEUED];
static int queue_head, queue_count;
static command_t inflight;
static int busy;
static uint64_t sent_at;
static int credits = 1;

static void pump_commands(void)
{
	while (!busy && credits > 0 && queue_count)
	{
		inflight = queue[queue_head];
		queue_head = (queue_head + 1) % MAX_QUEUED;
		--queue_count;
		uint8_t packet[3 + 255];
		wr16(packet, inflight.opcode);
		packet[2] = inflight.len;
		memcpy(packet + 3, inflight.params, inflight.len);
		if (transport_send_command(packet, 3 + inflight.len) != 0)
		{
			log_line("hci: couldn't send command 0x%04x", inflight.opcode);
			if (inflight.done)
				inflight.done(inflight.ctx, 0xFF, NULL, 0);
			continue;
		}
		busy = 1;
		--credits;
		sent_at = bt_now_ms();
	}
}

void hci_cmd(uint16_t opcode, const void *params, int len, hci_done_t done, void *ctx)
{
	if (queue_count == MAX_QUEUED || len > 255)
	{
		log_line("hci: command 0x%04x dropped (queue full)", opcode);
		if (done)
			done(ctx, 0xFF, NULL, 0);
		return;
	}
	command_t *c = &queue[(queue_head + queue_count++) % MAX_QUEUED];
	c->opcode = opcode;
	c->len = (uint8_t)len;
	if (len)
		memcpy(c->params, params, len);
	c->done = done;
	c->ctx = ctx;
	pump_commands();
}

static void command_finished(uint16_t opcode, uint8_t status, const uint8_t *ret, int ret_len)
{
	if (!busy || opcode != inflight.opcode)
	{
		if (opcode)
			log_line("hci: answer to 0x%04x, which isn't in flight", opcode);
		return;
	}
	busy = 0;
	const command_t c = inflight;
	if (c.done)
		c.done(c.ctx, status, ret, ret_len);
}

// ---- ACL out ------------------------------------------------------------------------------------------------------

#define MAX_HANDLES 8

typedef struct
{
	uint16_t handle;
	int used;
	int le;        // an LE link (else Classic): which of the controller's buffers it uses
	int in_flight; // packets the controller hasn't said are done
	uint8_t rx[2048 + 4];
	int rx_have, rx_want;
} link_t;
static link_t links[MAX_HANDLES];

// The controller's buffers: Classic ACL, and LE's own (when it has none of its own, LE shares Classic's)
typedef struct
{
	uint16_t len, num;
	int credits;
} pool_t;
static pool_t classic_pool = { 27, 1, 0 }, le_pool = { 27, 1, 0 };
static int le_shares;

static pool_t *pool_of(const link_t *l)
{
	return l->le && !le_shares ? &le_pool : &classic_pool;
}

typedef struct packet_s
{
	struct packet_s *next;
	uint16_t handle;
	int len;
	uint8_t data[4 + 1024]; // header and up to the controller's buffer size (allocated to fit)
} packet_t;
static packet_t *out_head, *out_tail;

static link_t *link_for(uint16_t handle, int make, int le)
{
	for (int i = 0; i < MAX_HANDLES; ++i)
		if (links[i].used && links[i].handle == handle)
			return &links[i];
	if (!make)
		return NULL;
	for (int i = 0; i < MAX_HANDLES; ++i)
		if (!links[i].used)
		{
			memset(&links[i], 0, sizeof(links[i]));
			links[i].used = 1;
			links[i].handle = handle;
			links[i].le = le;
			return &links[i];
		}
	return NULL;
}

int hci_is_le(uint16_t handle)
{
	const link_t *l = link_for(handle, 0, 0);
	return l && l->le;
}

// In order, each packet when its pool has room: a packet waiting for a full pool holds back the ones behind it, so
// one link's frames never pass each other
static void pump_acl(void)
{
	while (out_head)
	{
		packet_t *p = out_head;
		link_t *l = link_for(p->handle, 0, 0);
		if (l)
		{
			pool_t *pool = pool_of(l);
			if (pool->credits <= 0)
				return;
			if (transport_send_acl(p->data, p->len) == 0)
			{
				--pool->credits;
				++l->in_flight;
			}
			else
				log_line("hci: couldn't send ACL to 0x%03x", p->handle);
		}
		out_head = p->next;
		if (!out_head)
			out_tail = NULL;
		free(p);
	}
}

void hci_l2cap_send(uint16_t handle, uint16_t cid, const uint8_t *data, int len)
{
	const link_t *l = link_for(handle, 0, 0);
	if (!l)
		return;
	const uint16_t acl_len = pool_of(l)->len;
	// First packet: LE uses "first non-flushable", Classic "first automatically flushable"
	const uint16_t first = l->le ? 0x0000 : 0x2000;
	const int total = 4 + len;
	uint8_t *frame = malloc(total);
	if (!frame)
		return;
	wr16(frame, (uint16_t)len);
	wr16(frame + 2, cid);
	memcpy(frame + 4, data, len);
	for (int at = 0; at < total;)
	{
		const int n = total - at < acl_len ? total - at : acl_len;
		packet_t *p = malloc(offsetof(packet_t, data) + 4 + n);
		if (!p)
			break;
		p->next = NULL;
		p->handle = handle;
		p->len = 4 + n;
		wr16(p->data, (uint16_t)(handle | (at == 0 ? first : 0x1000)));
		wr16(p->data + 2, (uint16_t)n);
		memcpy(p->data + 4, frame + at, n);
		if (out_tail)
			out_tail->next = p;
		else
			out_head = p;
		out_tail = p;
		at += n;
	}
	free(frame);
	pump_acl();
}

static void link_gone(uint16_t handle)
{
	link_t *l = link_for(handle, 0, 0);
	if (l)
	{
		pool_of(l)->credits += l->in_flight; // the controller drops them with the connection
		l->used = 0;
	}
	packet_t **pp = &out_head;
	out_tail = NULL;
	while (*pp)
	{
		if ((*pp)->handle == handle)
		{
			packet_t *gone = *pp;
			*pp = gone->next;
			free(gone);
			continue;
		}
		out_tail = *pp;
		pp = &(*pp)->next;
	}
}

// ---- ACL in -------------------------------------------------------------------------------------------------------

void hci_acl_in(const uint8_t *packet, int len)
{
	if (len < 4)
		return;
	const uint16_t handle = rd16(packet) & 0x0FFF;
	const int pb = (rd16(packet) >> 12) & 3;
	const int n = rd16(packet + 2);
	if (4 + n > len)
		return;
	link_t *l = link_for(handle, 0, 0);
	if (!l)
		return;
	const uint8_t *d = packet + 4;
	if (pb != 0x01) // a start
	{
		if (n < 4)
			return;
		l->rx_want = 4 + rd16(d);
		l->rx_have = 0;
		if (l->rx_want > (int)sizeof(l->rx))
		{
			log_line("hci: L2CAP frame of %d bytes from 0x%03x, too long", l->rx_want, handle);
			l->rx_want = 0;
			return;
		}
	}
	else if (!l->rx_want)
		return;
	if (l->rx_have + n > l->rx_want)
	{
		l->rx_want = 0;
		return;
	}
	memcpy(l->rx + l->rx_have, d, n);
	l->rx_have += n;
	if (l->rx_have == l->rx_want)
	{
		l->rx_want = 0;
		if (l->le)
			le_l2cap_in(handle, rd16(l->rx + 2), l->rx + 4, l->rx_have - 4);
		else
			classic_l2cap_in(handle, rd16(l->rx + 2), l->rx + 4, l->rx_have - 4);
	}
}

// ---- Start-up -----------------------------------------------------------------------------------------------------

bt_addr_t hci_local_addr;
int hci_working;
char hci_chip[96];

static hci_start_t start;
static uint8_t *patch;
static size_t patch_len, patch_at;
static int patch_index;

static void fail(const char *why)
{
	free(patch);
	patch = NULL;
	if (start.done)
		start.done(0, why);
}

#define FAIL(why)   \
	do              \
	{               \
		fail(why);  \
		return;     \
	} while (0)

#define OP_RESET 0x0C03
#define OP_SET_EVENT_MASK 0x0C01
#define OP_WRITE_LE_HOST_SUPPORT 0x0C6D
#define OP_READ_LOCAL_VERSION 0x1001
#define OP_READ_BUFFER_SIZE 0x1005
#define OP_READ_BD_ADDR 0x1009
#define OP_LE_SET_EVENT_MASK 0x2001
#define OP_LE_READ_BUFFER_SIZE 0x2002
#define OP_LE_WRITE_SUGGESTED_DATA_LENGTH 0x2024
#define OP_RTK_READ_ROM_VERSION 0xFC6D
#define OP_RTK_DOWNLOAD 0xFC20
#define FRAGMENT 252

static void after_reset_2(void *, uint8_t, const uint8_t *, int);
static void got_version_1(void *, uint8_t, const uint8_t *, int);
static void after_reset_1(void *, uint8_t, const uint8_t *, int);
static int intel_rebooted;
static uint64_t intel_retry_at;

static void intel_loaded(int ok, const char *why)
{
	if (!ok)
		FAIL(why);
	hci_cmd(OP_RESET, NULL, 0, after_reset_2, NULL); // then as after a Realtek patch
}

static void after_reset_1(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (start.intel)
	{
		// Intel: 0 running, 0x01 "unknown command" in its bootloader. Its own loader takes it from here.
		if (status == 0xFE && !intel_rebooted)
		{
			// Silent: stuck part-way through a download. Back to its bootloader (as Bumble's reboot_bootloader), then
			// from the start.
			intel_rebooted = 1;
			log_line("intel: the chip doesn't answer: rebooting it to its bootloader");
			const uint8_t reboot[8] = { 0x01, 0x01, 0x01, 0x00, 0, 0, 0, 0 };
			hci_cmd_unanswered(0xFC01, reboot, 8);
			intel_retry_at = bt_now_ms() + 1500;
			return;
		}
		if (status && status != 0x01)
			FAIL("the chip didn't take a reset");
		intel_start(intel_loaded);
		return;
	}
	if (status == 0x01)
		FAIL("the chip doesn't know HCI Reset: it's in its bootloader and needs its firmware loaded");
	// Unanswered: a helper that ended without a reset (killed, or MicroShock closing mid-scan) can leave the dongle still
	// sending events, the first of them cut in half, and the reset's answer gets lost behind them. The next tries find
	// the pipe drained, and a reset stops the scan that was sending them.
	static int reset_tries;
	if (status == 0xFE && reset_tries < 2)
	{
		++reset_tries;
		log_line("hci: no answer to the reset: trying again (%d)", reset_tries);
		hci_cmd(OP_RESET, NULL, 0, after_reset_1, NULL);
		return;
	}
	if (status)
		FAIL("the dongle didn't take a reset");
	hci_cmd(OP_READ_LOCAL_VERSION, NULL, 0, got_version_1, NULL);
}

static void send_fragment(void);

static void fragment_done(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
	{
		char why[64];
		snprintf(why, sizeof(why), "firmware download refused at fragment %d (0x%02x)", patch_index, status);
		FAIL(why);
	}
	if (patch_at >= patch_len)
	{
		log_line("realtek: firmware downloaded, %d fragments", patch_index);
		free(patch);
		patch = NULL;
		hci_cmd(OP_RESET, NULL, 0, after_reset_2, NULL);
		return;
	}
	send_fragment();
}

static void send_fragment(void)
{
	uint8_t params[1 + FRAGMENT];
	const size_t n = patch_len - patch_at < FRAGMENT ? patch_len - patch_at : FRAGMENT;
	int index = patch_index++;
	if (index > 0x7F)
		index = (index & 0x7F) + 1;
	if (patch_at + n >= patch_len)
		index |= 0x80; // the last one
	params[0] = (uint8_t)index;
	memcpy(params + 1, patch + patch_at, n);
	patch_at += n;
	hci_cmd(OP_RTK_DOWNLOAD, params, (int)(1 + n), fragment_done, NULL);
}

static void got_rom(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || len < 2)
		FAIL("the dongle didn't say its ROM version");
	char why[96];
	patch = realtek_patch(start.firmware, start.firmware_size, ret[1], &patch_len, why, sizeof(why));
	if (!patch)
		FAIL(why);
	log_line("realtek: ROM version %u, patch of %u bytes", ret[1], (unsigned)patch_len);
	patch_at = 0;
	patch_index = 0;
	send_fragment();
}

static void got_version_1(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || len < 9)
		FAIL("the dongle didn't say its version");
	const uint16_t hci_revision = rd16(ret + 2), lmp_subversion = rd16(ret + 7);
	log_line("hci: before the patch: hci %u revision 0x%04x lmp subversion 0x%04x manufacturer 0x%04x", ret[1], hci_revision, lmp_subversion, rd16(ret + 5));
	// Barrot (0x08E7), and the "CSR" clones that say 0x000A (Barrot inside): no inquiry while it listens for
	// controllers all of the time. Known before the settings go out (classic_start)
	if (rd16(ret + 5) == 0x08E7 || rd16(ret + 5) == 0x000A)
	{
		page_scan_slow = 1;
		log_line("hci: a Barrot or CSR chip: it listens for controllers 11.25 ms of every 1.28 s");
	}
	// The RTL8761B says 0x8761 while it runs from ROM; once patched it says the patch's own number
	if (lmp_subversion == 0x8761 && start.firmware)
	{
		hci_cmd(OP_RTK_READ_ROM_VERSION, NULL, 0, got_rom, NULL);
		return;
	}
	if (lmp_subversion == 0x8761)
		FAIL("the dongle needs its firmware, and there is none");
	if (start.firmware)
		log_line("realtek: firmware already in (it stays until the dongle loses power)");
	else
		log_line("hci: no firmware to load (manufacturer 0x%04x)", rd16(ret + 5));
	after_reset_2(NULL, 0, NULL, 0);
}

static void got_buffer(void *, uint8_t, const uint8_t *, int);
static void got_le_buffer(void *, uint8_t, const uint8_t *, int);
static void settings_done(void *, uint8_t, const uint8_t *, int);

static void got_addr(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || len < 7)
		FAIL("the dongle didn't say its address");
	memcpy(hci_local_addr, ret + 1, 6);
	hci_cmd(OP_READ_BUFFER_SIZE, NULL, 0, got_buffer, NULL);
}

static void got_version_2(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || len < 9)
		FAIL("the dongle didn't say its version");
	snprintf(hci_chip, sizeof(hci_chip), "hci=%u revision=0x%04x lmp=%u subversion=0x%04x manufacturer=0x%04x", ret[1], rd16(ret + 2), ret[4],
	  rd16(ret + 7), rd16(ret + 5));
	if (!start.intel && rd16(ret + 7) == 0x8761)
		FAIL("the firmware didn't take: the dongle is still on its ROM");
	hci_cmd(OP_READ_BD_ADDR, NULL, 0, got_addr, NULL);
}

static void after_reset_2(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
		FAIL("the dongle didn't take a reset after its firmware");
	hci_cmd(OP_READ_LOCAL_VERSION, NULL, 0, got_version_2, NULL);
}

static void got_buffer(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (!status && len >= 8)
	{
		classic_pool.len = rd16(ret + 1);
		classic_pool.num = rd16(ret + 4);
	}
	if (classic_pool.len > 1024)
		classic_pool.len = 1024; // smaller pieces are always fine
	classic_pool.credits = classic_pool.num;
	hci_cmd(OP_LE_READ_BUFFER_SIZE, NULL, 0, got_le_buffer, NULL);
}

static void ignore(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ret, (void)len;
	if (status)
		log_line("hci: %s: status 0x%02x", (const char *)ctx, status);
}

static void got_le_buffer(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	le_shares = 1;
	if (!status && len >= 4 && rd16(ret + 1) && ret[3])
	{
		le_pool.len = rd16(ret + 1);
		le_pool.num = ret[3];
		le_shares = 0;
	}
	if (le_pool.len > 1024)
		le_pool.len = 1024;
	le_pool.credits = le_pool.num;
	log_line("hci: ACL buffers: Classic %u of %u bytes, LE %s%u of %u bytes", classic_pool.num, classic_pool.len, le_shares ? "shares Classic's, " : "",
	  le_pool.num, le_pool.len);
	// Every event, LE meta among them
	const uint8_t mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x3F };
	hci_cmd(OP_SET_EVENT_MASK, mask, 8, ignore, (void *)"set event mask");
	const uint8_t le_host[2] = { 1, 0 };
	hci_cmd(OP_WRITE_LE_HOST_SUPPORT, le_host, 2, ignore, (void *)"LE host support");
	classic_start(); // its own settings: pairing, name, class, page scan
	// Connection complete, advertising report, connection update, remote features, remote connection parameter
	// request, data length change
	const uint8_t le_mask[8] = { 0x6F, 0, 0, 0, 0, 0, 0, 0 };
	hci_cmd(OP_LE_SET_EVENT_MASK, le_mask, 8, ignore, (void *)"LE event mask");
	// Long packets on every LE connection: a whole input report in one radio packet
	uint8_t length[4];
	wr16(length, 251);
	wr16(length + 2, 2120);
	hci_cmd(OP_LE_WRITE_SUGGESTED_DATA_LENGTH, length, 4, settings_done, NULL);
}

static void settings_done(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
		log_line("hci: suggested data length: status 0x%02x", status);
	hci_working = 1;
	if (start.done)
		start.done(1, NULL);
}

void hci_start(const hci_start_t *s)
{
	start = *s;
	hci_working = 0;
	if (start.intel)
	{
		// Until it's running, its answers may come on the bulk pipe. And no HCI Reset first: the intermediate stage
		// ignores it. Intel's loader starts with Read Version, as Linux does.
		transport_intel_boot(1);
		intel_start(intel_loaded);
		return;
	}
	hci_cmd(OP_RESET, NULL, 0, after_reset_1, NULL);
}

// ---- Events -------------------------------------------------------------------------------------------------------

void hci_event_in(const uint8_t *packet, int len)
{
	if (len < 2)
		return;
	const uint8_t code = packet[0];
	// While Intel's loader runs: every event but plain acknowledgements with room for more, for the log
	if ((intel_loading() || (start.intel && !hci_working)) && !(code == 0x0E && len >= 3 && packet[2] > 0 && rd16(packet + 3) == 0xFC09))
	{
		static unsigned logged;
		if (logged++ < 40)
		{
			char hex[3 * 16 + 1] = { 0 };
			for (int i = 0; i < len && i < 16; ++i)
				snprintf(hex + 3 * i, 4, "%02x ", packet[i]);
			log_line("hci: event while loading: %s", hex);
		}
	}
	switch (code)
	{
	case 0x0E: // Command Complete
		if (len >= 6)
		{
			credits = packet[2];
			// Intel's bootloader can answer with "0 more commands": taken as one, as Linux does
			if (!credits && intel_loading())
				credits = 1;
			command_finished(rd16(packet + 3), packet[5], packet + 5, len - 5);
		}
		else if (len >= 5)
			credits = packet[2];
		pump_commands();
		return;
	case 0xFF: // Vendor
		intel_event(packet, len);
		return;
	case 0x0F: // Command Status
		if (len >= 6)
		{
			credits = packet[3];
			command_finished(rd16(packet + 4), packet[2], NULL, 0);
		}
		pump_commands();
		return;
	case 0x13: // Number Of Completed Packets
	{
		const int n = len >= 3 ? packet[2] : 0;
		for (int i = 0; i < n && 3 + 4 * i + 4 <= len; ++i)
		{
			const uint16_t handle = rd16(packet + 3 + 4 * i) & 0x0FFF;
			const uint16_t done = rd16(packet + 5 + 4 * i);
			link_t *l = link_for(handle, 0, 0);
			if (!l)
				continue;
			l->in_flight -= done < l->in_flight ? done : l->in_flight;
			pool_t *pool = pool_of(l);
			pool->credits += done;
			if (pool->credits > pool->num)
				pool->credits = pool->num;
		}
		pump_acl();
		return;
	}
	case 0x05: // Disconnection Complete
		if (len >= 6 && packet[2] == 0)
		{
			const uint16_t handle = rd16(packet + 3) & 0x0FFF;
			const int le = hci_is_le(handle);
			link_gone(handle);
			if (le)
				le_disconnected(handle);
			else
				classic_disconnected(handle);
			app_disconnected(handle, packet[5]);
			pump_acl();
		}
		return;
	case 0x3E: // LE Meta
		if (len >= 3)
		{
			// A new LE connection gets its link before anyone hears of it
			if (packet[2] == 0x01 && len >= 6 && packet[3] == 0)
				link_for(rd16(packet + 4) & 0x0FFF, 1, 1);
			le_meta_event(packet, len);
		}
		return;
	case 0x03: // Connection Complete (Classic)
		if (len >= 13 && packet[2] == 0 && packet[11] == 0x01)
			link_for(rd16(packet + 3) & 0x0FFF, 1, 0);
		classic_event(packet, len);
		app_hci_event(packet, len);
		return;
	default:
		classic_event(packet, len);
		app_hci_event(packet, len);
		return;
	}
}

void hci_cmd_unanswered(uint16_t opcode, const void *params, int len)
{
	uint8_t packet[3 + 255];
	wr16(packet, opcode);
	packet[2] = (uint8_t)len;
	memcpy(packet + 3, params, len);
	if (transport_send_command(packet, 3 + len) != 0)
		log_line("hci: couldn't send command 0x%04x", opcode);
}

void hci_abandon(uint16_t opcode)
{
	if (busy && inflight.opcode == opcode)
	{
		busy = 0;
		credits = 1;
		pump_commands();
	}
}

void hci_poll(void)
{
	intel_poll();
	if (intel_retry_at && bt_now_ms() >= intel_retry_at)
	{
		intel_retry_at = 0;
		credits = 1;
		hci_cmd(OP_RESET, NULL, 0, after_reset_1, NULL);
	}
	// Intel's loader: up to 10 s for each answer, as Linux allows (its checks of keys and signatures take time)
	if (busy && bt_now_ms() - sent_at > (intel_loading() ? 10000u : COMMAND_TIMEOUT_MS))
	{
		log_line("hci: command 0x%04x unanswered, given up", inflight.opcode);
		busy = 0;
		credits = 1;
		const command_t c = inflight;
		if (c.done)
			c.done(c.ctx, 0xFE, NULL, 0);
		pump_commands();
	}
}

void hci_disconnect(uint16_t handle, uint8_t reason)
{
	uint8_t p[3];
	wr16(p, handle);
	p[2] = reason;
	hci_cmd(0x0406, p, 3, ignore, (void *)"disconnect");
}

void hci_power_off(void)
{
	for (int i = 0; i < MAX_HANDLES; ++i)
		if (links[i].used)
			hci_disconnect(links[i].handle, 0x15); // powering off
	hci_cmd(OP_RESET, NULL, 0, NULL, NULL);
}
