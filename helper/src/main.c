// JoyShockMapper dongle helper on jsmbt, its own small Bluetooth stack: runs a Realtek RTL8761B Bluetooth dongle
// (TP-Link UB600, Mercusys MA550H and the like) instead of Windows' Bluetooth. A drop-in for the BTstack helper:
// the same command line, the same lines on standard output, the same commands on standard input, the same data\.
//
//   @state <starting|firmware|ready|scanning|stopping|error>
//   @text <what's happening, in words>
//   @device <USB instance ID>
//   @dongle <name>|<USB ID>
//   @firmware <file>
//   @address <the dongle's Bluetooth address>
//   @chip <version facts>
//   @found <address>|<classic|le>|<rssi>|<name>
//   @scan-done
//   @error <message>
// and the controller lines in joycon2.c (Switch 2, LE) and hid.c (Classic HID). Commands: scan, quit, and the
// controller commands in joycon2.c and hid.c. Named events Local\JoyShockMapper-dongle[-<tag>]-quit and -scan do the
// same as quit and scan.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <setupapi.h>

#include <ctype.h>
#include <share.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bt.h"
#include "hid.h"
#include "joycon2.h"
#include "usb_win.h"

typedef struct
{
	const char *name;
	uint16_t vendor, product;
	const char *driver;   // its driver package in the driver store: FileRepository\<driver>_*
	const char *firmware; // the firmware file in it
} dongle_t;
static const dongle_t dongles[] = {
	{ "UB600", 0x37AD, 0x0600, "rtkbtfilterd.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new" },
	{ "UB600", 0x37AD, 0x0601, "rtkbtfilterd.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new" },
	{ "MA550H", 0x2C4E, 0x0115, "rtkfilter.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new.dat" },
	{ "TP-Link Bluetooth 5.4", 0x2357, 0x0604, "rtkfilter.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new.dat" },
	{ "Realtek Bluetooth 5.4", 0x0BDA, 0x876F, "rtkfilter.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new.dat" },
	{ "Realtek Bluetooth 5.4", 0x0BDA, 0xA728, "rtkfilter.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new.dat" },
	{ "Realtek Bluetooth 5.4", 0x3707, 0x876F, "rtkfilter.inf", "rtl8761b_mp_chip_bt40_fw_asic_rom_patch_new.dat" },
	// Experimental: the Claw's built-in Intel BlazarI. Its firmware is Intel's ibt-*.sfi/.ddc from Linux firmware,
	// loaded by intel.c (see app_firmware for where the files are looked for). Only taken when asked for with --device.
	// CSR (0A12:0001, Windows' "Generic Bluetooth Radio"; CSR8510 and its clones): runs from ROM, no firmware to load
	{ "CSR Bluetooth", 0x0A12, 0x0001, NULL, NULL },
	// UGREEN BT6.0 (Barrot, Windows' brbtusb_60 driver): runs from its ROM, no firmware to load
	{ "UGREEN BT6.0", 0x33FA, 0x0012, NULL, NULL },
	{ "UGREEN BT6.0", 0x33FA, 0x0013, NULL, NULL },
	{ "Intel BlazarI", 0x8087, 0x0037, NULL, NULL },
};
static const dongle_t *dongle;

static char device_id[256];
static char device_tag[64];
static char usb_path_filter[256];

#define SCAN_SECONDS 10
#define TICK_MS 20

static HANDLE quit_event, scan_event, command_event;
static int quitting;
static uint64_t quit_at;
static int scanning;
static uint64_t scan_until;
static uint64_t inquiry_retry_at; // a refused inquiry is tried again then; 0 when none is waiting

static char data_folder[MAX_PATH];
static char pairings_folder[MAX_PATH], controllers_folder[MAX_PATH], logs_folder[MAX_PATH];
static char firmware_folder[MAX_PATH];
static uint8_t *firmware;
static size_t firmware_size;

// ---- Platform pieces bt.h asks for --------------------------------------------------------------------------------

uint64_t bt_now_ms(void)
{
	return GetTickCount64();
}

static FILE *log_file;

