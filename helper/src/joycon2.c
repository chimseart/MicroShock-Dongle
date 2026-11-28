// Switch 2 controllers (Joy-Con 2 L and R, and the Pro Controller 2 and GameCube controller, which speak the same)
// over Bluetooth LE, as a GATT client. The same as JoyShockMapper-dongle's joycon2.c, on jsmbt instead of BTstack.
//
// What they speak, from ndeadly's switch2_controller_research and SDL's SDL_hidapi_switch2.c:
// - They advertise Nintendo's manufacturer data (company 0x0553): vendor 057E and product ID, then at byte 0x0C-0x11
//   (counting the company ID) the host they're paired with, lowest byte first, all zero when never paired.
// - No HID: input report 0x05 is notified on ab7de9be-...fd2, commands go to 649d4ac9-... written without
//   response, each answered on c765a961-... Commands are <cmd> 91 01 <sub> 00 <len> 00 00 <data>.
// - The console's pairing (command 0x15) has no Bluetooth security in it. SMP pairing makes them hang up.
// - Motion is off until feature command 0x0C turns it on.
//
// To MicroShock:
//   @jc2-open <address>|<product ID, hex>|<1 if it was just paired>
//   @jc2-mem <address>|<flash address, hex>|<hex>
//   @jc2-in <address> <hex>
//   @jc2-stats <address>|<reports a second>|<connection interval in 1.25 ms units>
//   @jc2-closed <address>
//   @jc2-failed <address>|<why>
//   @paired <address>, @forgot <address>
// From MicroShock: connect <address>, forget <address>, disconnect [<address>], jc2-connect <address>,
//   jc2-out <address> <hex>, jc2-interval <address> <min> <max>.

#include "joycon2.h"
#include "hid.h"

#include <stdio.h>
#include <stdlib.h>

#define NINTENDO_COMPANY 0x0553
#define NINTENDO_VENDOR 0x057E
#define PID_JOYCON_R 0x2066
#define PID_JOYCON_L 0x2067
#define PID_PRO 0x2069
#define PID_GAMECUBE 0x2073

#define FAST_INTERVAL 6         // 7.5 ms, the shortest BLE allows
#define SUPERVISION_TIMEOUT 200 // 2 s
#define CONNECT_TIMEOUT_MS 6000
#define DISCOVER_TIMEOUT_MS 5000
#define ANSWER_TIMEOUT_MS 1000
#define MAX_PADS 4
#define MAX_KNOWN 8

static const char *UUID_INPUT = "AB7DE9BE-89FE-49AD-828F-118F09DF7FD2";
static const char *UUID_COMMAND = "649D4AC9-8EB7-4E6C-AF44-1EA54FE5F005";
static const char *UUID_RESPONSE = "C765A961-D9D8-4D36-A20A-5315B111836A";
static const char *UUID_RUMBLE[] = { "289326CB-A471-485D-A8F4-240C14F18241", "FA19B0FB-CD1F-46A7-84A1-BBB09E00C149",
	"CC483F51-9258-427D-A939-630C31F72B05" };

static const uint8_t PAIR_KEY_1[] = { 0x00, 0xEA, 0xBD, 0x47, 0x13, 0x89, 0x35, 0x42, 0xC6, 0x79, 0xEE, 0x07, 0xF2, 0x53, 0x2C, 0x6C, 0x31 };
static const uint8_t PAIR_KEY_2[] = { 0x00, 0x40, 0xB0, 0x8A, 0x5F, 0xCD, 0x1F, 0x9B, 0x41, 0x12, 0x5C, 0xAC, 0xC6, 0x3F, 0x38, 0xA0, 0x73 };
#define FEATURES 0x37

// A 128-bit UUID as ATT carries it (lowest byte first) from its usual spelling
static void uuid_bytes(const char *text, uint8_t out[16])
{
	int n = 0;
	for (const char *t = text; *t && n < 32; ++t)
	{
		const char c = *t;
		const int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
		if (v < 0)
			continue;
		uint8_t *b = &out[15 - n / 2];
		*b = (uint8_t)(n % 2 ? (*b | v) : v << 4);
		++n;
	}
}

// ---- The ones this dongle knows -----------------------------------------------------------------------------------

typedef struct
{
	bt_addr_t address;
	uint8_t type;
	uint16_t product;
} known_t;
static known_t known[MAX_KNOWN];
static int known_count;
static char known_path[600];

static known_t *find_known(const bt_addr_t a)
{
	for (int i = 0; i < known_count; ++i)
		if (bt_addr_eq(known[i].address, a))
			return &known[i];
	return NULL;
}

