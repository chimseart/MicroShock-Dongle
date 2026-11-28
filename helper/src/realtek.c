// Realtek Bluetooth firmware patches: picks the patch for the chip's ROM version out of a patch file.
//
// v1, "Realtech" (the MA550H's driver has it). As Bumble's bumble/drivers/rtk.py (Apache 2.0) reads it:
//   0  "Realtech"   8  fw version (u32)   12  patch count N (u16)
//   14 chip IDs (N x u16), then patch lengths (N x u16), then patch offsets (N x u32)
//   The patch is the one whose chip ID is ROM version + 1; its last 4 bytes are replaced by the fw version.
// v2, "RTBTCore" (the UB600's driver has it):
//   0  "RTBTCore"   8  fw version (8 bytes)   16  section count (u32)
//   each section: opcode (u32), length (u32), then for patch sections (1 snippets, 2 dummy header, 3 security
//   header): subsection count (u16), reserved (u16), and each subsection: eco (u8), priority (u8), key ID (u8),
//   reserved (u8), length (u32), data. The patch is every subsection whose eco is ROM version + 1, highest priority
//   first. Security headers are for chips with secure boot (not the RTL8761B) and are left out.
// Both end in the extension signature 51 04 FD 77.

#include "bt.h"

#include <stdio.h>
#include <stdlib.h>

static const uint8_t EXTENSION_SIG[4] = { 0x51, 0x04, 0xFD, 0x77 };

int realtek_looks_like_patch(const uint8_t *file, size_t size)
{
	return size > 20 && (memcmp(file, "Realtech", 8) == 0 || memcmp(file, "RTBTCore", 8) == 0) && memcmp(file + size - 4, EXTENSION_SIG, 4) == 0;
}

static uint8_t *v1(const uint8_t *f, size_t size, uint8_t rom, size_t *out_len, char *why, size_t why_size)
{
	if (size < 14)
		return snprintf(why, why_size, "patch file too short"), NULL;
	const uint32_t version = rd32(f + 8);
	const unsigned n = rd16(f + 12);
	if (14 + 8 * (size_t)n > size)
		return snprintf(why, why_size, "patch table runs past the end"), NULL;
	for (unsigned i = 0; i < n; ++i)
	{
		const uint16_t chip = rd16(f + 14 + 2 * i);
		const uint16_t length = rd16(f + 14 + 2 * n + 2 * i);
		const uint32_t offset = rd32(f + 14 + 4 * n + 4 * i);
		if (chip != rom + 1)
			continue;
		if (length < 4 || (size_t)offset + length > size)
			return snprintf(why, why_size, "patch %u runs past the end", i), NULL;
		uint8_t *patch = malloc(length);
		if (!patch)
			return snprintf(why, why_size, "out of memory"), NULL;
		memcpy(patch, f + offset, length - 4);
		patch[length - 4] = (uint8_t)version;
		patch[length - 3] = (uint8_t)(version >> 8);
		patch[length - 2] = (uint8_t)(version >> 16);
		patch[length - 1] = (uint8_t)(version >> 24);
		*out_len = length;
		log_line("realtek: v1 patch %u of %u for chip ID %u, %u bytes, fw version 0x%08x", i, n, chip, length, version);
		return patch;
	}
	return snprintf(why, why_size, "no patch for ROM version %u in this file", rom), NULL;
}

typedef struct
{
	const uint8_t *data;
	uint32_t len;
	uint8_t prio;
} piece_t;

static uint8_t *v2(const uint8_t *f, size_t size, uint8_t rom, size_t *out_len, char *why, size_t why_size)
{
	if (size < 20)
		return snprintf(why, why_size, "patch file too short"), NULL;
	const uint32_t sections = rd32(f + 16);
	piece_t pieces[32];
	int count = 0;
	size_t pos = 20;
	for (uint32_t s = 0; s < sections && pos + 8 <= size; ++s)
	{
		const uint32_t opcode = rd32(f + pos), len = rd32(f + pos + 4);
		const size_t body = pos + 8;
		if (body + len > size)
			return snprintf(why, why_size, "section %u runs past the end", s), NULL;
		pos = body + len;
		if (opcode != 1 && opcode != 2)
		{
			if (opcode == 3)
				log_line("realtek: security header left out (secure boot chips only)");
			continue;
		}
		if (len < 4)
			continue;
		const unsigned subs = rd16(f + body);
		size_t p = body + 4;
		for (unsigned i = 0; i < subs && p + 8 <= body + len; ++i)
		{
			const uint8_t eco = f[p], prio = f[p + 1];
			const uint32_t sub_len = rd32(f + p + 4);
			if (p + 8 + sub_len > body + len)
				return snprintf(why, why_size, "subsection runs past its section"), NULL;
			if (eco == rom + 1 && count < (int)(sizeof(pieces) / sizeof(pieces[0])))
			{
				// Highest priority first
				int at = count;
				while (at > 0 && pieces[at - 1].prio < prio)
				{
					pieces[at] = pieces[at - 1];
					--at;
				}
				pieces[at].data = f + p + 8;
				pieces[at].len = sub_len;
				pieces[at].prio = prio;
				++count;
				log_line("realtek: v2 section opcode %u: eco %u, priority %u, %u bytes", opcode, eco, prio, sub_len);
			}
			p += 8 + sub_len;
		}
	}
	if (!count)
		return snprintf(why, why_size, "no patch for ROM version %u in this file", rom), NULL;
	size_t total = 0;
	for (int i = 0; i < count; ++i)
		total += pieces[i].len;
	uint8_t *patch = malloc(total);
	if (!patch)
		return snprintf(why, why_size, "out of memory"), NULL;
	size_t at = 0;
	for (int i = 0; i < count; ++i)
	{
		memcpy(patch + at, pieces[i].data, pieces[i].len);
		at += pieces[i].len;
	}
	*out_len = total;
	return patch;
}

uint8_t *realtek_patch(const uint8_t *file, size_t size, uint8_t rom_version, size_t *out_len, char *why, size_t why_size)
{
	if (!realtek_looks_like_patch(file, size))
		return snprintf(why, why_size, "not a Realtek patch file"), NULL;
	if (memcmp(file, "Realtech", 8) == 0)
		return v1(file, size, rom_version, out_len, why, why_size);
	return v2(file, size, rom_version, out_len, why, why_size);
}