void log_line(const char *format, ...)
{
	if (!log_file)
		return;
	SYSTEMTIME now;
	GetLocalTime(&now);
	fprintf(log_file, "%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
	va_list args;
	va_start(args, format);
	vfprintf(log_file, format, args);
	va_end(args);
	fputc('\n', log_file);
	fflush(log_file);
}

void say(const char *key, const char *value)
{
	printf("@%s %s\n", key, value ? value : "");
	if (strcmp(key, "in") != 0 && strcmp(key, "descriptor") != 0 && strcmp(key, "jc2-in") != 0 && strcmp(key, "jc2-stats") != 0)
		log_line("@%s %s", key, value ? value : "");
}

static void state(const char *name, const char *text)
{
	say("state", name);
	if (text)
		say("text", text);
}

// ---- Commands on standard input -----------------------------------------------------------------------------------

static CRITICAL_SECTION command_lock;
static char *commands[64];
static int command_count;
static void begin_quit(void);
static void start_scan(void);

static void run_commands(void)
{
	for (;;)
	{
		char *line = NULL;
		EnterCriticalSection(&command_lock);
		if (command_count && (hci_working || strcmp(commands[0], "quit") == 0))
		{
			line = commands[0];
			memmove(&commands[0], &commands[1], sizeof(char *) * (command_count - 1));
			--command_count;
		}
		LeaveCriticalSection(&command_lock);
		if (!line)
			return;
		if (strncmp(line, "setf 9 fe", 9) != 0 && strncmp(line, "out ", 4) != 0 && strncmp(line, "jc2-out ", 8) != 0)
			log_line("command: %s", line);
		if (strcmp(line, "quit") == 0)
			begin_quit();
		else if (strcmp(line, "scan") == 0)
			start_scan();
		else if (!joycon2_command(line)) // a Switch 2 controller's, or one for all of them
			hid_command(line);
		free(line);
	}
}

static DWORD WINAPI read_commands(LPVOID unused)
{
	(void)unused;
	HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
	char buffer[1024], line[1024];
	int length = 0;
	DWORD got = 0;
	while (input && input != INVALID_HANDLE_VALUE && ReadFile(input, buffer, sizeof(buffer), &got, NULL) && got > 0)
	{
		for (DWORD i = 0; i < got; ++i)
		{
			const char c = buffer[i];
			if (c != '\n' && c != '\r')
			{
				if (length < (int)sizeof(line) - 1)
					line[length++] = c;
				continue;
			}
			if (!length)
				continue;
			line[length] = 0;
			const char *text = line;
			if (length >= 3 && (unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
				text += 3;
			length = 0;
			EnterCriticalSection(&command_lock);
			if (command_count < (int)(sizeof(commands) / sizeof(commands[0])))
				commands[command_count++] = _strdup(text);
			LeaveCriticalSection(&command_lock);
			SetEvent(command_event);
		}
	}
	return 0;
}

// ---- Files --------------------------------------------------------------------------------------------------------

static int file_exists(const char *path)
{
	DWORD attributes = GetFileAttributesA(path);
	return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static uint8_t *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *data = n > 0 ? malloc(n) : NULL;
	if (data && fread(data, 1, n, f) != (size_t)n)
	{
		free(data);
		data = NULL;
	}
	fclose(f);
	*size = data ? (size_t)n : 0;
	return data;
}

static int looks_like_realtek_patch(const char *path)
{
	size_t size = 0;
	uint8_t *data = read_file(path, &size);
	const int ok = data && realtek_looks_like_patch(data, size);
	free(data);
	return ok;
}

static int find_in(const char *folder_pattern, const char *name, char *found, size_t size)
{
	char parent[MAX_PATH];
	snprintf(parent, sizeof(parent), "%s", folder_pattern);
	char *slash = strrchr(parent, '\\');
	if (!slash)
		return 0;
	*slash = 0;
	WIN32_FIND_DATAA entry;
	HANDLE search = FindFirstFileA(folder_pattern, &entry);
	if (search == INVALID_HANDLE_VALUE)
		return 0;
	int ok = 0;
	FILETIME newest = { 0 };
	do
	{
		if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		char candidate[MAX_PATH];
		snprintf(candidate, sizeof(candidate), "%s\\%s\\%s", parent, entry.cFileName, name);
		WIN32_FILE_ATTRIBUTE_DATA facts;
		if (!GetFileAttributesExA(candidate, GetFileExInfoStandard, &facts) || !looks_like_realtek_patch(candidate))
			continue;
		if (!ok || CompareFileTime(&facts.ftLastWriteTime, &newest) > 0)
		{
			newest = facts.ftLastWriteTime;
			snprintf(found, size, "%s", candidate);
			ok = 1;
		}
	} while (FindNextFileA(search, &entry));
	FindClose(search);
	return ok;
}

// ---- Which dongle -------------------------------------------------------------------------------------------------

static const dongle_t *find_dongle(int *on_winusb)
{
	*on_winusb = 0;
	const dongle_t *first = NULL;
	HDEVINFO set = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (set == INVALID_HANDLE_VALUE)
		return NULL;
	SP_DEVINFO_DATA item = { sizeof(item) };
	for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &item); ++i)
	{
		char id[256];
		if (!SetupDiGetDeviceInstanceIdA(set, &item, id, sizeof(id), NULL))
			continue;
		unsigned vendor = 0, product = 0;
		const char *vid = strstr(id, "VID_"), *pid = strstr(id, "PID_");
		if (!vid || !pid || sscanf(vid + 4, "%4x", &vendor) != 1 || sscanf(pid + 4, "%4x", &product) != 1)
			continue;
		if (strstr(id, "&MI_"))
			continue;
		if (device_id[0] && _stricmp(id, device_id) != 0)
			continue;
		for (size_t d = 0; d < sizeof(dongles) / sizeof(dongles[0]); ++d)
		{
			if (dongles[d].vendor != vendor || dongles[d].product != product)
				continue;
			if (!dongles[d].driver && !device_id[0])
				continue; // the built-in Intel chip only by name: never taken from Windows by accident
			char service[64] = { 0 };
			SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_SERVICE, NULL, (BYTE *)service, sizeof(service), NULL);
			log_line("found %s (%04X:%04X) on driver %s", dongles[d].name, vendor, product, service[0] ? service : "(none)");
			if (_stricmp(service, "WinUSB") == 0)
			{
				*on_winusb = 1;
				SetupDiDestroyDeviceInfoList(set);
				return &dongles[d];
			}
			if (!first)
				first = &dongles[d];
		}
		// Any other Bluetooth adapter, when MicroShock names it (USB class E0/01/01 among its compatible IDs, kept on
		// WinUSB too): started with no firmware, and named as Windows names it
		if (device_id[0] && !first)
		{
			char ids[2048] = { 0 };
			int bluetooth = 0;
			if (SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_COMPATIBLEIDS, NULL, (BYTE *)ids, sizeof(ids) - 2, NULL))
				for (const char *c = ids; *c; c += strlen(c) + 1)
					if (_stricmp(c, "USB\\Class_E0&SubClass_01&Prot_01") == 0)
						bluetooth = 1;
			if (!bluetooth)
				continue;
			static char generic_name[128];
			static dongle_t generic;
			if (!SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_FRIENDLYNAME, NULL, (BYTE *)generic_name, sizeof(generic_name), NULL) || !generic_name[0])
				SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_DEVICEDESC, NULL, (BYTE *)generic_name, sizeof(generic_name), NULL);
			for (char *c = generic_name; *c; ++c)
				if (*c == '|')
					*c = '/';
			if (!generic_name[0])
				snprintf(generic_name, sizeof(generic_name), "Bluetooth adapter");
			generic.name = generic_name;
			generic.vendor = (uint16_t)vendor;
			generic.product = (uint16_t)product;
			char service[64] = { 0 };
			SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_SERVICE, NULL, (BYTE *)service, sizeof(service), NULL);
			log_line("found %s (%04X:%04X), a Bluetooth adapter not in the table, on driver %s", generic_name, vendor, product, service[0] ? service : "(none)");
			*on_winusb = _stricmp(service, "WinUSB") == 0;
			SetupDiDestroyDeviceInfoList(set);
			return &generic;
		}
	}
	SetupDiDestroyDeviceInfoList(set);
	return first;
}

