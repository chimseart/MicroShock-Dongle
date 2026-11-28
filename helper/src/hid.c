// The Classic controllers on the dongle (Agyro, DualSense...), as a HID host. A port of the BTstack helper's
// controllers.c: same lines to MicroShock, same commands, same sniff tuning, same kept descriptors, and now several
// controllers on one dongle.
//
// Two ways of talking to MicroShock:
// - Protocol 1 (the default, as the BTstack helper): one Classic controller at a time; the lines below without an
//   address. A second controller is turned away ("@hid-failed busy").
// - Protocol 2 (after MicroShock sends "protocol 2"; answered "@protocol 2"): up to MAX_HID controllers at once, and
//   every line names its controller.
//
// To MicroShock (protocol 1 | protocol 2):
//   @paired <address>                              a controller this dongle is paired with
//   @hid-open <address>|<incoming 0|1>             connected
//   @hid-failed <address>|<status>                 couldn't connect (status in hex, or "busy")
//   @hid-closed <address>
//   @descriptor <hex>        | @descriptor <address>|<hex>       its HID report descriptor, right after @hid-open
//   @in <hex>                | @in <address> <hex>              an input report, report ID first
//   @name <address>|<name>                         its name, asked for on each connection
//   @setf <status>           | @setf <address>|<status>          a settings write answered: 0 done, else the handshake
//   @getf <status> <hex>     | @getf <address>|<status> <hex>    a settings read: report ID first
//   @stats <r>|<in>|<out>|<mode>|<interval> | @stats <address>|<r>|<in>|<out>|<mode>|<interval>   each second
//   @forgot <address>
// From MicroShock: connect <address> | disconnect [<address>] | forget <address> | protocol 2
//   | setf [<address>] <id> <hex> | getf [<address>] <id> | out [<address>] <id> <hex>
//   | sniff [<address>] <min> <max> [attempt] [timeout] | sniff [<address>] off | sniff fast on|off
//   | qos [<address>] <latency us>
// Without an address a command goes to the first connected controller (protocol 1's only one).
//
// A connection goes: link (paged by us, or the controller calling) -> SDP for its report descriptor (or the one kept
// from before) -> HID control channel (PSM 0x11, which asks for pairing/encryption) -> interrupt channel (PSM 0x13).
//
// Radio time, when several Agyros share the dongle: each gets a sniff interval that leaves room for the others
// (sniff_for): alone 6 slots / 2 attempts (~250 reports/s), two 6/1 each (~190/s), three or more 12/1 (~110/s).

#include "hid.h"
#include "inject.h"

#include <stdio.h>
#include <stdlib.h>

#define MAX_HID 4
#define CONTROL_TIMEOUT_MS 1000
#define JOYCON_QOS_US 2500 // a Joy-Con's link: active, polled this often
#define CONTROL_TIMEOUTS_TO_RECONNECT 3
#define SDP_TIMEOUT_MS 5000
#define CALL_TIMEOUT_MS 12000
#define INCOMING_WAIT_MS 3000 // a controller that called in but opens no channel by then: we open them
#define MAX_REPORT 128
#define L2CAP_HEADER 4
#define PSM_SDP 0x0001
#define PSM_CONTROL 0x0011
#define PSM_INTERRUPT 0x0013

static char descriptor_folder[512], pairings_folder[512], keys_path[600];
static int protocol = 1;

// ---- Pairing keys: <pairings>\<dongle address>.keys, "<address> <key hex> <type>" a line ------------------------

typedef struct
{
	bt_addr_t addr;
	uint8_t key[16];
	uint8_t type;
} key_t;
static key_t keys[16];
static int key_count;

static void save_keys(void)
{
	FILE *f = fopen(keys_path, "w");
	if (!f)
		return;
	for (int i = 0; i < key_count; ++i)
	{
		fprintf(f, "%s ", bt_addr_str(keys[i].addr));
		for (int j = 0; j < 16; ++j)
			fprintf(f, "%02x", keys[i].key[j]);
		fprintf(f, " %u\n", keys[i].type);
	}
	fclose(f);
}

static void load_keys(void)
{
	key_count = 0;
	FILE *f = fopen(keys_path, "r");
	if (!f)
		return;
	char a[32], k[40];
	unsigned type;
	while (key_count < 16 && fscanf(f, "%31s %39s %u", a, k, &type) == 3)
	{
		key_t *e = &keys[key_count];
		if (!bt_addr_parse(a, e->addr) || strlen(k) != 32)
			continue;
		for (int j = 0; j < 16; ++j)
		{
			unsigned v;
			sscanf(k + 2 * j, "%2x", &v);
			e->key[j] = (uint8_t)v;
		}
		e->type = (uint8_t)type;
		++key_count;
	}
	fclose(f);
}

static key_t *find_key(const bt_addr_t addr)
{
	for (int i = 0; i < key_count; ++i)
		if (bt_addr_eq(keys[i].addr, addr))
			return &keys[i];
	return NULL;
}

static void drop_key(const bt_addr_t addr)
{
	key_t *k = find_key(addr);
	if (!k)
		return;
	memmove(k, k + 1, sizeof(key_t) * (key_count - (k - keys) - 1));
	--key_count;
	save_keys();
}

int app_link_key(const bt_addr_t addr, uint8_t key[16])
{
	const key_t *k = find_key(addr);
	if (!k)
		return 0;
	memcpy(key, k->key, 16);
	return 1;
}

void app_link_key_new(const bt_addr_t addr, const uint8_t key[16], uint8_t type)
{
	key_t *k = find_key(addr);
	if (!k)
	{
		if (key_count == 16)
		{
			memmove(&keys[0], &keys[1], sizeof(key_t) * 15);
			--key_count;
		}
		k = &keys[key_count++];
		memcpy(k->addr, addr, 6);
	}
	memcpy(k->key, key, 16);
	k->type = type;
	save_keys();
}

void app_link_key_bad(const bt_addr_t addr)
{
	log_line("%s's pairing key dropped: it pairs again next time", bt_addr_str(addr));
	drop_key(addr);
}

// ---- The controllers ----------------------------------------------------------------------------------------------

enum
{
	H_IDLE,
	H_CALLING, // paging it
	H_LINKED,  // it called: link up, waiting for its channels
	H_SDP,     // asking for its descriptor
	H_CHANNELS,
	H_OPEN,
};

