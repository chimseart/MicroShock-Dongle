// Intel Bluetooth firmware loading (TLV-version chips: Typhoon Peak onwards, BlazarI included). Intel's firmware
// files go to the chip unmodified; the chip checks Intel's signatures itself.
//
// How these chips start, as Bumble's bumble/drivers/intel.py (Apache 2.0) and Linux's btintel driver describe it:
// - Read Version (0xFC05 0xFF) answers with TLVs: 0x10 CNVI, 0x11 CNVR, 0x12 hardware info (platform, variant),
//   0x1C mode (1 bootloader, 2 intermediate, 3 operational), 0x2F secure boot engine (0 RSA, 1 ECDSA), 0x50 firmware ID.
// - A .sfi file: an RSA header (644 bytes: CSS header 128, public key 256 at 128, signature 256 at 388), then an
//   ECDSA header (320 bytes at 644: CSS header 128, public key 96 at 772, signature 96 at 868), then from 964 a
//   stream of HCI commands. They go to the chip with Secure Send (0xFC09), each piece at most 252 bytes after its
//   type byte: 0x00 CSS header, 0x03 public key, 0x02 signature (of the engine the chip uses), 0x01 commands. The
//   commands are sent in runs that end on a 4-byte boundary; Write Boot Params (0xFC0E) in them carries the address
//   to boot from.
// - The chip says it has it all with vendor event 0xFF 0x06; Intel Reset (0xFC01: 00 01 00 01 <boot address>) boots
//   it, and vendor event 0xFF 0x02 says it has.
// - BlazarI (variant 0x1E and on) does this twice from its bootloader: first an "IML" image (ibt-<cnvi>-<cnvr>-iml.sfi)
//   which takes it to the intermediate mode, then the firmware (ibt-<cnvi>-<cnvr>-<firmware ID>.sfi).
// - Then the device configuration (.ddc): records <length> <id, 2 bytes> <value>, each sent whole with 0xFC8B.
// - In the bootloader, Secure Send goes on the bulk OUT pipe, and events can come on bulk IN (transport_intel_boot).

#include "bt.h"

#include <stdio.h>
#include <stdlib.h>

#define FRAGMENT 252
#define WAIT_MS 5000

static struct
{
	void (*done)(int ok, const char *why);
	int busy;
	// What the chip said
	uint16_t cnvi, cnvr;
	uint8_t variant, mode, sbe;
	int have_sbe;
	char fw_id[16];
	// The image on its way
	uint8_t *image;
	size_t len;
	int iml;
	int phase; // 0 CSS, 1 public key, 2 signature, 3 commands
	const uint8_t *seg;
	size_t seg_len, seg_at;
	uint8_t seg_type;
	size_t pos, frag; // the command stream: where the next run starts, and its length so far
	uint32_t boot_address;
	unsigned pieces;
	int sent_all, downloaded, booting, booted;
	uint64_t waiting_since;
	// Configuration
	uint8_t *ddc;
	size_t ddc_len, ddc_at;
} I;

static void read_version(void);

static void finish(int ok, const char *why)
{
	free(I.image);
	I.image = NULL;
	free(I.ddc);
	I.ddc = NULL;
	I.busy = 0;
	transport_intel_boot(0);
	if (I.done)
		I.done(ok, why);
}

#define STOP(why)          \
	do                     \
	{                      \
		finish(0, why);    \
		return;            \
	} while (0)

// The CNVI/CNVR TLVs packed into the four hex digits of the firmware names (as Bumble and Linux do)
static uint16_t name_id(uint32_t v)
{
	return (uint16_t)(((v >> 0) & 0xF) << 12 | ((v >> 4) & 0xF) << 0 | ((v >> 8) & 0xF) << 4 | ((v >> 24) & 0xF) << 8);
}

// ---- The device configuration -------------------------------------------------------------------------------------

static void next_ddc(void);

static void ddc_done(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (status)
		log_line("intel: configuration record refused (0x%02x), going on", status);
	next_ddc();
}