// <firmware folder>\rtl8761bu_fw for this dongle: from next to the helper, or copied from its own driver package in
// Windows' driver store
static int prepare_firmware(char *used, size_t used_size)
{
	CreateDirectoryA(firmware_folder, NULL);
	// The BTstack helper needs an empty config file here; kept, so both helpers share the folder
	char config[MAX_PATH];
	snprintf(config, sizeof(config), "%s\\rtl8761bu_config", firmware_folder);
	if (!file_exists(config))
	{
		FILE *empty = fopen(config, "wb");
		if (empty)
			fclose(empty);
	}
	char target[MAX_PATH];
	snprintf(target, sizeof(target), "%s\\rtl8761bu_fw", firmware_folder);
	snprintf(used, used_size, "%s", target);
	if (file_exists(target) && looks_like_realtek_patch(target))
	{
		say("firmware", target);
		return 1;
	}
	char exe[MAX_PATH];
	GetModuleFileNameA(NULL, exe, MAX_PATH);
	char *slash = strrchr(exe, '\\');
	if (slash)
		*slash = 0;
	char windows[MAX_PATH];
	GetEnvironmentVariableA("SystemRoot", windows, MAX_PATH);
	char source[MAX_PATH] = { 0 }, candidate[MAX_PATH];
	snprintf(candidate, sizeof(candidate), "%s\\firmware\\%s\\rtl8761bu_fw", exe, dongle->name);
	if (file_exists(candidate) && looks_like_realtek_patch(candidate))
		strcpy(source, candidate);
	if (!source[0])
	{
		snprintf(candidate, sizeof(candidate), "%s\\firmware\\%s\\%s", exe, dongle->name, dongle->firmware);
		if (file_exists(candidate) && looks_like_realtek_patch(candidate))
			strcpy(source, candidate);
	}
	if (!source[0])
	{
		snprintf(candidate, sizeof(candidate), "%s\\System32\\DriverStore\\FileRepository\\%s_*", windows, dongle->driver);
		find_in(candidate, dongle->firmware, source, sizeof(source));
	}
	if (!source[0])
	{
		char message[512];
		snprintf(message, sizeof(message),
		  "No firmware found for the %s. Install its own Windows driver once (it stays in Windows' driver store), or put %s in firmware\\%s next to the helper.",
		  dongle->name, dongle->firmware, dongle->name);
		say("error", message);
		return 0;
	}
	if (!CopyFileA(source, target, FALSE))
	{
		char message[MAX_PATH + 64];
		snprintf(message, sizeof(message), "Couldn't copy the firmware to %s (error %lu)", target, GetLastError());
		say("error", message);
		return 0;
	}
	say("firmware", source);
	return 1;
}