typedef struct
{
	int pending;
	uint16_t min, max, attempt, timeout;
} sniff_t;
static const sniff_t SNIFF_SAFE = { 1, 12, 12, 1, 0 };

typedef struct
{
	int get;
	int internal;
	uint8_t id;
	uint8_t len;
	uint8_t data[MAX_REPORT];
} control_t;

typedef struct
{
	int state;
	bt_addr_t addr;
	uint16_t handle;
	int incoming;
	int automatic; // a try of our own: a controller that's off isn't worth an error
	uint64_t state_since, linked_since, call_back_at;
	uint16_t sdp_cid, control_cid, interrupt_cid;
	int control_open, interrupt_open;
	int agyro;
	int control_timeouts;
	// SDP
	uint8_t sdp_buffer[4096];
	int sdp_have;
	uint16_t sdp_tid;
	uint8_t descriptor[2048];
	int descriptor_len;
	// The link
	unsigned stat_reports, stat_in, stat_out;
	int link_mode;
	unsigned link_interval;
	sniff_t sniff_want;
	sniff_t sniff_given; // what sniff_for last gave it
	uint64_t active_since;
	int safe_asked;
	uint32_t qos_latency;
	// Settings requests, one at a time
	control_t queue[8];
	int queue_count, pending;
	uint64_t pending_since;
	// The latest output report
	int out_waiting;
	uint8_t out_id, out_len;
	uint8_t out_data[MAX_REPORT];
} hid_t;
static hid_t hids[MAX_HID];
static int sniff_fast = 1;
static uint64_t stat_since;
static uint16_t sdp_server_cids[8]; // a controller asking about us: we answer "nothing here"

// Calls waiting: the dongle pages one controller at a time
static struct
{
	bt_addr_t addr;
	int automatic;
} waiting[MAX_HID];
static int waiting_count;

static hid_t *by_handle(uint16_t handle)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state != H_IDLE && hids[i].handle == handle && handle)
			return &hids[i];
	return NULL;
}

static hid_t *by_addr(const bt_addr_t addr)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state != H_IDLE && bt_addr_eq(hids[i].addr, addr))
			return &hids[i];
	return NULL;
}

static hid_t *by_cid(uint16_t cid)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state != H_IDLE && cid && (hids[i].sdp_cid == cid || hids[i].control_cid == cid || hids[i].interrupt_cid == cid))
			return &hids[i];
	return NULL;
}

static hid_t *free_slot(void)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state == H_IDLE)
			return &hids[i];
	return NULL;
}

static int count(int state)
{
	int n = 0;
	for (int i = 0; i < MAX_HID; ++i)
		n += hids[i].state == state;
	return n;
}

static int in_use(void)
{
	return MAX_HID - count(H_IDLE);
}

static hid_t *first_open(void)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state == H_OPEN)
			return &hids[i];
	return NULL;
}

static int calling(void)
{
	return count(H_CALLING) > 0;
}

int hid_connected(void)
{
	return first_open() != NULL;
}

// ---- Lines to MicroShock ------------------------------------------------------------------------------------------

static void say_hex(const char *key, const char *prefix, const uint8_t *data, int len)
{
	static char line[64 + MAX_REPORT * 2 + 2048 * 2];
	static const char digits[] = "0123456789abcdef";
	int pos = snprintf(line, sizeof(line), "%s", prefix ? prefix : "");
	for (int i = 0; i < len && pos + 3 < (int)sizeof(line); ++i)
	{
		line[pos++] = digits[data[i] >> 4];
		line[pos++] = digits[data[i] & 15];
	}
	line[pos] = 0;
	say(key, line);
}

// The prefix a protocol 2 line carries: "<address>|" or "<address> "
static const char *who(const hid_t *h, char sep)
{
	static char text[24];
	if (protocol < 2)
		return "";
	snprintf(text, sizeof(text), "%s%c", bt_addr_str(h->addr), sep);
	return text;
}

static void say_failed(const hid_t *h, const char *why)
{
	char line[48];
	snprintf(line, sizeof(line), "%s|%s", bt_addr_str(h->addr), why);
	say("hid-failed", line);
}

static int from_hex(const char *text, uint8_t *out, int size)
{
	int n = 0;
	while (text[0] && text[1] && n < size)
	{
		unsigned value;
		if (sscanf(text, "%2x", &value) != 1)
			break;
		out[n++] = (uint8_t)value;
		text += 2;
	}
	return n;
}

static void set_state(hid_t *h, int s)
{
	h->state = s;
	h->state_since = bt_now_ms();
}

// How the dongle listens for a controller calling it: all the time with nothing connected, as Bluetooth does by
// default with one connected
static void listen(void)
{
	static int eager = -1;
	const int want = !hid_connected();
	if (want == eager)
		return;
	eager = want;
	if (want)
		classic_page_scan(0x0012, 0x0012); // 11.25 ms of every 11.25 ms
	else
		classic_page_scan(0x0800, 0x0012); // 11.25 ms of every 1.28 s
}

// Agyro: the Q36S firmware's private collection (usage page 0xFF00, usage 1, report ID 9) next to a mouse
static int is_agyro(const uint8_t *d, int len)
{
	static const uint8_t vendor[] = { 0x06, 0x00, 0xFF, 0x09, 0x01 };
	for (int i = 0; i + (int)sizeof(vendor) + 2 <= len; ++i)
		if (memcmp(d + i, vendor, sizeof(vendor)) == 0)
			for (int j = i; j + 1 < len && j < i + 16; ++j)
				if (d[j] == 0x85 && d[j + 1] == 0x09)
					return 1;
	return 0;
}

// ---- Radio time: each Agyro's sniff interval, by how many share the dongle ----------------------------------------

static sniff_t sniff_for(int agyros)
{
	// Measured with one Agyro on the UB600: 6 slots / 2 attempts ~250 reports/s, 6/1 ~190/s, 12/1 ~110/s. Each
	// attempt takes a 2-slot exchange, so two at 6/2 wouldn't fit in 6 slots; two at 6/1 do.
	sniff_t s = { 1, 6, 6, 2, 0 };
	if (agyros == 2)
		s.attempt = 1;
	else if (agyros >= 3)
		s.min = s.max = 12, s.attempt = 1;
	return s;
}