static void save_known(void)
{
	FILE *f = fopen(known_path, "w");
	if (!f)
		return;
	for (int i = 0; i < known_count; ++i)
		fprintf(f, "%s %u %04x\n", bt_addr_str(known[i].address), (unsigned)known[i].type, known[i].product);
	fclose(f);
}

static void load_known(void)
{
	FILE *f = fopen(known_path, "r");
	if (!f)
		return;
	char text[32];
	unsigned type, product;
	while (known_count < MAX_KNOWN && fscanf(f, "%31s %u %x", text, &type, &product) == 3)
	{
		known_t *k = &known[known_count];
		if (!bt_addr_parse(text, k->address))
			continue;
		k->type = (uint8_t)type;
		k->product = (uint16_t)product;
		++known_count;
	}
	fclose(f);
}

static void remember(const bt_addr_t a, uint8_t type, uint16_t product)
{
	known_t *k = find_known(a);
	if (!k)
	{
		if (known_count == MAX_KNOWN)
		{
			memmove(&known[0], &known[1], sizeof(known_t) * (MAX_KNOWN - 1));
			--known_count;
		}
		k = &known[known_count++];
		memcpy(k->address, a, 6);
	}
	k->type = type;
	k->product = product;
	save_known();
}

// Forgotten here: only taken again when MicroShock connects it by hand
static bt_addr_t forgotten[MAX_KNOWN];
static int forgotten_count;
static char forgotten_path[600];

static int is_forgotten(const bt_addr_t a)
{
	for (int i = 0; i < forgotten_count; ++i)
		if (bt_addr_eq(forgotten[i], a))
			return 1;
	return 0;
}

static void save_forgotten(void)
{
	FILE *f = fopen(forgotten_path, "w");
	if (!f)
		return;
	for (int i = 0; i < forgotten_count; ++i)
		fprintf(f, "%s\n", bt_addr_str(forgotten[i]));
	fclose(f);
}

static void set_forgotten(const bt_addr_t a, int on)
{
	for (int i = 0; i < forgotten_count; ++i)
		if (bt_addr_eq(forgotten[i], a))
		{
			if (on)
				return;
			memmove(&forgotten[i], &forgotten[i + 1], sizeof(bt_addr_t) * (forgotten_count - i - 1));
			--forgotten_count;
			save_forgotten();
			return;
		}
	if (!on)
		return;
	if (forgotten_count == MAX_KNOWN)
	{
		memmove(&forgotten[0], &forgotten[1], sizeof(bt_addr_t) * (MAX_KNOWN - 1));
		--forgotten_count;
	}
	memcpy(forgotten[forgotten_count++], a, 6);
	save_forgotten();
}

static void load_forgotten(void)
{
	FILE *f = fopen(forgotten_path, "r");
	if (!f)
		return;
	char text[32];
	while (forgotten_count < MAX_KNOWN && fscanf(f, "%31s", text) == 1)
		if (bt_addr_parse(text, forgotten[forgotten_count]))
			++forgotten_count;
	fclose(f);
}

// Asked for with jc2-connect: taken (and paired here) as soon as it's heard
static bt_addr_t wanted[MAX_KNOWN];
static int wanted_count;

static int is_wanted(const bt_addr_t a)
{
	for (int i = 0; i < wanted_count; ++i)
		if (bt_addr_eq(wanted[i], a))
			return 1;
	return 0;
}

static void set_wanted(const bt_addr_t a, int on)
{
	for (int i = 0; i < wanted_count; ++i)
		if (bt_addr_eq(wanted[i], a))
		{
			if (!on)
			{
				memmove(&wanted[i], &wanted[i + 1], sizeof(bt_addr_t) * (wanted_count - i - 1));
				--wanted_count;
			}
			return;
		}
	if (on && wanted_count < MAX_KNOWN)
		memcpy(wanted[wanted_count++], a, 6);
}

typedef struct
{
	bt_addr_t address;
	uint8_t type;
	uint16_t product;
	int fresh;
	uint8_t host[7]; // what it last advertised: the host it's paired with, and the wake byte, for the log
} seen_t;
static seen_t seen[16];
static int seen_count;

static seen_t *find_seen(const bt_addr_t a)
{
	for (int i = 0; i < seen_count; ++i)
		if (bt_addr_eq(seen[i].address, a))
			return &seen[i];
	return NULL;
}

// ---- The connected ones -------------------------------------------------------------------------------------------

enum
{
	FREE,
	CONNECTING,
	MTU,
	DISCOVERING,
	STARTING,
	STREAMING,
};

typedef struct
{
	uint8_t data[80];
	uint8_t len;
	int cccd;
	uint16_t handle;
} step_t;