// ---- Scanning -----------------------------------------------------------------------------------------------------

// Controllers seen in this scan, each reported once (again when its name turns up). Classic ones without a name in
// their inquiry answer are asked for it once the inquiry is over.
typedef struct
{
	bt_addr_t address;
	int named;
	int rssi;
	int classic;
	uint8_t psrm;
	uint16_t clock_offset;
	int name_asked;
} seen_t;
static seen_t seen[32];
static int seen_count;
static int inquiring, naming;

static seen_t *find_seen(const bt_addr_t address)
{
	for (int i = 0; i < seen_count; ++i)
		if (bt_addr_eq(seen[i].address, address))
			return &seen[i];
	return NULL;
}

static seen_t *report(const bt_addr_t address, int classic, int rssi, const char *name)
{
	seen_t *known = find_seen(address);
	const int named = name && name[0];
	if (known)
	{
		if (rssi)
			known->rssi = rssi;
		if (!named || known->named)
			return known;
		known->named = 1;
	}
	else
	{
		if (seen_count == (int)(sizeof(seen) / sizeof(seen[0])))
			return NULL;
		known = &seen[seen_count++];
		memset(known, 0, sizeof(*known));
		memcpy(known->address, address, 6);
		known->named = named;
		known->rssi = rssi;
		known->classic = classic;
	}
	char line[160];
	snprintf(line, sizeof(line), "%s|%s|%d|%s", bt_addr_str(address), classic ? "classic" : "le", known->rssi, name ? name : "");
	say("found", line);
	return known;
}

// Classic: Peripheral devices that say they're a gamepad or a joystick
static int classic_controller(uint32_t cod)
{
	const uint32_t major = (cod >> 8) & 0x1F, minor = (cod >> 2) & 0x0F;
	return major == 0x05 && (minor == 0x01 || minor == 0x02);
}

// The name in an extended inquiry answer
static void eir_name(const uint8_t *eir, int len, char *name, size_t size)
{
	for (int at = 0; at + 1 < len;)
	{
		const int field = eir[at];
		if (!field || at + 1 + field > len)
			break;
		if ((eir[at + 1] == 0x08 || eir[at + 1] == 0x09) && size > 1)
		{
			const size_t n = (size_t)(field - 1) < size - 1 ? (size_t)(field - 1) : size - 1;
			memcpy(name, eir + at + 2, n);
			name[n] = 0;
			if (eir[at + 1] == 0x09)
				return;
		}
		at += 1 + field;
	}
}

static void inquiry_result(const uint8_t *addr, uint8_t psrm, uint32_t cod, uint16_t clock_offset, int rssi, const char *name)
{
	if (!classic_controller(cod))
		return;
	seen_t *s = report(addr, 1, rssi, name);
	if (s)
	{
		s->classic = 1;
		s->psrm = psrm;
		s->clock_offset = clock_offset;
	}
}

// After the inquiry: each unnamed Classic controller asked for its name, one at a time. 0 when none is left.
static int ask_next_name(void)
{
	for (int i = 0; i < seen_count; ++i)
		if (seen[i].classic && !seen[i].named && !seen[i].name_asked)
		{
			seen[i].name_asked = 1;
			classic_remote_name(seen[i].address, seen[i].psrm, seen[i].clock_offset);
			naming = 1;
			return 1;
		}
	naming = 0;
	return 0;
}

