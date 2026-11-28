// Agyro's own mouse and keyboard, played into Windows with SendInput.
//
// Windows only lets input reach windows of the same or a lower integrity level: started by an administrator
// MicroShock, the helper is one too, and reaches everything.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string.h>

#include "inject.h"

// ---- Keyboard ---------------------------------------------------------------------------------------------------

// HID keyboard usage -> set 1 scan code. 0x100 marks an E0 (extended) key. 0x8000 | VK for the two that have no
// plain scan code. 0 is a usage with nothing to send.
#define E 0x100
#define VK 0x8000
static const unsigned short usage_to_scan[256] = {
	[0x04] = 0x1E, [0x05] = 0x30, [0x06] = 0x2E, [0x07] = 0x20, [0x08] = 0x12, [0x09] = 0x21, [0x0A] = 0x22, [0x0B] = 0x23,
	[0x0C] = 0x17, [0x0D] = 0x24, [0x0E] = 0x25, [0x0F] = 0x26, [0x10] = 0x32, [0x11] = 0x31, [0x12] = 0x18, [0x13] = 0x19,
	[0x14] = 0x10, [0x15] = 0x13, [0x16] = 0x1F, [0x17] = 0x14, [0x18] = 0x16, [0x19] = 0x2F, [0x1A] = 0x11, [0x1B] = 0x2D,
	[0x1C] = 0x15, [0x1D] = 0x2C,
	[0x1E] = 0x02, [0x1F] = 0x03, [0x20] = 0x04, [0x21] = 0x05, [0x22] = 0x06, [0x23] = 0x07, [0x24] = 0x08, [0x25] = 0x09,
	[0x26] = 0x0A, [0x27] = 0x0B,
	[0x28] = 0x1C, [0x29] = 0x01, [0x2A] = 0x0E, [0x2B] = 0x0F, [0x2C] = 0x39, [0x2D] = 0x0C, [0x2E] = 0x0D, [0x2F] = 0x1A,
	[0x30] = 0x1B, [0x31] = 0x2B, [0x32] = 0x2B, [0x33] = 0x27, [0x34] = 0x28, [0x35] = 0x29, [0x36] = 0x33, [0x37] = 0x34,
	[0x38] = 0x35, [0x39] = 0x3A,
	[0x3A] = 0x3B, [0x3B] = 0x3C, [0x3C] = 0x3D, [0x3D] = 0x3E, [0x3E] = 0x3F, [0x3F] = 0x40, [0x40] = 0x41, [0x41] = 0x42,
	[0x42] = 0x43, [0x43] = 0x44, [0x44] = 0x57, [0x45] = 0x58,
	[0x46] = E | 0x37, [0x47] = 0x46, [0x48] = VK | VK_PAUSE, [0x49] = E | 0x52, [0x4A] = E | 0x47, [0x4B] = E | 0x49,
	[0x4C] = E | 0x53, [0x4D] = E | 0x4F, [0x4E] = E | 0x51, [0x4F] = E | 0x4D, [0x50] = E | 0x4B, [0x51] = E | 0x50,
	[0x52] = E | 0x48,
	[0x53] = VK | VK_NUMLOCK, [0x54] = E | 0x35, [0x55] = 0x37, [0x56] = 0x4A, [0x57] = 0x4E, [0x58] = E | 0x1C,
	[0x59] = 0x4F, [0x5A] = 0x50, [0x5B] = 0x51, [0x5C] = 0x4B, [0x5D] = 0x4C, [0x5E] = 0x4D, [0x5F] = 0x47, [0x60] = 0x48,
	[0x61] = 0x49, [0x62] = 0x52, [0x63] = 0x53, [0x64] = 0x56, [0x65] = E | 0x5D,
	[0x68] = 0x64, [0x69] = 0x65, [0x6A] = 0x66, [0x6B] = 0x67, [0x6C] = 0x68, [0x6D] = 0x69, [0x6E] = 0x6A, [0x6F] = 0x6B,
	[0x70] = 0x6C, [0x71] = 0x6D, [0x72] = 0x6E, [0x73] = 0x76,
	// Modifiers, from their bits in the report's first byte
	[0xE0] = 0x1D, [0xE1] = 0x2A, [0xE2] = 0x38, [0xE3] = E | 0x5B, [0xE4] = E | 0x1D, [0xE5] = 0x36, [0xE6] = E | 0x38,
	[0xE7] = E | 0x5C,
};