typedef struct
{
	int state;
	bt_addr_t address;
	uint8_t type;
	uint16_t product;
	int fresh;
	int automatic;
	uint16_t handle;
	uint64_t since;
	uint16_t input, command, response, rumble; // value handles, 0 when not found
	uint16_t next_discover;
	step_t steps[20];
	int step_count, step;
	int waiting;
	uint64_t waiting_since;
	unsigned reports;
	uint16_t interval;
	uint16_t wanted_interval; // from jc2-interval; 0: FAST_INTERVAL
	uint8_t out[64];
	uint8_t out_len;
	int out_waiting;
} pad_t;
static pad_t pads[MAX_PADS];
static int connecting = -1;
static int scan_for_mainc;
static int listening_on;
static uint64_t stats_since;
static char folder[512];

static const char *product_name(uint16_t product)
{
	switch (product)
	{
	case PID_JOYCON_L:
		return "Joy-Con 2 (L)";
	case PID_JOYCON_R:
		return "Joy-Con 2 (R)";
	case PID_PRO:
		return "Pro Controller 2";
	case PID_GAMECUBE:
		return "GameCube Controller (Switch 2)";
	default:
		return "Switch 2 controller";
	}
}

static pad_t *pad_by_handle(uint16_t handle)
{
	for (int i = 0; i < MAX_PADS; ++i)
		if (pads[i].state >= MTU && pads[i].handle == handle)
			return &pads[i];
	return NULL;
}

static pad_t *pad_by_address(const bt_addr_t a)
{
	for (int i = 0; i < MAX_PADS; ++i)
		if (pads[i].state != FREE && bt_addr_eq(pads[i].address, a))
			return &pads[i];
	return NULL;
}

static pad_t *free_pad(void)
{
	for (int i = 0; i < MAX_PADS; ++i)
		if (pads[i].state == FREE)
			return &pads[i];
	return NULL;
}

int joycon2_owns(uint16_t handle)
{
	return pad_by_handle(handle) != NULL;
}

static void say_pad(const char *key, const pad_t *pad, const char *rest)
{
	char line[160];
	snprintf(line, sizeof(line), "%s%s%s", bt_addr_str(pad->address), rest ? "|" : "", rest ? rest : "");
	say(key, line);
}

// ---- Listening for them -------------------------------------------------------------------------------------------

// A quiet passive scan while a pad is free, so a paired one that wakes is heard and taken. Light while something
// streams, so it takes little of that link's radio time.
void joycon2_listen(void)
{
	if (scan_for_mainc || connecting >= 0 || !hci_working)
		return;
	int streaming = hid_connected();
	for (int i = 0; i < MAX_PADS; ++i)
		streaming |= pads[i].state != FREE;
	if (!free_pad() || (known_count == 0 && wanted_count == 0))
	{
		if (listening_on)
			le_scan(0, 0, 0, 0);
		listening_on = 0;
		return;
	}
	const int want = streaming ? 2 : 1;
	if (listening_on == want)
		return;
	if (streaming)
		le_scan(1, 0, 0x0200, 0x0018); // 15 ms of every 320 ms
	else
		le_scan(1, 0, 0x0060, 0x0030); // 30 ms of every 60 ms
	listening_on = want;
}

void joycon2_scan_owner(int mainc)
{
	scan_for_mainc = mainc;
	listening_on = 0;
	if (!mainc)
	{
		le_scan(0, 0, 0, 0);
		joycon2_listen();
	}
}

// ---- Connecting ---------------------------------------------------------------------------------------------------

static void close_pad(pad_t *pad, const char *failed)
{
	const int was = pad->state;
	if (connecting >= 0 && &pads[connecting] == pad)
		connecting = -1;
	if (failed && !pad->automatic)
		say_pad("jc2-failed", pad, failed);
	if (was == STREAMING)
		say_pad("jc2-closed", pad, NULL);
	memset(pad, 0, sizeof(*pad));
	joycon2_listen();
}