// LE: the HID service, or a gamepad or joystick appearance
static int le_controller(const uint8_t *data, int length, char *name, size_t name_size)
{
	int controller = 0;
	for (int at = 0; at + 1 < length;)
	{
		const int field = data[at];
		if (!field || at + 1 + field > length)
			break;
		const uint8_t type = data[at + 1];
		const uint8_t *value = data + at + 2;
		const int size = field - 1;
		at += 1 + field;
		if (type == 0x02 || type == 0x03)
		{
			for (int i = 0; i + 1 < size; i += 2)
				if (rd16(value + i) == 0x1812)
					controller = 1;
		}
		else if (type == 0x19 && size >= 2)
			controller |= rd16(value) == 0x03C3 || rd16(value) == 0x03C4;
		else if ((type == 0x08 || type == 0x09) && name_size > 1)
		{
			const size_t n = (size_t)size < name_size - 1 ? (size_t)size : name_size - 1;
			memcpy(name, value, n);
			name[n] = 0;
		}
	}
	return controller;
}

static void start_scan(void)
{
	if (scanning || quitting)
		return;
	seen_count = 0;
	scanning = 1;
	scan_until = bt_now_ms() + SCAN_SECONDS * 1000;
	state("scanning", "Looking for controllers. Put a controller in pairing mode now.");
	joycon2_scan_owner(1);
	inquiring = 1;
	naming = 0;
	// A CSR chip (Bluetooth 4.0) is used for Classic only: scanning LE beside an inquiry, it answered neither
	if (!le_off)
		le_scan(1, 1, 0x0030, 0x0030); // active, so names come too
	classic_inquiry(SCAN_SECONDS * 1000 / 1280);
}

static void stop_scan(void)
{
	if (!scanning)
		return;
	scanning = 0;
	inquiry_retry_at = 0;
	if (inquiring)
		classic_inquiry_cancel();
	inquiring = naming = 0;
	joycon2_scan_owner(0);
	say("scan-done", NULL);
	state("ready", "Ready.");
}

// ---- The stack's calls into the helper ----------------------------------------------------------------------------

static unsigned heard, heard_nintendo; // advertisements, for the log

void app_le_advertisement(const bt_addr_t addr, uint8_t addr_type, int8_t rssi, const uint8_t *data, int len)
{
	++heard;
	char name[64] = { 0 };
	if (joycon2_advertisement(addr, addr_type, data, len, name, sizeof(name)))
	{
		if (!heard_nintendo++)
			log_line("first Switch 2 advertisement: %s, %s, rssi %d", bt_addr_str(addr), name, rssi);
		if (scanning)
			report(addr, 0, rssi, name);
		return;
	}
	if (scanning && le_controller(data, len, name, sizeof(name)))
		report(addr, 0, rssi, name);
}

void app_le_connected(uint8_t status, uint16_t handle, const bt_addr_t addr, uint8_t addr_type, uint16_t interval)
{
	(void)addr_type;
	joycon2_connected(status, handle, addr, interval);
}

void app_le_create_failed(uint8_t status)
{
	joycon2_create_failed(status);
}

void app_le_updated(uint16_t handle, uint8_t status, uint16_t interval)
{
	joycon2_updated(handle, status, interval);
}

int app_le_param_request(uint16_t handle, uint16_t *min, uint16_t *max, uint16_t *latency, uint16_t *timeout)
{
	return joycon2_param_request(handle, min, max, latency, timeout);
}

void app_disconnected(uint16_t handle, uint8_t reason)
{
	log_line("link 0x%03x closed: reason 0x%02x", handle, reason);
	joycon2_disconnected(handle, reason);
	hid_disconnected(handle, reason);
}

void app_att_in(uint16_t handle, const uint8_t *pdu, int len)
{
	joycon2_att(handle, pdu, len);
}