static void next_ddc(void)
{
	if (!I.ddc || I.ddc_at >= I.ddc_len)
	{
		log_line("intel: running, configuration applied");
		finish(1, NULL);
		return;
	}
	const size_t n = 1 + (size_t)I.ddc[I.ddc_at];
	if (I.ddc_at + n > I.ddc_len || n > 255)
	{
		log_line("intel: configuration file ends early");
		finish(1, NULL);
		return;
	}
	const size_t at = I.ddc_at;
	I.ddc_at += n;
	hci_cmd(0xFC8B, I.ddc + at, (int)n, ddc_done, NULL);
}

static void load_ddc(void)
{
	char name[64];
	if (I.fw_id[0])
		snprintf(name, sizeof(name), "ibt-%04x-%04x-%s.ddc", I.cnvi, I.cnvr, I.fw_id);
	else
		snprintf(name, sizeof(name), "ibt-%04x-%04x.ddc", I.cnvi, I.cnvr);
	I.ddc = app_firmware(name, &I.ddc_len);
	I.ddc_at = 0;
	log_line("intel: configuration %s: %s", name, I.ddc ? "found" : "none");
	next_ddc();
}

// ---- Secure Send --------------------------------------------------------------------------------------------------

static void send_next(void);

static uint64_t piece_sent_at;

static void piece_done(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx, (void)ret, (void)len;
	if (I.pieces <= 5 || status)
		log_line("intel: piece %u (type 0x%02x) answered 0x%02x after %u ms", I.pieces, I.seg_type, status,
		  (unsigned)(bt_now_ms() - piece_sent_at));
	if (status)
	{
		char why[96];
		snprintf(why, sizeof(why), "the chip refused firmware piece %u (0x%02x)", I.pieces, status);
		STOP(why);
	}
	send_next();
}

// The next run of whole commands ending on a 4-byte boundary, as a segment of type 0x01. 0 when none is left.
static int next_run(void)
{
	while (I.pos + I.frag + 3 <= I.len)
	{
		const uint8_t *cmd = I.image + I.pos + I.frag;
		const uint16_t opcode = rd16(cmd);
		const size_t plen = cmd[2];
		if (I.pos + I.frag + 3 + plen > I.len)
			break;
		if (opcode == 0xFC0E && plen >= 4)
			I.boot_address = rd32(cmd + 3);
		I.frag += 3 + plen;
		if (I.frag % 4 == 0)
		{
			I.seg = I.image + I.pos;
			I.seg_len = I.frag;
			I.seg_at = 0;
			I.seg_type = 0x01;
			I.pos += I.frag;
			I.frag = 0;
			return 1;
		}
	}
	return 0;
}

static void start_phase(void)
{
	// RSA header at 0 (CSS 0, key 128, signature 388), ECDSA header at 644 (CSS 644, key 772, signature 868)
	const int ecdsa = I.sbe == 1;
	static const size_t rsa[3][2] = { { 0, 128 }, { 128, 256 }, { 388, 256 } };
	static const size_t ec[3][2] = { { 644, 128 }, { 772, 96 }, { 868, 96 } };
	static const uint8_t types[3] = { 0x00, 0x03, 0x02 };
	if (I.phase < 3)
	{
		I.seg = I.image + (ecdsa ? ec : rsa)[I.phase][0];
		I.seg_len = (ecdsa ? ec : rsa)[I.phase][1];
		I.seg_at = 0;
		I.seg_type = types[I.phase];
	}
}