static void connect_pad(const bt_addr_t a, uint8_t type, uint16_t product, int fresh, int automatic)
{
	if (pad_by_address(a) || connecting >= 0)
	{
		if (connecting >= 0 && !automatic && !pad_by_address(a))
		{
			char line[64];
			snprintf(line, sizeof(line), "%s|busy", bt_addr_str(a));
			say("jc2-failed", line);
		}
		return;
	}
	pad_t *pad = free_pad();
	if (!pad)
	{
		if (!automatic)
		{
			char line[64];
			snprintf(line, sizeof(line), "%s|full", bt_addr_str(a));
			say("jc2-failed", line);
		}
		return;
	}
	memset(pad, 0, sizeof(*pad));
	pad->state = CONNECTING;
	memcpy(pad->address, a, 6);
	pad->type = type;
	pad->product = product;
	pad->fresh = fresh;
	pad->automatic = automatic;
	pad->since = bt_now_ms();
	connecting = (int)(pad - pads);
	if (listening_on)
		le_scan(0, 0, 0, 0);
	listening_on = 0;
	const le_conn_params_t p = { 0x0030, 0x0030, FAST_INTERVAL, FAST_INTERVAL, 0, SUPERVISION_TIMEOUT };
	le_connect(a, type, &p);
	log_line("connecting to %s (%s, %s)", bt_addr_str(a), product_name(product), fresh ? "to pair" : "paired");
}

void joycon2_create_failed(uint8_t status)
{
	if (connecting < 0)
		return;
	char why[16];
	snprintf(why, sizeof(why), "%02x", status);
	log_line("%s: connecting refused (0x%02x)", bt_addr_str(pads[connecting].address), status);
	close_pad(&pads[connecting], why);
}

// ---- GATT ---------------------------------------------------------------------------------------------------------

static void discover_from(pad_t *pad, uint16_t start)
{
	uint8_t r[7] = { 0x08 };
	wr16(r + 1, start);
	wr16(r + 3, 0xFFFF);
	wr16(r + 5, 0x2803); // characteristic declarations
	pad->next_discover = start;
	pad->waiting_since = bt_now_ms();
	att_send(pad->handle, r, 7);
}

static void add_command(pad_t *pad, uint8_t command, uint8_t sub, const uint8_t *data, uint8_t len)
{
	if (pad->step_count == (int)(sizeof(pad->steps) / sizeof(pad->steps[0])))
		return;
	step_t *s = &pad->steps[pad->step_count++];
	memset(s, 0, sizeof(*s));
	const uint8_t header[8] = { command, 0x91, 0x01, sub, 0x00, len, 0x00, 0x00 };
	memcpy(s->data, header, 8);
	if (len)
		memcpy(s->data + 8, data, len);
	s->len = (uint8_t)(8 + len);
}

static void add_read(pad_t *pad, uint32_t address)
{
	const uint8_t data[8] = { 0x40, 0x7E, 0x00, 0x00, (uint8_t)address, (uint8_t)(address >> 8), (uint8_t)(address >> 16), (uint8_t)(address >> 24) };
	add_command(pad, 0x02, 0x04, data, sizeof(data));
}

static void add_notify(pad_t *pad, uint16_t value_handle)
{
	step_t *s = &pad->steps[pad->step_count++];
	memset(s, 0, sizeof(*s));
	s->cccd = 1;
	s->handle = (uint16_t)(value_handle + 1); // its configuration comes right after its value
	s->data[0] = 0x01;
	s->data[1] = 0x00;
	s->len = 2;
}

static void plan_start(pad_t *pad)
{
	pad->step_count = pad->step = 0;
	add_notify(pad, pad->response);
	add_read(pad, 0x13000);
	add_read(pad, 0x13040);
	add_read(pad, 0x13080);
	add_read(pad, 0x130C0);
	add_read(pad, 0x1FC040);
	add_read(pad, 0x1FC080);
	if (pad->fresh)
	{
		uint8_t host[14] = { 0x00, 0x02 };
		for (int i = 0; i < 6; ++i)
			host[2 + i] = host[8 + i] = hci_local_addr[i];
		add_command(pad, 0x15, 0x01, host, sizeof(host));
		add_command(pad, 0x15, 0x04, PAIR_KEY_1, sizeof(PAIR_KEY_1));
		add_command(pad, 0x15, 0x02, PAIR_KEY_2, sizeof(PAIR_KEY_2));
		const uint8_t done = 0x00;
		add_command(pad, 0x15, 0x03, &done, 1);
	}
	const uint8_t lights[8] = { pad->product == PID_JOYCON_L ? 0x01 : pad->product == PID_JOYCON_R ? 0x03 : 0x0F };
	add_command(pad, 0x09, 0x07, lights, sizeof(lights));
	const uint8_t features[4] = { FEATURES, 0x00, 0x00, 0x00 };
	add_command(pad, 0x0C, 0x02, features, sizeof(features));
	add_command(pad, 0x0C, 0x04, features, sizeof(features));
	add_notify(pad, pad->input);
	pad->state = STARTING;
}