static int agyro_count(void)
{
	int n = 0;
	for (int i = 0; i < MAX_HID; ++i)
		n += hids[i].state == H_OPEN && hids[i].agyro;
	return n;
}

// Each Agyro on the interval its share allows. A link in sniff mode has to leave it first; Mode Change then brings it
// back in with what's wanted.
static void share_radio(void)
{
	if (!sniff_fast)
		return;
	const sniff_t want = sniff_for(agyro_count());
	for (int i = 0; i < MAX_HID; ++i)
	{
		hid_t *h = &hids[i];
		if (h->state != H_OPEN || !h->agyro || h->qos_latency)
			continue;
		if (h->sniff_given.min == want.min && h->sniff_given.attempt == want.attempt)
			continue;
		h->sniff_given = want;
		h->sniff_want = want;
		if (h->link_mode == 2)
		{
			log_line("%s: sniff %u slots, %u attempts (%d Agyro on the dongle): leaving sniff first", bt_addr_str(h->addr), want.min, want.attempt,
			  agyro_count());
			classic_sniff_exit(h->handle);
		}
		else if (h->link_mode == 0)
		{
			h->sniff_want.pending = 0;
			classic_sniff(h->handle, want.min, want.max, want.attempt, want.timeout);
		}
	}
}

// ---- Settings requests --------------------------------------------------------------------------------------------

static void control_answer(hid_t *h, const char *text)
{
	if (!h->queue_count || h->queue[0].internal)
		return;
	char line[96];
	snprintf(line, sizeof(line), "%s%s", who(h, '|'), text);
	say(h->queue[0].get ? "getf" : "setf", line);
}

static void control_pop(hid_t *h)
{
	if (!h->queue_count)
		return;
	memmove(&h->queue[0], &h->queue[1], sizeof(control_t) * (h->queue_count - 1));
	--h->queue_count;
	h->pending = 0;
}

static void control_next(hid_t *h)
{
	while (h->queue_count && !h->pending)
	{
		if (h->state != H_OPEN)
		{
			control_answer(h, "closed");
			control_pop(h);
			continue;
		}
		control_t *c = &h->queue[0];
		uint8_t m[2 + MAX_REPORT];
		int n;
		if (c->get)
		{
			m[0] = 0x43; // GET_REPORT, feature
			m[1] = c->id;
			n = 2;
		}
		else
		{
			m[0] = 0x53; // SET_REPORT, feature
			m[1] = c->id;
			memcpy(m + 2, c->data, c->len);
			n = 2 + c->len;
		}
		l2cap_send(h->control_cid, m, n);
		h->stat_out += n + L2CAP_HEADER;
		h->pending = 1;
		h->pending_since = bt_now_ms();
	}
}

static void control_add(hid_t *h, int get, uint8_t id, const uint8_t *data, int len, int internal)
{
	if (h->queue_count == (int)(sizeof(h->queue) / sizeof(h->queue[0])))
	{
		if (!internal)
		{
			char line[48];
			snprintf(line, sizeof(line), "%sfull", who(h, '|'));
			say(get ? "getf" : "setf", line);
		}
		return;
	}
	control_t *c = &h->queue[h->queue_count++];
	c->get = get;
	c->internal = internal;
	c->id = id;
	c->len = (uint8_t)(len < MAX_REPORT ? len : MAX_REPORT);
	if (data && c->len)
		memcpy(c->data, data, c->len);
	control_next(h);
}

static void control_clear(hid_t *h)
{
	while (h->queue_count)
	{
		control_answer(h, "closed");
		control_pop(h);
	}
}

// The latest output report, once no settings request is in flight (they're rare, and MicroShock waits on each)
static void output_pump(hid_t *h)
{
	if (!h->out_waiting || h->state != H_OPEN || h->pending || h->queue_count)
		return;
	uint8_t m[2 + MAX_REPORT];
	m[0] = 0xA2; // DATA, output
	m[1] = h->out_id;
	memcpy(m + 2, h->out_data, h->out_len);
	l2cap_send(h->interrupt_cid, m, 2 + h->out_len);
	h->stat_out += 2 + h->out_len + L2CAP_HEADER;
	h->out_waiting = 0;
}

// ---- Kept descriptors: <controllers>\<address>.bin ----------------------------------------------------------------

static void descriptor_path(const bt_addr_t addr, char *path, size_t size)
{
	snprintf(path, size, "%s/%s.bin", descriptor_folder, bt_addr_str_delim(addr, '-'));
}

static int load_descriptor(hid_t *h)
{
	char path[600];
	descriptor_path(h->addr, path, sizeof(path));
	FILE *f = fopen(path, "rb");
	if (!f)
		return 0;
	h->descriptor_len = (int)fread(h->descriptor, 1, sizeof(h->descriptor), f);
	fclose(f);
	return h->descriptor_len > 0;
}

static void keep_descriptor(hid_t *h)
{
	char path[600];
	descriptor_path(h->addr, path, sizeof(path));
	FILE *f = fopen(path, "wb");
	if (!f)
	{
		log_line("couldn't keep the descriptor in %s", path);
		return;
	}
	fwrite(h->descriptor, 1, h->descriptor_len, f);
	fclose(f);
}

// ---- Connecting ---------------------------------------------------------------------------------------------------

static void start_next_call(void);

static void reset(hid_t *h)
{
	memset(h, 0, sizeof(*h));
}

static void fail(hid_t *h, const char *why_hex)
{
	if (!h->automatic)
		say_failed(h, why_hex);
	log_line("%s: connection failed (%s)", bt_addr_str(h->addr), why_hex);
	if (h->handle)
		hci_disconnect(h->handle, 0x13);
	else if (h->state == H_CALLING && strcmp(why_hex, "timeout") == 0)
		classic_connect_cancel(h->addr); // given up on our side: the chip may still be calling, and would refuse the next (0x0B)
	reset(h);
	start_next_call();
	listen();
}

static void start_sdp(hid_t *h)
{
	set_state(h, H_SDP);
	h->sdp_have = 0;
	h->sdp_cid = l2cap_connect(h->handle, PSM_SDP);
	if (!h->sdp_cid)
		fail(h, "ff");
}