void app_hci_event(const uint8_t *e, int len)
{
	hid_event(e, len);
	switch (e[0])
	{
	case 0x10: // Hardware Error
		log_line("the dongle reports a hardware error 0x%02x", e[2]);
		return;
	case 0x02: // Inquiry Result
		for (int i = 0, n = len >= 3 ? e[2] : 0; i < n && 3 + 14 * (i + 1) <= len; ++i)
		{
			const uint8_t *r = e + 3 + 14 * i;
			inquiry_result(r, r[6], r[9] | r[10] << 8 | r[11] << 16, rd16(r + 12), 0, NULL);
		}
		return;
	case 0x22: // Inquiry Result with RSSI
		for (int i = 0, n = len >= 3 ? e[2] : 0; i < n && 3 + 14 * (i + 1) <= len; ++i)
		{
			const uint8_t *r = e + 3 + 14 * i;
			inquiry_result(r, r[6], r[8] | r[9] << 8 | r[10] << 16, rd16(r + 11), (int8_t)r[13], NULL);
		}
		return;
	case 0x2F: // Extended Inquiry Result
	{
		if (len < 17)
			return;
		const uint8_t *r = e + 3;
		char name[64] = { 0 };
		eir_name(r + 14, len - 17, name, sizeof(name));
		inquiry_result(r, r[6], r[8] | r[9] << 8 | r[10] << 16, rd16(r + 11), (int8_t)r[13], name);
		return;
	}
	case 0x01: // Inquiry Complete: names next, then done (cancelled, for a connection: done now)
		inquiring = 0;
		// Refused (0x0C: the chip is calling a controller, as right after starting): the scan goes on, listening for LE,
		// and the inquiry is tried again shortly, rather than the scan ending at once having heard nothing
		if (scanning && e[2] != 0 && e[2] != 0xFF && bt_now_ms() + 2000 < scan_until)
		{
			inquiry_retry_at = bt_now_ms() + 500;
			return;
		}
		if (scanning && (e[2] == 0xFF || !ask_next_name()))
			stop_scan();
		return;
	case 0x07: // Remote Name Request Complete
	{
		if (len < 9)
			return;
		seen_t *s = find_seen(e + 3);
		if (scanning && s && e[2] == 0)
		{
			char name[64] = { 0 };
			const int n = len - 9 < (int)sizeof(name) - 1 ? len - 9 : (int)sizeof(name) - 1;
			memcpy(name, e + 9, n);
			if (name[0])
				report(e + 3, 1, s->rssi, name);
		}
		if (scanning && naming && !inquiring && !ask_next_name())
			stop_scan();
		return;
	}
	default:
		return;
	}
}

// ---- Start and stop -----------------------------------------------------------------------------------------------

// Intel's firmware files, by name: data\firmware\intel\, then firmware\intel\ next to the helper, then the source
// tree's firmware\intel\ (for a build run in place)
uint8_t *app_firmware(const char *name, size_t *len)
{
	char exe[MAX_PATH];
	GetModuleFileNameA(NULL, exe, MAX_PATH);
	char *slash = strrchr(exe, '\\');
	if (slash)
		*slash = 0;
	const char *folders[3][2] = { { data_folder, "firmware\\intel" }, { exe, "firmware\\intel" }, { exe, "..\\..\\firmware\\intel" } };
	for (int i = 0; i < 3; ++i)
	{
		char path[MAX_PATH];
		snprintf(path, sizeof(path), "%s\\%s\\%s", folders[i][0], folders[i][1], name);
		uint8_t *data = read_file(path, len);
		if (data)
		{
			log_line("firmware file %s", path);
			return data;
		}
	}
	log_line("firmware file %s: not found", name);
	return NULL;
}

static void intel_version(void *ctx, uint8_t status, const uint8_t *ret, int len)
{
	(void)ctx;
	if (status || !ret)
	{
		log_line("intel: read version: status 0x%02x", status);
		return;
	}
	for (int at = 1; at + 2 <= len;)
	{
		const uint8_t type = ret[at], n = ret[at + 1];
		if (at + 2 + n > len || type == 0)
			break;
		const uint8_t *v = ret + at + 2;
		if (type == 0x1C && n >= 1)
			log_line("intel: mode %u (1 bootloader, 2 intermediate, 3 operational)", v[0]);
		else if (type == 0x12 && n >= 4)
			log_line("intel: platform 0x%02x, variant 0x%02x", v[1], v[2] & 0x3F);
		else if (type == 0x1D && n >= 2)
			log_line("intel: firmware from week %u of 20%02u", v[0], v[1]);
		at += 2 + n;
	}
}

static void started(int ok, const char *why)
{
	free(firmware);
	firmware = NULL;
	if (!ok)
	{
		state("error", NULL);
		char line[200];
		// A chip that stopped answering over USB only comes back with its power: a program can't reset it
		snprintf(line, sizeof(line), "The %s didn't start: %s. Unplug it and plug it back in.", dongle->name, why ? why : "no answer");
		say("error", line);
		usb_close();
		exit(1);
	}
	say("chip", hci_chip);
	say("address", bt_addr_str(hci_local_addr));
	if (dongle->vendor == 0x8087)
	{
		const uint8_t all = 0xFF;
		hci_cmd(0xFC05, &all, 1, intel_version, NULL); // Intel's version TLVs: its mode, for the log
	}
	state("ready", "Ready.");
	joycon2_ready();
	hid_ready();
	SetEvent(command_event); // the commands that waited
}

static void begin_quit(void)
{
	if (quitting)
		return;
	quitting = 1;
	state("stopping", "Stopping.");
	if (scanning)
		stop_scan();
	if (!hci_working)
	{
		usb_close();
		exit(0);
	}
	joycon2_close();
	hid_close();
	le_scan(0, 0, 0, 0);
	hci_power_off();
	quit_at = bt_now_ms() + 600; // the hang-ups and the reset go out first
}