static void next_step(pad_t *pad)
{
	while (pad->state == STARTING && !pad->waiting)
	{
		if (pad->step >= pad->step_count)
		{
			pad->state = STREAMING;
			set_wanted(pad->address, 0);
			if (pad->fresh || !find_known(pad->address))
			{
				remember(pad->address, pad->type, pad->product);
				say("paired", bt_addr_str(pad->address));
			}
			char rest[32];
			snprintf(rest, sizeof(rest), "%04x|%d", pad->product, pad->fresh);
			say_pad("jc2-open", pad, rest);
			log_line("%s streams: %s, interval %u x 1.25 ms", bt_addr_str(pad->address), product_name(pad->product), pad->interval);
			joycon2_listen();
			return;
		}
		step_t *s = &pad->steps[pad->step];
		uint8_t pdu[3 + 80];
		pdu[0] = s->cccd ? 0x12 : 0x52; // a write with response for the switch, a command without
		wr16(pdu + 1, s->cccd ? s->handle : pad->command);
		memcpy(pdu + 3, s->data, s->len);
		att_send(pad->handle, pdu, 3 + s->len);
		pad->waiting = 1;
		pad->waiting_since = bt_now_ms();
	}
}

static void step_done(pad_t *pad)
{
	pad->waiting = 0;
	++pad->step;
	next_step(pad);
}

static void output_pump(pad_t *pad)
{
	if (!pad->out_waiting || pad->state != STREAMING || !pad->rumble)
		return;
	uint8_t pdu[3 + 64] = { 0x52 };
	wr16(pdu + 1, pad->rumble);
	memcpy(pdu + 3, pad->out, pad->out_len);
	att_send(pad->handle, pdu, 3 + pad->out_len);
	pad->out_waiting = 0;
}

static void say_hex(const char *key, const char *prefix, const uint8_t *data, int len)
{
	static char line[40 + 520 * 2];
	static const char digits[] = "0123456789abcdef";
	int pos = snprintf(line, sizeof(line), "%s", prefix);
	for (int i = 0; i < len && pos + 3 < (int)sizeof(line); ++i)
	{
		line[pos++] = digits[data[i] >> 4];
		line[pos++] = digits[data[i] & 15];
	}
	line[pos] = 0;
	say(key, line);
}

static void discovery_done(pad_t *pad)
{
	log_line("%s: characteristics found: input %d, command %d, answers %d, rumble %d", bt_addr_str(pad->address), pad->input != 0,
	  pad->command != 0, pad->response != 0, pad->rumble != 0);
	if (!pad->input || !pad->command || !pad->response)
	{
		pad->automatic = 0;
		say_pad("jc2-failed", pad, "not a Switch 2 controller");
		hci_disconnect(pad->handle, 0x13);
		return;
	}
	plan_start(pad);
	next_step(pad);
}