static void call(const bt_addr_t addr, int automatic)
{
	hid_t *h = free_slot();
	if (!h)
	{
		if (!automatic)
		{
			char line[48];
			snprintf(line, sizeof(line), "%s|full", bt_addr_str(addr));
			say("hid-failed", line);
		}
		return;
	}
	reset(h);
	memcpy(h->addr, addr, 6);
	h->automatic = automatic;
	uint16_t handle;
	if (classic_handle_for(addr, &handle))
	{
		// Already linked (it called, and was turned away until we had its descriptor)
		h->handle = handle;
		start_sdp(h);
		return;
	}
	set_state(h, H_CALLING);
	log_line("calling %s", bt_addr_str(addr));
	classic_connect(addr, 0x01, 0);
}

// The next waiting call, when the dongle isn't paging another
static void start_next_call(void)
{
	while (waiting_count && !calling())
	{
		bt_addr_t addr;
		memcpy(addr, waiting[0].addr, 6);
		const int automatic = waiting[0].automatic;
		memmove(&waiting[0], &waiting[1], sizeof(waiting[0]) * (waiting_count - 1));
		--waiting_count;
		if (!by_addr(addr))
			call(addr, automatic);
	}
}

static void connect_to(const bt_addr_t addr, int automatic)
{
	if (by_addr(addr))
		return;
	if (protocol < 2 && in_use())
	{
		if (!automatic)
			say("hid-failed", "busy");
		return;
	}
	if (protocol >= 2 && in_use() + waiting_count >= MAX_HID)
	{
		if (!automatic)
		{
			char line[48];
			snprintf(line, sizeof(line), "%s|full", bt_addr_str(addr));
			say("hid-failed", line);
		}
		return;
	}
	if (calling())
	{
		for (int i = 0; i < waiting_count; ++i)
			if (bt_addr_eq(waiting[i].addr, addr))
				return;
		memcpy(waiting[waiting_count].addr, addr, 6);
		waiting[waiting_count].automatic = automatic;
		++waiting_count;
		return;
	}
	call(addr, automatic);
}

static void opened(hid_t *h)
{
	set_state(h, H_OPEN);
	h->control_timeouts = 0;
	h->sniff_given.min = 0;
	h->out_waiting = 0;
	char line[48];
	snprintf(line, sizeof(line), "%s|%d", bt_addr_str(h->addr), h->incoming);
	say("hid-open", line);
	if (protocol >= 2)
	{
		char prefix[24];
		snprintf(prefix, sizeof(prefix), "%s|", bt_addr_str(h->addr));
		say_hex("descriptor", prefix, h->descriptor, h->descriptor_len);
	}
	else
		say_hex("descriptor", NULL, h->descriptor, h->descriptor_len);
	keep_descriptor(h);
	h->agyro = is_agyro(h->descriptor, h->descriptor_len);
	if (h->agyro)
	{
		// As Windows does: wheels in 1/120 notches (ID 8, both 4-bit multipliers at 1 = 120)
		const uint8_t multiplier = 0x11;
		control_add(h, 0, 8, &multiplier, 1, 1);
	}
	listen();
	share_radio();
	log_line("asking %s for its name", bt_addr_str(h->addr));
	classic_remote_name(h->addr, 0x01, 0);
	start_next_call();
}

static void closed(hid_t *h)
{
	const int was_open = h->state == H_OPEN;
	const int was_agyro = h->agyro;
	bt_addr_t addr;
	memcpy(addr, h->addr, 6);
	control_clear(h);
	if (was_agyro && agyro_count() == 1)
	{
		// The last Agyro went: nothing of what it held stays pressed
		inject_release_all();
		inject_set_hires(0);
	}
	reset(h);
	listen();
	share_radio(); // the others get its radio time
	if (was_open)
		say("hid-closed", bt_addr_str(addr));
	start_next_call();
}

static void open_channels(hid_t *h)
{
	set_state(h, H_CHANNELS);
	h->control_cid = l2cap_connect(h->handle, PSM_CONTROL);
	if (!h->control_cid)
		fail(h, "ff");
}

// ---- SDP: the controller's report descriptor ----------------------------------------------------------------------

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void sdp_ask(hid_t *h, const uint8_t *continuation, int cont_len)
{
	uint8_t m[64];
	int n = 0;
	m[n++] = 0x06; // Service Search Attribute Request
	++h->sdp_tid;
	m[n++] = (uint8_t)(h->sdp_tid >> 8);
	m[n++] = (uint8_t)h->sdp_tid;
	n += 2; // length, below
	const uint8_t pattern[] = { 0x35, 0x03, 0x19, 0x11, 0x24 }; // the HID service
	memcpy(m + n, pattern, sizeof(pattern));
	n += sizeof(pattern);
	m[n++] = 0x03;
	m[n++] = 0xF0; // up to 1008 bytes an answer
	const uint8_t attributes[] = { 0x35, 0x03, 0x09, 0x02, 0x06 }; // HIDDescriptorList
	memcpy(m + n, attributes, sizeof(attributes));
	n += sizeof(attributes);
	m[n++] = (uint8_t)cont_len;
	if (cont_len)
		memcpy(m + n, continuation, cont_len);
	n += cont_len;
	m[3] = (uint8_t)((n - 5) >> 8);
	m[4] = (uint8_t)(n - 5);
	log_line("%s: SDP asked (transaction %u, %d bytes)", bt_addr_str(h->addr), h->sdp_tid, n);
	l2cap_send(h->sdp_cid, m, n);
}

// A data element's header: its type, header length and content length (SDP is big-endian)
static int element(const uint8_t *p, int len, int *type, int *head, int *size)
{
	if (len < 1)
		return 0;
	*type = p[0] >> 3;
	const int index = p[0] & 7;
	if (*type == 0)
		return *head = 1, *size = 0, 1;
	if (index <= 4)
		return *head = 1, *size = 1 << index, 1 + *size <= len;
	if (index == 5)
		return len >= 2 && (*head = 2, *size = p[1], 2 + *size <= len);
	if (index == 6)
		return len >= 3 && (*head = 3, *size = be16(p + 1), 3 + *size <= len);
	return len >= 5 && (*head = 5, *size = (int)((uint32_t)p[1] << 24 | p[2] << 16 | p[3] << 8 | p[4]), 5 + *size <= len);
}