static void send_next(void)
{
	for (;;)
	{
		if (I.seg && I.seg_at < I.seg_len)
		{
			uint8_t p[1 + FRAGMENT];
			const size_t n = I.seg_len - I.seg_at < FRAGMENT ? I.seg_len - I.seg_at : FRAGMENT;
			p[0] = I.seg_type;
			memcpy(p + 1, I.seg + I.seg_at, n);
			I.seg_at += n;
			++I.pieces;
			piece_sent_at = bt_now_ms();
			hci_cmd(0xFC09, p, (int)(1 + n), piece_done, NULL);
			return;
		}
		// This segment is done: the next one
		if (I.phase < 2)
		{
			++I.phase;
			start_phase();
			continue;
		}
		if (I.phase == 2)
		{
			I.phase = 3;
			I.pos = 964;
			I.frag = 0;
		}
		if (next_run())
			continue;
		// All of it: the chip says when it has checked it
		I.sent_all = 1;
		I.waiting_since = bt_now_ms();
		log_line("intel: %s sent in %u pieces, boot address 0x%08x; waiting for the chip", I.iml ? "first stage" : "firmware", I.pieces,
		  I.boot_address);
		if (I.downloaded)
			intel_event((const uint8_t *)"\xFF\x01\x06", 3); // it said so already
		return;
	}
}

static void load_image(int iml)
{
	char name[64];
	if (iml)
		snprintf(name, sizeof(name), "ibt-%04x-%04x-iml.sfi", I.cnvi, I.cnvr);
	else if (I.fw_id[0])
		snprintf(name, sizeof(name), "ibt-%04x-%04x-%s.sfi", I.cnvi, I.cnvr, I.fw_id);
	else
		snprintf(name, sizeof(name), "ibt-%04x-%04x.sfi", I.cnvi, I.cnvr);
	free(I.image);
	I.image = app_firmware(name, &I.len);
	if (!I.image)
	{
		char why[128];
		snprintf(why, sizeof(why), "the chip needs %s, which isn't in the firmware folder", name);
		STOP(why);
	}
	if (I.len < 964 || rd32(I.image + 8) != 0x00010000 || I.image[644] != 0x06 || rd32(I.image + 652) != 0x00020000)
		STOP("the Intel firmware file doesn't have the headers expected");
	if (!I.have_sbe)
	{
		I.sbe = 1;
		log_line("intel: the chip didn't say its secure boot engine: taking ECDSA");
	}
	log_line("intel: sending %s (%u bytes, %s signature)", name, (unsigned)I.len, I.sbe == 1 ? "ECDSA" : "RSA");
	I.iml = iml;
	I.phase = 0;
	I.pieces = 0;
	I.boot_address = 0;
	I.sent_all = I.downloaded = I.booting = I.booted = 0;
	start_phase();
	send_next();
}

// ---- Version and boot ---------------------------------------------------------------------------------------------

static void boot(void)
{
	// Intel Reset: reset type 0, patch enable 1, DDC reload 0, boot option 1 (boot address), then the address. The chip
	// boots instead of answering, so this goes straight out and the boot event is waited for.
	uint8_t p[8] = { 0x00, 0x01, 0x00, 0x01 };
	p[4] = (uint8_t)I.boot_address;
	p[5] = (uint8_t)(I.boot_address >> 8);
	p[6] = (uint8_t)(I.boot_address >> 16);
	p[7] = (uint8_t)(I.boot_address >> 24);
	I.booting = 1;
	I.waiting_since = bt_now_ms();
	hci_cmd_unanswered(0xFC01, p, 8);
}