void joycon2_att(uint16_t handle, const uint8_t *d, int len)
{
	pad_t *pad = pad_by_handle(handle);
	if (!pad || len < 1)
		return;
	switch (d[0])
	{
	case 0x03: // Exchange MTU Response
		if (pad->state == MTU)
		{
			log_line("%s: MTU %u", bt_addr_str(pad->address), len >= 3 ? rd16(d + 1) : 0);
			pad->state = DISCOVERING;
			discover_from(pad, 0x0001);
		}
		return;
	case 0x09: // Read By Type Response: characteristic declarations
	{
		if (pad->state != DISCOVERING || len < 2)
			return;
		const int each = d[1];
		uint16_t last = 0;
		for (int at = 2; each >= 7 && at + each <= len; at += each)
		{
			last = rd16(d + at);
			const uint16_t value = rd16(d + at + 3);
			if (each != 21)
				continue; // a 16-bit UUID: not one of Nintendo's
			const uint8_t *uuid = d + at + 5;
			uint8_t want[16];
			uuid_bytes(UUID_INPUT, want);
			if (!memcmp(uuid, want, 16))
				pad->input = value;
			uuid_bytes(UUID_COMMAND, want);
			if (!memcmp(uuid, want, 16))
				pad->command = value;
			uuid_bytes(UUID_RESPONSE, want);
			if (!memcmp(uuid, want, 16))
				pad->response = value;
			for (size_t i = 0; i < sizeof(UUID_RUMBLE) / sizeof(UUID_RUMBLE[0]); ++i)
			{
				uuid_bytes(UUID_RUMBLE[i], want);
				if (!memcmp(uuid, want, 16))
					pad->rumble = value;
			}
		}
		if (last && last < 0xFFFF)
			discover_from(pad, (uint16_t)(last + 1));
		else
			discovery_done(pad);
		return;
	}
	case 0x01: // Error Response
		if (len < 5)
			return;
		if (pad->state == MTU && d[1] == 0x02)
		{
			pad->state = DISCOVERING;
			discover_from(pad, 0x0001);
		}
		else if (pad->state == DISCOVERING && d[1] == 0x08)
			discovery_done(pad); // attribute not found: that was all of them
		else if (pad->state == STARTING && pad->waiting && d[1] == 0x12)
		{
			log_line("%s: switching notifications on: ATT error 0x%02x", bt_addr_str(pad->address), d[4]);
			step_done(pad);
		}
		return;
	case 0x13: // Write Response: a notification switch is on
		if (pad->state == STARTING && pad->waiting && pad->steps[pad->step].cccd)
			step_done(pad);
		return;
	case 0x1B: // Notification
	case 0x1D: // Indication (le.c confirmed it)
	{
		if (len < 3)
			return;
		const uint16_t value_handle = rd16(d + 1);
		const uint8_t *value = d + 3;
		const int n = len - 3;
		if (value_handle == pad->input)
		{
			if (pad->state != STREAMING)
				return;
			++pad->reports;
			char prefix[24];
			snprintf(prefix, sizeof(prefix), "%s ", bt_addr_str(pad->address));
			say_hex("jc2-in", prefix, value, n);
			output_pump(pad);
		}
		else if (value_handle == pad->response)
		{
			if (pad->state != STARTING || !pad->waiting || pad->steps[pad->step].cccd || n < 2)
				return;
			const step_t *s = &pad->steps[pad->step];
			if (value[0] != s->data[0])
				return;
			if (s->data[0] == 0x15)
			{
				char hex[3 * 24 + 1] = { 0 };
				for (int i = 0; i < n && i < 24; ++i)
					snprintf(hex + 3 * i, 4, "%02x ", value[i]);
				log_line("%s: pairing step %02x answered: %s", bt_addr_str(pad->address), s->data[3], hex);
			}
			if (s->data[0] == 0x02 && n >= 16)
			{
				const uint32_t address = rd32(value + 12);
				char prefix[48];
				snprintf(prefix, sizeof(prefix), "%s|%x|", bt_addr_str(pad->address), address);
				say_hex("jc2-mem", prefix, value + 16, n - 16);
			}
			step_done(pad);
		}
		return;
	}
	default:
		return;
	}
}

// ---- Link events --------------------------------------------------------------------------------------------------

void joycon2_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, uint16_t interval)
{
	pad_t *pad = pad_by_address(addr);
	if (!pad || pad->state != CONNECTING)
	{
		if (!status)
		{
			// Came in after we gave up on it
			log_line("%s connected after all, but nobody waits for it: hung up", bt_addr_str(addr));
			hci_disconnect(handle, 0x13);
		}
		return;
	}
	if (status)
	{
		char why[16];
		snprintf(why, sizeof(why), "%02x", status);
		close_pad(pad, why);
		return;
	}
	pad->handle = handle;
	pad->interval = interval;
	pad->state = MTU;
	connecting = -1;
	log_line("%s connected: interval %u x 1.25 ms", bt_addr_str(addr), interval);
	if (interval != FAST_INTERVAL)
		le_update(handle, FAST_INTERVAL, FAST_INTERVAL, 0, SUPERVISION_TIMEOUT);
	uint8_t mtu[3] = { 0x02 };
	wr16(mtu + 1, ATT_MTU_WANTED);
	att_send(handle, mtu, 3);
	pad->waiting_since = bt_now_ms();
	joycon2_listen();
}

void joycon2_updated(uint16_t handle, uint8_t status, uint16_t interval)
{
	pad_t *pad = pad_by_handle(handle);
	if (!pad)
		return;
	if (!status)
		pad->interval = interval;
	log_line("%s: interval now %u x 1.25 ms (status 0x%02x)", bt_addr_str(pad->address), pad->interval, status);
}

// A Joy-Con 2 asks for a slower link: a longer interval, or peripheral latency (it skips connection events). Taken
// as asked, that halves the reports: 15 ms, or 7.5 ms with latency 1, is 66 a second. Keep 7.5 ms (or what
// jc2-interval asked for) with latency 0.
int joycon2_param_request(uint16_t handle, uint16_t *min, uint16_t *max, uint16_t *latency, uint16_t *timeout)
{
	pad_t *pad = pad_by_handle(handle);
	if (!pad)
		return 0;
	const uint16_t want = pad->wanted_interval ? pad->wanted_interval : FAST_INTERVAL;
	log_line("%s asks for interval %u-%u, latency %u, timeout %u: keeping %u, latency 0", bt_addr_str(pad->address),
	         *min, *max, *latency, *timeout, want);
	*min = want;
	*max = want;
	*latency = 0;
	*timeout = SUPERVISION_TIMEOUT;
	return 1;
}