// The descriptor in the HIDDescriptorList attribute (0x0206): sequence of (sequence of (uint8 0x22, string))
static int find_descriptor(hid_t *h, const uint8_t *p, int len)
{
	int type, head, size;
	if (!element(p, len, &type, &head, &size) || type != 6)
		return 0;
	const uint8_t *records = p + head;
	const int records_len = size;
	for (int r = 0; r < records_len;)
	{
		if (!element(records + r, records_len - r, &type, &head, &size) || type != 6)
			return 0;
		const uint8_t *attrs = records + r + head;
		const int attrs_len = size;
		r += head + size;
		for (int a = 0; a < attrs_len;)
		{
			int t1, h1, s1, t2, h2, s2;
			if (!element(attrs + a, attrs_len - a, &t1, &h1, &s1))
				break;
			const uint16_t id = t1 == 1 && s1 == 2 ? be16(attrs + a + h1) : 0xFFFF;
			a += h1 + s1;
			if (!element(attrs + a, attrs_len - a, &t2, &h2, &s2))
				break;
			const uint8_t *value = attrs + a;
			a += h2 + s2;
			if (id != 0x0206)
				continue;
			int t, hh, s;
			const uint8_t *q = value + h2;
			if (t2 != 6 || !element(q, s2, &t, &hh, &s) || t != 6)
				return 0;
			const uint8_t *inner = q + hh;
			const int inner_len = s;
			for (int at = 0; at < inner_len;)
			{
				if (!element(inner + at, inner_len - at, &t, &hh, &s))
					return 0;
				if (t == 4) // the descriptor, as a string
				{
					h->descriptor_len = s < (int)sizeof(h->descriptor) ? s : (int)sizeof(h->descriptor);
					memcpy(h->descriptor, inner + at + hh, h->descriptor_len);
					return 1;
				}
				at += hh + s;
			}
		}
	}
	return 0;
}

static void sdp_done(hid_t *h, int ok)
{
	if (h->sdp_cid)
		l2cap_disconnect(h->sdp_cid);
	h->sdp_cid = 0;
	if (ok)
		log_line("%s: report descriptor from SDP, %d bytes", bt_addr_str(h->addr), h->descriptor_len);
	else if (load_descriptor(h))
		log_line("%s: no descriptor from SDP: the kept one", bt_addr_str(h->addr));
	else
	{
		fail(h, "sdp");
		return;
	}
	open_channels(h);
}

static void sdp_in(hid_t *h, const uint8_t *d, int len)
{
	if (len < 5)
		return;
	if (d[0] != 0x07 || len < 7)
	{
		log_line("%s: SDP answered 0x%02x", bt_addr_str(h->addr), d[0]);
		sdp_done(h, 0);
		return;
	}
	const int n = be16(d + 5);
	if (7 + n + 1 > len)
	{
		sdp_done(h, 0);
		return;
	}
	if (h->sdp_have + n <= (int)sizeof(h->sdp_buffer))
	{
		memcpy(h->sdp_buffer + h->sdp_have, d + 7, n);
		h->sdp_have += n;
	}
	const int cont_len = d[7 + n];
	if (cont_len && 7 + n + 1 + cont_len <= len)
	{
		sdp_ask(h, d + 7 + n + 1, cont_len);
		return;
	}
	sdp_done(h, find_descriptor(h, h->sdp_buffer, h->sdp_have));
}

// What a controller asks of us: we offer no services
static void sdp_server_in(uint16_t cid, const uint8_t *d, int len)
{
	if (len < 5)
		return;
	uint8_t r[16] = { 0 };
	r[1] = d[1];
	r[2] = d[2];
	int n;
	switch (d[0])
	{
	case 0x02: // Service Search: none
		r[0] = 0x03;
		r[4] = 5;
		n = 10;
		break;
	case 0x06: // Service Search Attribute: an empty list
		r[0] = 0x07;
		r[4] = 5;
		r[6] = 2;
		r[7] = 0x35;
		r[8] = 0x00;
		n = 10;
		break;
	default: // Service Attribute and the rest: no such record
		r[0] = 0x01;
		r[4] = 2;
		r[6] = 0x02;
		n = 7;
		break;
	}
	l2cap_send(cid, r, n);
}

static int is_server_cid(uint16_t cid)
{
	for (int i = 0; i < 8; ++i)
		if (cid && sdp_server_cids[i] == cid)
			return 1;
	return 0;
}

// ---- The stack's calls --------------------------------------------------------------------------------------------

int app_classic_accept(const bt_addr_t addr, uint32_t class_of_device)
{
	log_line("%s calls the dongle (class %06x)", bt_addr_str(addr), (unsigned)class_of_device);
	const hid_t *h = by_addr(addr);
	if (h)
		return h->state == H_CALLING; // we were calling it too
	if (protocol < 2)
		return in_use() == 0;
	return free_slot() != NULL;
}

void app_classic_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, int unused)
{
	(void)unused;
	log_line("link to %s: status 0x%02x", bt_addr_str(addr), status);
	hid_t *h = by_addr(addr);
	if (status)
	{
		if (h && h->state == H_CALLING)
		{
			char why[8];
			snprintf(why, sizeof(why), "%02x", status);
			fail(h, why);
		}
		return;
	}
	if (h && h->state == H_CALLING)
	{
		// Ours: its descriptor first, over SDP, which needs no pairing; the HID channels then ask for security
		h->handle = handle;
		h->incoming = 0;
		h->link_mode = 0;
		h->active_since = bt_now_ms();
		start_sdp(h);
		start_next_call();
		return;
	}
	if (h)
		return;
	h = free_slot();
	if (!h)
	{
		hci_disconnect(handle, 0x0D);
		return;
	}
	// It called us: its channels come to us
	reset(h);
	memcpy(h->addr, addr, 6);
	h->handle = handle;
	h->incoming = 1;
	h->active_since = h->linked_since = bt_now_ms();
	set_state(h, H_LINKED);
}

void app_classic_secure(uint16_t handle)
{
	(void)handle;
}