static void got_version(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || !ret)
		STOP("the chip didn't say its version");
	uint32_t cnvi = 0, cnvr = 0;
	I.mode = 0;
	I.have_sbe = 0;
	I.fw_id[0] = 0;
	for (int at = 1; at + 2 <= len;)
	{
		const uint8_t type = ret[at], n = ret[at + 1];
		if (type == 0 || at + 2 + n > len)
			break;
		const uint8_t *v = ret + at + 2;
		switch (type)
		{
		case 0x10:
			if (n >= 4)
				cnvi = rd32(v);
			break;
		case 0x11:
			if (n >= 4)
				cnvr = rd32(v);
			break;
		case 0x12:
			if (n >= 4)
				I.variant = v[2] & 0x3F;
			break;
		case 0x1C:
			I.mode = v[0];
			break;
		case 0x2F:
			I.sbe = v[0];
			I.have_sbe = 1;
			break;
		case 0x50:
		{
			size_t k = 0;
			while (k < n && k + 1 < sizeof(I.fw_id) && v[k])
			{
				I.fw_id[k] = (char)v[k];
				++k;
			}
			I.fw_id[k] = 0;
			break;
		}
		default:
			break;
		}
		at += 2 + n;
	}
	I.cnvi = name_id(cnvi);
	I.cnvr = name_id(cnvr);
	log_line("intel: variant 0x%02x, ibt-%04x-%04x, mode %u (1 bootloader, 2 intermediate, 3 operational), secure boot %s, firmware ID \"%s\"",
	  I.variant, I.cnvi, I.cnvr, I.mode, I.have_sbe ? (I.sbe ? "ECDSA" : "RSA") : "?", I.fw_id);
	if (I.mode == 3)
	{
		transport_intel_boot(0);
		load_ddc();
		return;
	}
	transport_intel_boot(1);
	if (I.mode == 1)
	{
		// BlazarI and newer: the first stage first. Older chips: the firmware straight away.
		load_image(I.variant >= 0x1E);
		return;
	}
	if (I.mode == 2)
	{
		if (!I.fw_id[0])
			snprintf(I.fw_id, sizeof(I.fw_id), "usb"); // our transport
		load_image(0);
		return;
	}
	STOP("the chip is in a mode this loader doesn't know");
}

static void read_version(void)
{
	const uint8_t all = 0xFF;
	hci_cmd(0xFC05, &all, 1, got_version, NULL);
}

void intel_start(void (*done)(int ok, const char *why))
{
	memset(&I, 0, sizeof(I));
	I.done = done;
	I.busy = 1;
	// For testing: JSM_INTEL_RESUME=<cnvi>-<cnvr>-<firmware ID> starts the firmware download straight away, for a chip
	// left waiting in its intermediate stage, which then answers nothing else
	const char *resume = getenv("JSM_INTEL_RESUME");
	unsigned cnvi, cnvr;
	char id[16] = { 0 };
	if (resume && sscanf(resume, "%4x-%4x-%15s", &cnvi, &cnvr, id) == 3)
	{
		I.cnvi = (uint16_t)cnvi;
		I.cnvr = (uint16_t)cnvr;
		snprintf(I.fw_id, sizeof(I.fw_id), "%s", id);
		I.variant = 0x1E;
		I.mode = 2;
		I.sbe = 1;
		I.have_sbe = 1;
		log_line("intel: resuming: firmware download straight away (JSM_INTEL_RESUME)");
		transport_intel_boot(1);
		load_image(0);
		return;
	}
	read_version();
}

void intel_event(const uint8_t *e, int len)
{
	if (!I.busy || len < 3 || e[0] != 0xFF)
		return;
	switch (e[2])
	{
	case 0x06: // Secure Send result: the whole image is in, and checked
		if (len >= 4 && e[3] != 0)
		{
			char why[64];
			snprintf(why, sizeof(why), "the chip rejected the firmware (result 0x%02x)", e[3]);
			STOP(why);
		}
		I.downloaded = 1;
		if (I.sent_all && !I.booting)
		{
			log_line("intel: %s accepted; booting it", I.iml ? "first stage" : "firmware");
			boot();
		}
		return;
	case 0x02: // booted
		if (!I.booting)
			return;
		I.booting = 0;
		I.booted = 1;
		hci_abandon(0xFC01);
		log_line("intel: %s booted", I.iml ? "first stage" : "firmware");
		read_version(); // the next stage, or running
		return;
	default:
		return;
	}
}

int intel_loading(void)
{
	return I.busy;
}

void intel_poll(void)
{
	if (!I.busy)
		return;
	if ((I.sent_all && !I.downloaded) && bt_now_ms() - I.waiting_since > WAIT_MS)
		STOP("the chip never said it had the firmware");
	if (I.booting && bt_now_ms() - I.waiting_since > WAIT_MS)
		STOP("the chip never said it had booted");
}