void joycon2_disconnected(uint16_t handle, uint8_t reason)
{
	pad_t *pad = pad_by_handle(handle);
	if (!pad)
		return;
	log_line("%s hung up: reason 0x%02x", bt_addr_str(pad->address), reason);
	close_pad(pad, pad->state == STREAMING ? NULL : "hung up while starting");
}

// ---- The helper's side --------------------------------------------------------------------------------------------

void joycon2_init(const char *controllers_folder)
{
	snprintf(folder, sizeof(folder), "%s", controllers_folder);
}

void joycon2_ready(void)
{
	snprintf(known_path, sizeof(known_path), "%s/joycon2-%s.txt", folder, bt_addr_str_delim(hci_local_addr, '-'));
	snprintf(forgotten_path, sizeof(forgotten_path), "%s/joycon2-%s-forgotten.txt", folder, bt_addr_str_delim(hci_local_addr, '-'));
	known_count = forgotten_count = 0;
	load_known();
	load_forgotten();
	for (int i = 0; i < known_count; ++i)
		say("paired", bt_addr_str(known[i].address));
	joycon2_listen();
}

int joycon2_advertisement(const bt_addr_t addr, uint8_t type, const uint8_t *data, int length, char *name, size_t name_size)
{
	for (int at = 0; at + 1 < length;)
	{
		const int field = data[at];
		if (!field || at + 1 + field > length)
			break;
		const uint8_t kind = data[at + 1];
		const uint8_t *m = data + at + 2;
		const int n = field - 1;
		at += 1 + field;
		if (kind != 0xFF || n < 0x12 || rd16(m) != NINTENDO_COMPANY || rd16(m + 5) != NINTENDO_VENDOR)
			continue;
		const uint16_t product = rd16(m + 7);
		if (product < 0x2060)
			continue;
		int fresh = 1, ours = 1;
		for (int i = 0; i < 6; ++i)
		{
			fresh &= m[0x0C + i] == 0;
			ours &= m[0x0C + i] == hci_local_addr[i];
		}
		seen_t *s = find_seen(addr);
		uint8_t host[7];
		memcpy(host, m + 0x0C, 6);
		host[6] = m[0x0B];
		if (!s || memcmp(s->host, host, 7) != 0)
			log_line("%s advertises: %s, paired with %s%s, byte 0x0B %02x", bt_addr_str(addr), product_name(product),
			  fresh ? "nothing" : bt_addr_str(m + 0x0C), ours ? " (this dongle)" : "", m[0x0B]);
		if (!s && seen_count < (int)(sizeof(seen) / sizeof(seen[0])))
		{
			s = &seen[seen_count++];
			memset(s, 0, sizeof(*s));
		}
		if (s)
			memcpy(s->host, host, 7);
		if (s)
		{
			memcpy(s->address, addr, 6);
			s->type = type;
			s->product = product;
			s->fresh = !ours;
		}
		if (name && name_size)
			snprintf(name, name_size, "%s%s", product_name(product), fresh ? "" : ours ? " (paired here)" : " (paired elsewhere)");
		if (!pad_by_address(addr) && ((ours && !is_forgotten(addr)) || is_wanted(addr)))
		{
			if (ours && !find_known(addr))
				remember(addr, type, product);
			connect_pad(addr, type, product, !ours, !is_wanted(addr));
		}
		return 1;
	}
	return 0;
}