int app_l2cap_request(uint16_t handle, uint16_t psm, uint16_t cid)
{
	if (psm == PSM_SDP)
	{
		for (int i = 0; i < 8; ++i)
			if (!sdp_server_cids[i])
			{
				sdp_server_cids[i] = cid;
				return 1;
			}
		return 0;
	}
	hid_t *h = by_handle(handle);
	if (!h)
		return 0;
	if (psm == PSM_CONTROL && h->state == H_LINKED && h->incoming)
	{
		// A paired controller woke up and called. With its descriptor kept from before, taken as it is. Without
		// one, asking for it once the channels are open is something Agyro never answers while it streams: so
		// turn the channels down, and call it back for SDP first.
		if (load_descriptor(h))
		{
			log_line("%s opens its HID channels: taken, with its kept descriptor", bt_addr_str(h->addr));
			h->control_cid = cid;
			set_state(h, H_CHANNELS);
			return 1;
		}
		log_line("%s opens its HID channels: no kept descriptor, calling it back", bt_addr_str(h->addr));
		h->call_back_at = bt_now_ms() + 300;
		return 0;
	}
	if (psm == PSM_INTERRUPT && h->state == H_CHANNELS && h->control_cid && !h->interrupt_cid)
	{
		h->interrupt_cid = cid;
		return 1;
	}
	return 0;
}

void app_l2cap_open(uint16_t cid, uint16_t handle, uint16_t psm, int status)
{
	(void)handle, (void)psm;
	hid_t *h = by_cid(cid);
	if (!h)
		return;
	if (cid == h->sdp_cid)
	{
		if (status)
		{
			h->sdp_cid = 0;
			sdp_done(h, 0);
		}
		else
			sdp_ask(h, NULL, 0);
		return;
	}
	if (cid == h->control_cid)
	{
		if (status)
		{
			h->control_cid = 0;
			fail(h, "f0");
			return;
		}
		h->control_open = 1;
		if (!h->incoming && !h->interrupt_cid)
		{
			h->interrupt_cid = l2cap_connect(h->handle, PSM_INTERRUPT);
			if (!h->interrupt_cid)
			{
				fail(h, "ff");
				return;
			}
		}
	}
	else if (cid == h->interrupt_cid)
	{
		if (status)
		{
			h->interrupt_cid = 0;
			fail(h, "f1");
			return;
		}
		h->interrupt_open = 1;
	}
	if (h->control_open && h->interrupt_open && h->state == H_CHANNELS)
		opened(h);
}

void app_l2cap_data(uint16_t cid, const uint8_t *d, int len)
{
	if (is_server_cid(cid))
	{
		sdp_server_in(cid, d, len);
		return;
	}
	hid_t *h = by_cid(cid);
	if (!h)
		return;
	if (cid == h->sdp_cid)
	{
		log_line("%s: SDP answer, %d bytes (pdu 0x%02x)", bt_addr_str(h->addr), len, len > 0 ? d[0] : 0);
		sdp_in(h, d, len);
		return;
	}
	if (h->state != H_OPEN || len < 1)
		return;
	h->stat_in += len + L2CAP_HEADER;
	if (cid == h->interrupt_cid)
	{
		// 0xA1: an input report. The ID follows it.
		if (len < 2 || d[0] != 0xA1)
			return;
		++h->stat_reports;
		control_next(h);
		output_pump(h);
		if (h->agyro && inject_agyro_report(d + 1, len - 1))
			return;
		say_hex("in", who(h, ' '), d + 1, len - 1);
		return;
	}
	if (cid != h->control_cid)
		return;
	const uint8_t kind = d[0] >> 4;
	if (kind == 0x0) // HANDSHAKE: the answer to a SET_REPORT, or a GET_REPORT refused
	{
		h->control_timeouts = 0;
		if (!h->pending)
			return;
		const uint8_t code = d[0] & 0x0F;
		char text[48];
		if (h->queue[0].internal)
		{
			if (h->queue[0].id == 8)
				inject_set_hires(code == 0);
		}
		else if (h->queue[0].get)
		{
			snprintf(text, sizeof(text), "%s%u ", who(h, '|'), code);
			say("getf", text);
		}
		else
		{
			snprintf(text, sizeof(text), "%s%u", who(h, '|'), code);
			say("setf", text);
		}
		control_pop(h);
		control_next(h);
	}
	else if (kind == 0xA) // DATA: a GET_REPORT's answer
	{
		h->control_timeouts = 0;
		if (h->pending && h->queue[0].get)
		{
			if (!h->queue[0].internal)
			{
				char prefix[32];
				snprintf(prefix, sizeof(prefix), "%s0 ", who(h, '|'));
				say_hex("getf", prefix, d + 1, len - 1);
			}
			control_pop(h);
			control_next(h);
		}
	}
	else if (kind == 0x1 && (d[0] & 0x0F) == 0x05) // HID_CONTROL: virtual cable unplug
	{
		log_line("%s unplugs itself", bt_addr_str(h->addr));
		hci_disconnect(h->handle, 0x13);
	}
}

void app_l2cap_closed(uint16_t cid)
{
	for (int i = 0; i < 8; ++i)
		if (sdp_server_cids[i] == cid)
		{
			sdp_server_cids[i] = 0;
			return;
		}
	hid_t *h = by_cid(cid);
	if (!h)
		return;
	if (cid == h->sdp_cid)
	{
		h->sdp_cid = 0;
		return;
	}
	log_line("%s closed its HID channel 0x%04x", bt_addr_str(h->addr), cid);
	const uint16_t handle = h->handle;
	if (h->state == H_OPEN)
		closed(h);
	else
		fail(h, "closed");
	if (handle)
		hci_disconnect(handle, 0x13);
}

void hid_disconnected(uint16_t handle, uint8_t reason)
{
	hid_t *h = by_handle(handle);
	if (!h)
		return;
	log_line("%s: link closed, reason 0x%02x", bt_addr_str(h->addr), reason);
	if (h->call_back_at && h->state == H_LINKED)
	{
		// Turned away and hung up: still called back, afresh
		bt_addr_t addr;
		memcpy(addr, h->addr, 6);
		reset(h);
		connect_to(addr, 0);
		return;
	}
	if (h->state == H_OPEN)
		closed(h);
	else
	{
		char why[8];
		snprintf(why, sizeof(why), "%02x", reason);
		h->handle = 0;
		fail(h, why);
	}
}