static int writable(const char *folder)
{
	CreateDirectoryA(folder, NULL);
	char probe[MAX_PATH];
	snprintf(probe, sizeof(probe), "%s\\.write_test", folder);
	FILE *file = fopen(probe, "wb");
	if (!file)
		return 0;
	fclose(file);
	DeleteFileA(probe);
	return 1;
}

static void make_folders(void)
{
	char exe[MAX_PATH];
	GetModuleFileNameA(NULL, exe, MAX_PATH);
	char *slash = strrchr(exe, '\\');
	if (slash)
		*slash = 0;
	char local[MAX_PATH];
	if (!GetEnvironmentVariableA("LOCALAPPDATA", local, MAX_PATH))
		strcpy(local, ".");
	snprintf(data_folder, sizeof(data_folder), "%s\\data", exe);
	if (!writable(data_folder))
	{
		char fallback[MAX_PATH];
		snprintf(fallback, sizeof(fallback), "%s\\JoyShockMapper-dongle", local);
		CreateDirectoryA(fallback, NULL);
		snprintf(data_folder, sizeof(data_folder), "%s\\data", fallback);
		CreateDirectoryA(data_folder, NULL);
	}
	snprintf(pairings_folder, sizeof(pairings_folder), "%s\\pairings", data_folder);
	snprintf(controllers_folder, sizeof(controllers_folder), "%s\\controllers", data_folder);
	snprintf(firmware_folder, sizeof(firmware_folder), "%s\\firmware", data_folder);
	snprintf(logs_folder, sizeof(logs_folder), "%s\\logs", data_folder);
	CreateDirectoryA(pairings_folder, NULL);
	CreateDirectoryA(controllers_folder, NULL);
	CreateDirectoryA(firmware_folder, NULL);
	CreateDirectoryA(logs_folder, NULL);
	char log_path[MAX_PATH], old_path[MAX_PATH];
	snprintf(log_path, sizeof(log_path), "%s\\helper%s%s.log", logs_folder, device_tag[0] ? "-" : "", device_tag);
	snprintf(old_path, sizeof(old_path), "%s\\helper%s%s.old.log", logs_folder, device_tag[0] ? "-" : "", device_tag);
	MoveFileExA(log_path, old_path, MOVEFILE_REPLACE_EXISTING);
	log_file = _fsopen(log_path, "w", _SH_DENYWR);
	log_line("jsmbt helper; data in %s", data_folder);
}