int joycon2_command(const char *line)
{
	char word[16] = { 0 };
	char rest[600] = { 0 };
	if (sscanf(line, "%15s %599[^\n]", word, rest) < 1)
		return 0;
	bt_addr_t address;
	if (strcmp(word, "disconnect") == 0)
	{
		if (bt_addr_parse(rest, address))
		{
			pad_t *pad = pad_by_address(address);
			if (!pad)
				return 0;
			if (pad->state >= MTU)
				hci_disconnect(pad->handle, 0x13);
			set_forgotten(address, 1);
			return 1;
		}
		for (int i = 0; i < MAX_PADS; ++i)
			if (pads[i].state >= MTU)
				hci_disconnect(pads[i].handle, 0x13);
		return 0;
	}
	if (strcmp(word, "connect") == 0 || strcmp(word, "forget") == 0)
	{
		if (!bt_addr_parse(rest, address))
			return 0;
		known_t *k = find_known(address);
		seen_t *s = find_seen(address);
		if (!k && !s)
			return 0;
		if (word[0] == 'c')
		{
			set_forgotten(address, 0);
			if (s)
				connect_pad(address, s->type, s->product, s->fresh, 0);
			else
				connect_pad(address, k->type, k->product, 0, 0);
			return 1;
		}
		pad_t *pad = pad_by_address(address);
		if (pad && pad->state >= MTU)
			hci_disconnect(pad->handle, 0x13);
		else if (pad)
		{
			le_connect_cancel();
			close_pad(pad, NULL);
		}
		if (k)
		{
			memmove(k, k + 1, sizeof(known_t) * (known_count - (k - known) - 1));
			--known_count;
			save_known();
		}
		set_forgotten(address, 1);
		set_wanted(address, 0);
		say("forgot", bt_addr_str(address));
		return 1;
	}
	if (strcmp(word, "jc2-connect") == 0)
	{
		if (!bt_addr_parse(rest, address))
			return 1;
		set_forgotten(address, 0);
		if (pad_by_address(address))
			return 1;
		set_wanted(address, 1);
		seen_t *s = find_seen(address);
		if (s)
			connect_pad(address, s->type, s->product, s->fresh, 0);
		joycon2_listen();
		return 1;
	}
	if (strcmp(word, "jc2-out") == 0 || strcmp(word, "jc2-interval") == 0)
	{
		char text[24] = { 0 }, more[560] = { 0 };
		if (sscanf(rest, "%23s %559[^\n]", text, more) < 2 || !bt_addr_parse(text, address))
			return 1;
		pad_t *pad = pad_by_address(address);
		if (!pad || pad->state != STREAMING)
			return 1;
		if (word[4] == 'o')
		{
			int n = 0;
			const char *t = more;
			while (t[0] && t[1] && n < (int)sizeof(pad->out))
			{
				unsigned v;
				if (sscanf(t, "%2x", &v) != 1)
					break;
				pad->out[n++] = (uint8_t)v;
				t += 2;
			}
			pad->out_len = (uint8_t)n;
			pad->out_waiting = n > 0;
			output_pump(pad);
		}
		else
		{
			unsigned min = 0, max = 0;
			if (sscanf(more, "%u %u", &min, &max) == 2 && min && max >= min)
			{
				log_line("%s: asking for interval %u-%u x 1.25 ms", bt_addr_str(pad->address), min, max);
				pad->wanted_interval = (uint16_t)min;
				le_update(pad->handle, (uint16_t)min, (uint16_t)max, 0, SUPERVISION_TIMEOUT);
			}
		}
		return 1;
	}
	return 0;
}

void joycon2_poll(void)
{
	const uint64_t now = bt_now_ms();
	for (int i = 0; i < MAX_PADS; ++i)
	{
		pad_t *pad = &pads[i];
		if (pad->state == CONNECTING && now - pad->since > CONNECT_TIMEOUT_MS)
		{
			log_line("%s didn't answer: connection given up", bt_addr_str(pad->address));
			le_connect_cancel();
			close_pad(pad, "not answering: turn it on, or put it in pairing mode");
			continue;
		}
		if ((pad->state == MTU || pad->state == DISCOVERING) && now - pad->waiting_since > DISCOVER_TIMEOUT_MS)
		{
			log_line("%s: no answer while looking at it: hung up", bt_addr_str(pad->address));
			hci_disconnect(pad->handle, 0x13);
			pad->waiting_since = now;
			continue;
		}
		if (pad->state == STARTING && pad->waiting && now - pad->waiting_since > ANSWER_TIMEOUT_MS)
		{
			log_line("%s: step %d (command %02x) unanswered, going on", bt_addr_str(pad->address), pad->step, pad->steps[pad->step].data[0]);
			step_done(pad);
		}
		output_pump(pad);
	}
	if (!stats_since)
		stats_since = now;
	if (now - stats_since >= 1000)
	{
		const double seconds = (now - stats_since) / 1000.0;
		static unsigned ticks;
		++ticks;
		for (int i = 0; i < MAX_PADS; ++i)
			if (pads[i].state == STREAMING)
			{
				char rest[32];
				snprintf(rest, sizeof(rest), "%.0f|%u", pads[i].reports / seconds, pads[i].interval);
				say_pad("jc2-stats", &pads[i], rest);
				if (ticks % 10 == 0)
					log_line("%s: %.0f reports/s, interval %u x 1.25 ms", bt_addr_str(pads[i].address), pads[i].reports / seconds, pads[i].interval);
			}
		for (int i = 0; i < MAX_PADS; ++i)
			pads[i].reports = 0;
		stats_since = now;
	}
	joycon2_listen();
}

void joycon2_close(void)
{
	for (int i = 0; i < MAX_PADS; ++i)
		if (pads[i].state >= MTU)
			hci_disconnect(pads[i].handle, 0x13);
}