void hid_event(const uint8_t *e, int len)
{
	switch (e[0])
	{
	case 0x14: // Mode Change: status, handle, mode, interval
	{
		if (len < 8)
			return;
		hid_t *h = by_handle(rd16(e + 3) & 0x0FFF);
		if (!h)
			return;
		log_line("%s: link mode %u, interval %u slots (status 0x%02x)", bt_addr_str(h->addr), e[5], rd16(e + 6), e[2]);
		if (e[2])
			return;
		h->link_mode = e[5];
		h->link_interval = rd16(e + 6);
		if (h->link_mode == 0)
			h->active_since = bt_now_ms();
		else
			h->safe_asked = 0;
		if (h->link_mode == 2 && h->state == H_OPEN && h->agyro && sniff_fast && !h->sniff_given.min)
		{
			share_radio();
			return;
		}
		if (h->link_mode == 0 && h->sniff_want.pending && h->state == H_OPEN)
		{
			h->sniff_want.pending = 0;
			log_line("%s: asking for sniff %u-%u slots, attempt %u, timeout %u", bt_addr_str(h->addr), h->sniff_want.min, h->sniff_want.max,
			  h->sniff_want.attempt, h->sniff_want.timeout);
			classic_sniff(h->handle, h->sniff_want.min, h->sniff_want.max, h->sniff_want.attempt, h->sniff_want.timeout);
		}
		return;
	}
	case 0x0D: // QoS Setup Complete: what the controller granted
		if (len >= 21)
			log_line("QoS: status 0x%02x, service %u, latency granted %u us", e[2], e[6], rd32(e + 15));
		return;
	case 0x07: // Remote Name Request Complete: a connected controller's is said here
	{
		if (len < 9)
			return;
		hid_t *h = by_addr(e + 3);
		if (!h || h->state != H_OPEN)
			return;
		char name[64] = { 0 };
		if (e[2] == 0)
		{
			const int n = len - 9 < (int)sizeof(name) - 1 ? len - 9 : (int)sizeof(name) - 1;
			memcpy(name, e + 9, n);
		}
		log_line("%s's name: \"%s\" (status 0x%02x)", bt_addr_str(h->addr), name, e[2]);
		char line[96];
		snprintf(line, sizeof(line), "%s|%s", bt_addr_str(h->addr), name);
		say("name", line);
		// A Joy-Con picks a 6.25 ms sniff by itself (~149 reports/s). Kept active instead, it sends ~164/s, its own
		// ceiling (measured on the UB600, 27 Nov 2026): sniff turned off on the link, polled every 2.5 ms.
		if (strncmp(name, "Joy-Con", 7) == 0 && !h->qos_latency)
		{
			h->qos_latency = JOYCON_QOS_US;
			h->sniff_want.pending = 0;
			log_line("%s: a Joy-Con: keeping its link active", bt_addr_str(h->addr));
			if (h->link_mode == 2)
				classic_sniff_exit(h->handle);
			classic_qos(h->handle, JOYCON_QOS_US);
		}
		return;
	}
	default:
		return;
	}
}

// ---- The helper's side --------------------------------------------------------------------------------------------

void hid_init(const char *controllers, const char *pairings)
{
	snprintf(descriptor_folder, sizeof(descriptor_folder), "%s", controllers);
	snprintf(pairings_folder, sizeof(pairings_folder), "%s", pairings);
}

void hid_ready(void)
{
	snprintf(keys_path, sizeof(keys_path), "%s/%s.keys", pairings_folder, bt_addr_str_delim(hci_local_addr, '-'));
	load_keys();
	for (int i = 0; i < key_count; ++i)
		say("paired", bt_addr_str(keys[i].addr));
	// A controller that's already on doesn't page us: ask it
	if (key_count)
		connect_to(keys[0].addr, 1);
	listen();
}

// "<command> [<address>] <rest>": the controller it's for (the first connected one without an address)
static hid_t *target(const char *rest, const char **after)
{
	bt_addr_t addr;
	char word[24] = { 0 };
	if (sscanf(rest, "%23s", word) == 1 && bt_addr_parse(word, addr))
	{
		*after = rest + strlen(word);
		while (**after == ' ')
			++*after;
		hid_t *h = by_addr(addr);
		return h && h->state == H_OPEN ? h : NULL;
	}
	*after = rest;
	return first_open();
}

int hid_command(const char *line)
{
	char word[16] = { 0 };
	char rest[600] = { 0 };
	if (sscanf(line, "%15s %599[^\n]", word, rest) < 1)
		return 0;
	bt_addr_t address;
	const char *more = rest;
	if (strcmp(word, "protocol") == 0)
	{
		protocol = atoi(rest) >= 2 ? 2 : 1;
		say("protocol", protocol >= 2 ? "2" : "1");
		log_line("protocol %d: %s", protocol, protocol >= 2 ? "several controllers, lines with addresses" : "one controller");
	}
	else if (strcmp(word, "connect") == 0)
	{
		if (bt_addr_parse(rest, address))
			connect_to(address, 0);
	}
	else if (strcmp(word, "sniff") == 0)
	{
		if (strncmp(rest, "fast", 4) == 0)
		{
			sniff_fast = strstr(rest, "off") == NULL;
			log_line("fast interval %s", sniff_fast ? "on" : "off");
			if (sniff_fast)
				share_radio();
			return 1;
		}
		hid_t *h = target(rest, &more);
		if (!h)
			return 1;
		if (strncmp(more, "off", 3) == 0)
		{
			h->sniff_want.pending = 0;
			log_line("%s: leaving sniff", bt_addr_str(h->addr));
			classic_sniff_exit(h->handle);
			return 1;
		}
		unsigned min = 0, max = 0, attempt = 1, timeout = 0;
		if (sscanf(more, "%u %u %u %u", &min, &max, &attempt, &timeout) < 2 || min < 2 || max < min)
			return 1;
		h->sniff_want.min = (uint16_t)(min & ~1u);
		h->sniff_want.max = (uint16_t)(max & ~1u);
		h->sniff_want.attempt = (uint16_t)(attempt ? attempt : 1);
		h->sniff_want.timeout = (uint16_t)timeout;
		h->sniff_given = h->sniff_want; // by hand: left as asked
		if (h->link_mode == 2)
		{
			h->sniff_want.pending = 1;
			log_line("%s: leaving sniff to ask for %u-%u slots", bt_addr_str(h->addr), h->sniff_want.min, h->sniff_want.max);
			classic_sniff_exit(h->handle);
		}
		else
		{
			h->sniff_want.pending = 0;
			classic_sniff(h->handle, h->sniff_want.min, h->sniff_want.max, h->sniff_want.attempt, h->sniff_want.timeout);
		}
	}
	else if (strcmp(word, "qos") == 0)
	{
		hid_t *h = target(rest, &more);
		unsigned latency = 0;
		if (!h || sscanf(more, "%u", &latency) != 1)
			return 1;
		h->qos_latency = latency;
		h->sniff_want.pending = 0;
		log_line("%s: QoS %s", bt_addr_str(h->addr), latency ? "active, polled" : "back to normal");
		if (latency && h->link_mode == 2)
			classic_sniff_exit(h->handle);
		classic_qos(h->handle, latency);
		if (!latency)
		{
			h->sniff_given.min = 0;
			share_radio();
		}
	}
	else if (strcmp(word, "disconnect") == 0)
	{
		if (bt_addr_parse(rest, address))
		{
			hid_t *h = by_addr(address);
			if (h && h->handle)
				hci_disconnect(h->handle, 0x13);
			return 1;
		}
		for (int i = 0; i < MAX_HID; ++i)
			if (hids[i].state != H_IDLE && hids[i].handle)
				hci_disconnect(hids[i].handle, 0x13);
	}
	else if (strcmp(word, "forget") == 0)
	{
		if (!bt_addr_parse(rest, address))
			return 1;
		hid_t *h = by_addr(address);
		if (h && h->handle)
			hci_disconnect(h->handle, 0x13);
		drop_key(address);
		say("forgot", bt_addr_str(address));
	}
	else if (strcmp(word, "setf") == 0 || strcmp(word, "getf") == 0)
	{
		hid_t *h = target(rest, &more);
		unsigned id = 0;
		char hex[600] = { 0 };
		sscanf(more, "%u %599s", &id, hex);
		if (!h)
		{
			say(word[0] == 'g' ? "getf" : "setf", "closed");
			return 1;
		}
		uint8_t data[MAX_REPORT];
		const int n = from_hex(hex, data, sizeof(data));
		control_add(h, word[0] == 'g', (uint8_t)id, data, n, 0);
	}
	else if (strcmp(word, "out") == 0)
	{
		hid_t *h = target(rest, &more);
		unsigned id = 0;
		char hex[600] = { 0 };
		if (!h || sscanf(more, "%u %599s", &id, hex) < 2)
			return 1;
		uint8_t data[MAX_REPORT];
		const int n = from_hex(hex, data, sizeof(data));
		if (n)
		{
			h->out_id = (uint8_t)id;
			h->out_len = (uint8_t)n;
			memcpy(h->out_data, data, n);
			h->out_waiting = 1;
			output_pump(h);
		}
	}
	else
		return 0;
	return 1;
}