int main(int argc, const char *argv[])
{
	setvbuf(stdout, NULL, _IOFBF, 1 << 16); // flushed after each batch of work: many input lines a second
	for (int i = 1; i + 1 < argc; ++i)
		if (strcmp(argv[i], "--device") == 0)
			snprintf(device_id, sizeof(device_id), "%s", argv[i + 1]);
	if (device_id[0])
	{
		const char *last = strrchr(device_id, '\\');
		snprintf(device_tag, sizeof(device_tag), "%s", last ? last + 1 : device_id);
		for (char *c = device_tag; *c; ++c)
			if (!isalnum((unsigned char)*c))
				*c = '_';
		// The device path names it usb#vid_37ad&pid_0600#e443cf8df73a#{...}
		snprintf(usb_path_filter, sizeof(usb_path_filter), "%s#", device_id);
		for (char *c = usb_path_filter; *c; ++c)
			if (*c == '\\')
				*c = '#';
	}
	state("starting", "Starting.");
	if (device_id[0])
		say("device", device_id);

	// One helper for each dongle, this one or the BTstack one: the same names
	char name[160];
	snprintf(name, sizeof(name), "Local\\JoyShockMapper-dongle%s%s", device_tag[0] ? "-" : "", device_tag);
	HANDLE single = CreateMutexA(NULL, TRUE, name);
	if (single && GetLastError() == ERROR_ALREADY_EXISTS)
	{
		state("error", NULL);
		say("error", "The dongle helper is already running for this dongle.");
		fflush(stdout);
		return 3;
	}
	snprintf(name, sizeof(name), "Local\\JoyShockMapper-dongle%s%s-quit", device_tag[0] ? "-" : "", device_tag);
	quit_event = CreateEventA(NULL, FALSE, FALSE, name);
	snprintf(name, sizeof(name), "Local\\JoyShockMapper-dongle%s%s-scan", device_tag[0] ? "-" : "", device_tag);
	scan_event = CreateEventA(NULL, FALSE, FALSE, name);
	command_event = CreateEventA(NULL, FALSE, FALSE, NULL);

	make_folders();

	int on_winusb = 0;
	dongle = find_dongle(&on_winusb);
	if (!dongle)
	{
		state("error", NULL);
		say("error", "No supported dongle is plugged in: UB600, MA550H, another Realtek RTL8761B adapter, a CSR (Generic Bluetooth Radio) one, or a UGREEN BT6.0.");
		fflush(stdout);
		return 4;
	}
	char line[300];
	// A CSR chip: Classic only (its LE scan beside an inquiry left both unanswered). MicroShock hides its LE parts
	le_off = dongle->vendor == 0x0A12;
	if (le_off)
		say("le", "off");
	// The Barrot chips' slower listening is set by hci.c, by the manufacturer the chip reports
	snprintf(line, sizeof(line), "%s|%04X:%04X", dongle->name, dongle->vendor, dongle->product);
	say("dongle", line);
	if (!on_winusb)
	{
		snprintf(line, sizeof(line), "The %s is on Windows' Bluetooth driver. Switch it to WinUSB (the dongle tile's Set up button, or Zadig), USB ID %04X %04X.",
		  dongle->name, dongle->vendor, dongle->product);
		state("error", NULL);
		say("error", line);
		fflush(stdout);
		return 5;
	}
	snprintf(firmware_folder, sizeof(firmware_folder), "%s\\firmware\\%s", data_folder, dongle->name);
	snprintf(line, sizeof(line), "Getting the %s's firmware ready.", dongle->name);
	state("firmware", line);
	char firmware_path[MAX_PATH];
	if (!dongle->firmware)
		say("firmware", dongle->vendor == 0x8087 ? "Intel: loaded from firmware\\intel as the chip asks" : "None needed: it runs from its ROM");
	else if (!prepare_firmware(firmware_path, sizeof(firmware_path)) || !(firmware = read_file(firmware_path, &firmware_size)))
	{
		state("error", NULL);
		fflush(stdout);
		return 2;
	}

	if (usb_open(dongle->vendor, dongle->product, usb_path_filter[0] ? usb_path_filter : NULL) != 0)
	{
		state("error", NULL);
		snprintf(line, sizeof(line), "Couldn't open the %s. Plug it in, and switch it to the WinUSB driver (see the dongle's help).", dongle->name);
		say("error", line);
		fflush(stdout);
		return 1;
	}

	InitializeCriticalSection(&command_lock);
	CloseHandle(CreateThread(NULL, 0, read_commands, NULL, 0, NULL));
	joycon2_init(controllers_folder);
	hid_init(controllers_folder, pairings_folder);
	const hci_start_t start = { firmware, firmware_size, dongle->vendor == 0x8087, started };
	hci_start(&start);

	uint64_t last_poll = 0;
	for (;;)
	{
		fflush(stdout);
		HANDLE waits[5] = { usb_wait_handle(0), usb_wait_handle(1), command_event, quit_event, scan_event };
		const DWORD r = WaitForMultipleObjects(5, waits, FALSE, TICK_MS);
		if (r == WAIT_OBJECT_0 || r == WAIT_OBJECT_0 + 1)
		{
			if (!usb_service((int)(r - WAIT_OBJECT_0)))
			{
				state("error", NULL);
				say("error", quitting ? "The dongle went away while stopping." : "The dongle went away: it was unplugged, or something else took it.");
				fflush(stdout);
				usb_close();
				return quitting ? 0 : 6;
			}
		}
		else if (r == WAIT_OBJECT_0 + 2)
			run_commands();
		else if (r == WAIT_OBJECT_0 + 3)
			begin_quit();
		else if (r == WAIT_OBJECT_0 + 4 && hci_working)
			start_scan();
		const uint64_t now = bt_now_ms();
		if (quitting && now >= quit_at)
		{
			fflush(stdout);
			usb_close();
			return 0;
		}
		if (now - last_poll >= 100)
		{
			last_poll = now;
			hci_poll();
			if (hci_working)
			{
				joycon2_poll();
				hid_poll();
			}
			// An inquiry the chip refused: again, for what's left of the scan
			if (scanning && inquiry_retry_at && now >= inquiry_retry_at)
			{
				inquiry_retry_at = 0;
				if (now + 1280 < scan_until)
				{
					inquiring = 1;
					classic_inquiry((int)((scan_until - now) / 1280));
				}
			}
			// The inquiry and the names end the scan; the clock only if they never do
			if (scanning && ((now >= scan_until && !inquiring && !naming) || now >= scan_until + 10000))
				stop_scan();
			static uint64_t last_count;
			if (now - last_count >= 5000)
			{
				last_count = now;
				if (heard)
					log_line("heard %u advertisements in 5 s (%u Switch 2)", heard, heard_nintendo);
				heard = heard_nintendo = 0;
			}
		}
	}
}