static uint8_t keys_down[256]; // by usage

static void send_key(uint8_t usage, int down)
{
	const unsigned short code = usage_to_scan[usage];
	if (!code)
		return;
	INPUT input = { 0 };
	input.type = INPUT_KEYBOARD;
	if (code & VK)
	{
		input.ki.wVk = (WORD)(code & 0xFF);
		input.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
	}
	else
	{
		input.ki.wScan = (WORD)(code & 0xFF);
		input.ki.dwFlags = KEYEVENTF_SCANCODE | (code & E ? KEYEVENTF_EXTENDEDKEY : 0) | (down ? 0 : KEYEVENTF_KEYUP);
	}
	SendInput(1, &input, sizeof(input));
}

// ID 1: modifier bits, a reserved byte, then up to 20 keys held
static void keyboard(const uint8_t *data, int len)
{
	uint8_t now[256] = { 0 };
	if (len >= 1)
		for (int bit = 0; bit < 8; ++bit)
			if (data[0] & (1 << bit))
				now[0xE0 + bit] = 1;
	for (int i = 2; i < len; ++i)
		if (data[i] >= 0x04) // 0 none, 1-3 errors
			now[data[i]] = 1;
	// Let go first, so a key that moved to another slot isn't seen twice. Keys go up before their modifiers and come
	// down after them: Tab then Alt is not Alt+Tab. Modifiers are the usages from 0xE0 on.
	for (int u = 0; u < 256; ++u)
		if (keys_down[u] && !now[u])
			send_key((uint8_t)u, 0);
	for (int u = 0xE0; u < 0xE8; ++u)
		if (now[u] && !keys_down[u])
			send_key((uint8_t)u, 1);
	for (int u = 0; u < 0xE0; ++u)
		if (now[u] && !keys_down[u])
			send_key((uint8_t)u, 1);
	memcpy(keys_down, now, sizeof(keys_down));
}

// ---- Media keys -------------------------------------------------------------------------------------------------

static WORD consumer_vk(unsigned usage)
{
	switch (usage)
	{
	case 0xE9: return VK_VOLUME_UP;
	case 0xEA: return VK_VOLUME_DOWN;
	case 0xE2: return VK_VOLUME_MUTE;
	case 0xCD: return VK_MEDIA_PLAY_PAUSE;
	case 0xB5: return VK_MEDIA_NEXT_TRACK;
	case 0xB6: return VK_MEDIA_PREV_TRACK;
	case 0xB7: return VK_MEDIA_STOP;
	case 0x183: return VK_LAUNCH_MEDIA_SELECT;
	case 0x18A: return VK_LAUNCH_MAIL;
	case 0x192: return VK_LAUNCH_APP2;
	case 0x194: return VK_LAUNCH_APP1;
	case 0x221: return VK_BROWSER_SEARCH;
	case 0x223: return VK_BROWSER_HOME;
	case 0x224: return VK_BROWSER_BACK;
	case 0x225: return VK_BROWSER_FORWARD;
	case 0x226: return VK_BROWSER_STOP;
	case 0x227: return VK_BROWSER_REFRESH;
	case 0x22A: return VK_BROWSER_FAVORITES;
	default: return 0;
	}
}

static unsigned media_down[4];

static void send_vk(WORD vk, int down)
{
	if (!vk)
		return;
	INPUT input = { 0 };
	input.type = INPUT_KEYBOARD;
	input.ki.wVk = vk;
	input.ki.dwFlags = KEYEVENTF_EXTENDEDKEY | (down ? 0 : KEYEVENTF_KEYUP);
	SendInput(1, &input, sizeof(input));
}