static void poll_one(hid_t *h, uint64_t now, double seconds)
{
	if (h->state == H_OPEN && seconds > 0)
	{
		char line[120];
		snprintf(line, sizeof(line), "%s%.0f|%.0f|%.0f|%s|%u", who(h, '|'), h->stat_reports / seconds, h->stat_in / seconds, h->stat_out / seconds,
		  h->link_mode == 2 ? "sniff" : h->link_mode == 0 ? "active" : "other", h->link_mode == 2 ? h->link_interval : 0);
		say("stats", line);
	}
	if (seconds > 0)
		h->stat_reports = h->stat_in = h->stat_out = 0;
	// Turned away for want of a descriptor: called back, SDP first
	if (h->call_back_at && now >= h->call_back_at && h->state == H_LINKED)
	{
		h->call_back_at = 0;
		log_line("calling %s back for its descriptor", bt_addr_str(h->addr));
		h->incoming = 0;
		start_sdp(h);
		return;
	}
	// It called and opened nothing: we open them
	if (h->state == H_LINKED && !h->call_back_at && now - h->linked_since > INCOMING_WAIT_MS)
	{
		log_line("%s called but opens no channel: opening them", bt_addr_str(h->addr));
		h->incoming = 0;
		start_sdp(h);
		return;
	}
	if ((h->state == H_CALLING || h->state == H_CHANNELS) && now - h->state_since > CALL_TIMEOUT_MS)
	{
		fail(h, "timeout");
		return;
	}
	if (h->state == H_SDP && now - h->state_since > SDP_TIMEOUT_MS)
	{
		log_line("%s: SDP unanswered", bt_addr_str(h->addr));
		sdp_done(h, 0);
		return;
	}
	if (h->state != H_OPEN)
		return;
	control_next(h);
	output_pump(h);
	// An Agyro's link left active (a request refused, or it dropped sniff): back to the safe interval
	if (h->agyro && h->link_mode == 0 && !h->qos_latency && !h->sniff_want.pending && !h->safe_asked && now - h->active_since > 1500)
	{
		h->safe_asked = 1;
		h->sniff_want = SNIFF_SAFE;
		h->sniff_want.pending = 0;
		log_line("%s: link left active: asking for the safe interval", bt_addr_str(h->addr));
		classic_sniff(h->handle, SNIFF_SAFE.min, SNIFF_SAFE.max, SNIFF_SAFE.attempt, SNIFF_SAFE.timeout);
	}
	if (!h->pending || now - h->pending_since < CONTROL_TIMEOUT_MS)
		return;
	// Never answered: given up, the connection kept, as Windows does. Several in a row: the connection starts over.
	++h->control_timeouts;
	log_line("%s: settings request unanswered for %u ms (%d in a row): %s", bt_addr_str(h->addr), CONTROL_TIMEOUT_MS, h->control_timeouts,
	  h->control_timeouts >= CONTROL_TIMEOUTS_TO_RECONNECT ? "starting the connection over" : "given up, connection kept");
	control_answer(h, "timeout");
	control_pop(h);
	if (h->control_timeouts >= CONTROL_TIMEOUTS_TO_RECONNECT && h->handle)
	{
		h->control_timeouts = 0;
		hci_disconnect(h->handle, 0x13);
		return;
	}
	control_next(h);
}

void hid_poll(void)
{
	const uint64_t now = bt_now_ms();
	classic_poll();
	if (!stat_since)
		stat_since = now;
	const double seconds = now - stat_since >= 1000 ? (now - stat_since) / 1000.0 : 0;
	if (seconds > 0)
		stat_since = now;
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state != H_IDLE)
			poll_one(&hids[i], now, seconds);
	start_next_call();
}

void hid_close(void)
{
	for (int i = 0; i < MAX_HID; ++i)
		if (hids[i].state != H_IDLE && hids[i].handle)
			hci_disconnect(hids[i].handle, 0x13);
}