static int holds(const unsigned *list, unsigned usage)
{
	for (int i = 0; i < 4; ++i)
		if (list[i] == usage)
			return 1;
	return 0;
}

// ID 3: a padding byte, then up to four 16-bit usages held
static void media(const uint8_t *data, int len)
{
	unsigned now[4] = { 0 };
	for (int i = 0; i < 4 && 1 + i * 2 + 1 < len; ++i)
		now[i] = data[1 + i * 2] | data[2 + i * 2] << 8;
	for (int i = 0; i < 4; ++i)
		if (media_down[i] && !holds(now, media_down[i]))
			send_vk(consumer_vk(media_down[i]), 0);
	for (int i = 0; i < 4; ++i)
		if (now[i] && !holds(media_down, now[i]))
			send_vk(consumer_vk(now[i]), 1);
	memcpy(media_down, now, sizeof(media_down));
}

// ---- Mouse ------------------------------------------------------------------------------------------------------

static uint8_t buttons_down;
static int hires; // the wheels report in 1/120 notches, once ID 8 has been set

void inject_set_hires(int on)
{
	hires = on;
}

static void mouse_buttons(uint8_t now)
{
	static const struct
	{
		uint8_t bit;
		DWORD down, up, data;
	} map[] = {
		{ 0x01, MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP, 0 },
		{ 0x02, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP, 0 },
		{ 0x04, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_MIDDLEUP, 0 },
		{ 0x08, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON1 },
		{ 0x10, MOUSEEVENTF_XDOWN, MOUSEEVENTF_XUP, XBUTTON2 },
	};
	for (int i = 0; i < 5; ++i)
	{
		const int was = (buttons_down & map[i].bit) != 0, is = (now & map[i].bit) != 0;
		if (was == is)
			continue;
		INPUT input = { 0 };
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = is ? map[i].down : map[i].up;
		input.mi.mouseData = map[i].data;
		SendInput(1, &input, sizeof(input));
	}
	buttons_down = now;
}

// ID 6: five buttons, X, Y, wheel, horizontal wheel
static void mouse(const uint8_t *data, int len)
{
	if (len < 3)
		return;
	const int dx = (int8_t)data[1], dy = (int8_t)data[2];
	const int wheel = len > 3 ? (int8_t)data[3] : 0, pan = len > 4 ? (int8_t)data[4] : 0;
	if (dx || dy)
	{
		INPUT input = { 0 };
		input.type = INPUT_MOUSE;
		input.mi.dx = dx;
		input.mi.dy = dy;
		input.mi.dwFlags = MOUSEEVENTF_MOVE;
		SendInput(1, &input, sizeof(input));
	}
	mouse_buttons(data[0]);
	const int scale = hires ? 1 : WHEEL_DELTA;
	if (wheel)
	{
		INPUT input = { 0 };
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = MOUSEEVENTF_WHEEL;
		input.mi.mouseData = (DWORD)(wheel * scale);
		SendInput(1, &input, sizeof(input));
	}
	if (pan)
	{
		INPUT input = { 0 };
		input.type = INPUT_MOUSE;
		input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
		input.mi.mouseData = (DWORD)(pan * scale);
		SendInput(1, &input, sizeof(input));
	}
}

// ---- Reports ----------------------------------------------------------------------------------------------------

int inject_agyro_report(const uint8_t *report, int len)
{
	if (len < 1)
		return 0;
	switch (report[0])
	{
	case 1:
		keyboard(report + 1, len - 1);
		return 1;
	case 3:
		media(report + 1, len - 1);
		return 1;
	case 6:
		mouse(report + 1, len - 1);
		return 1;
	default:
		return 0;
	}
}

void inject_release_all(void)
{
	uint8_t none[22] = { 0 };
	keyboard(none, sizeof(none));
	uint8_t no_media[9] = { 0 };
	media(no_media, sizeof(no_media));
	mouse_buttons(0);
}
