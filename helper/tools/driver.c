// JoyShockMapper-dongle-driver: switches a USB Bluetooth adapter to WinUSB, so it becomes a dongle, or back to its
// own driver. Zadig's job, with no window: it binds Windows' own signed winusb.inf ("WinUsb Device", the one Device
// Manager offers under "Let me pick" > "Universal Serial Bus devices") to the adapter. No driver files of its own, no
// certificate. Any adapter is one by its USB class (E0/01/01, kept in its compatible IDs on any driver), or by the
// table below.
//
//   JoyShockMapper-dongle-driver list                      the Bluetooth adapters plugged in, and their drivers
//   JoyShockMapper-dongle-driver install [--device <id>]   switch to WinUSB (asks for administrator rights once)
//   JoyShockMapper-dongle-driver restore [--device <id>]   back to its own driver (Windows picks it again)
// Without --device, only the table's adapters that aren't built in.
//
// Lines on standard output, as the helper's:
//   @driver <USB instance ID>|<name>|<VID:PID>|<driver service>|<1 built in, else 0>
//   @done <what>
//   @error <message>
// Exit code: 0 done, 2 no supported dongle, 3 the switch failed, 4 administrator rights refused, 5 done but only after
// a restart (Windows had the device open: its own Bluetooth adapter, say), 1 bad command line.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>
#include <shellapi.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h>

typedef struct
{
	const char *name;
	unsigned vendor, product;
} dongle_t;
static const dongle_t dongles[] = {
	{ "UB600", 0x37AD, 0x0600 },
	{ "UB600", 0x37AD, 0x0601 },
	{ "MA550H", 0x2C4E, 0x0115 },
	{ "TP-Link Bluetooth 5.4", 0x2357, 0x0604 },
	{ "Realtek Bluetooth 5.4", 0x0BDA, 0x876F },
	{ "Realtek Bluetooth 5.4", 0x0BDA, 0xA728 },
	{ "Realtek Bluetooth 5.4", 0x3707, 0x876F },
	{ "CSR Bluetooth", 0x0A12, 0x0001 }, // Windows' "Generic Bluetooth Radio"
	{ "UGREEN BT6.0", 0x33FA, 0x0012 }, // Barrot
	{ "UGREEN BT6.0", 0x33FA, 0x0013 },
	{ "Intel BlazarI (built in)", 0x8087, 0x0037 }, // only with --device: it's Windows' own Bluetooth
};

static int needs_restart;

// Universal Serial Bus devices: the class of winusb.inf's "WinUsb Device"
static const wchar_t *USB_DEVICE_CLASS = L"{88BAE032-5A81-49F0-BC3D-A4FF138216D6}";

static const dongle_t *supported(const wchar_t *id)
{
	const wchar_t *vid = wcsstr(id, L"VID_"), *pid = wcsstr(id, L"PID_");
	unsigned vendor = 0, product = 0;
	if (!vid || !pid || wcsstr(id, L"&MI_") || swscanf(vid + 4, L"%4x", &vendor) != 1 || swscanf(pid + 4, L"%4x", &product) != 1)
		return NULL;
	for (size_t i = 0; i < sizeof(dongles) / sizeof(dongles[0]); ++i)
		if (dongles[i].vendor == vendor && dongles[i].product == product)
			return &dongles[i];
	return NULL;
}

// A USB Bluetooth adapter by its class: "USB\Class_E0&SubClass_01&Prot_01" among its compatible IDs. Windows keeps
// them from the device's own descriptor, so they're there on WinUSB too
static int is_bluetooth(HDEVINFO set, SP_DEVINFO_DATA *item)
{
	wchar_t ids[2048] = { 0 };
	if (!SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_COMPATIBLEIDS, NULL, (BYTE *)ids, sizeof(ids) - 2 * sizeof(wchar_t), NULL))
		return 0;
	for (const wchar_t *id = ids; *id; id += wcslen(id) + 1)
		if (_wcsicmp(id, L"USB\\Class_E0&SubClass_01&Prot_01") == 0)
			return 1;
	return 0;
}

// The PC's own Bluetooth: Windows has it as not removable (on the board, or inside the laptop), and Intel's are
// always that. Switching it takes Windows' Bluetooth away
static int is_built_in(HDEVINFO set, SP_DEVINFO_DATA *item, unsigned vendor)
{
	DWORD caps = 0;
	if (vendor == 0x8087)
		return 1;
	if (SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_CAPABILITIES, NULL, (BYTE *)&caps, sizeof(caps), NULL))
		return (caps & CM_DEVCAP_REMOVABLE) == 0;
	return 0;
}

// Its name: the table's, or what Windows calls it (the friendly name kept on install, as WinUSB renames it)
static void name_of(HDEVINFO set, SP_DEVINFO_DATA *item, const dongle_t *d, wchar_t *name, DWORD size)
{
	name[0] = 0;
	if (d)
	{
		swprintf(name, size, L"%hs", d->name);
		return;
	}
	if (!SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_FRIENDLYNAME, NULL, (BYTE *)name, size * sizeof(wchar_t), NULL) || !name[0])
		SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_DEVICEDESC, NULL, (BYTE *)name, size * sizeof(wchar_t), NULL);
	for (wchar_t *c = name; *c; ++c)
		if (*c == L'|')
			*c = L'/';
	if (!name[0])
		wcscpy_s(name, size, L"Bluetooth adapter");
}

static int elevated(void)
{
	HANDLE token;
	TOKEN_ELEVATION e = { 0 };
	DWORD size = 0;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return 0;
	GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size);
	CloseHandle(token);
	return e.TokenIsElevated != 0;
}

// Runs this program again with administrator rights (one UAC prompt) and returns its exit code
static int run_elevated(const wchar_t *args)
{
	wchar_t exe[MAX_PATH];
	GetModuleFileNameW(NULL, exe, MAX_PATH);
	SHELLEXECUTEINFOW info = { sizeof(info) };
	info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
	info.lpVerb = L"runas";
	info.lpFile = exe;
	info.lpParameters = args;
	info.nShow = SW_HIDE;
	if (!ShellExecuteExW(&info))
		return GetLastError() == ERROR_CANCELLED ? 4 : 3;
	WaitForSingleObject(info.hProcess, INFINITE);
	DWORD code = 3;
	GetExitCodeProcess(info.hProcess, &code);
	CloseHandle(info.hProcess);
	return (int)code;
}

static int install_winusb(HDEVINFO set, SP_DEVINFO_DATA *item, const wchar_t *id)
{
	// Its name kept: on WinUSB its description becomes "WinUsb Device", but a friendly name stays in front of it
	{
		wchar_t friendly[256] = { 0 }, desc[256] = { 0 };
		if ((!SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_FRIENDLYNAME, NULL, (BYTE *)friendly, sizeof(friendly), NULL) || !friendly[0]) &&
		  SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_DEVICEDESC, NULL, (BYTE *)desc, sizeof(desc), NULL) && desc[0])
			SetupDiSetDeviceRegistryPropertyW(set, item, SPDRP_FRIENDLYNAME, (const BYTE *)desc, (DWORD)((wcslen(desc) + 1) * sizeof(wchar_t)));
	}
	wchar_t old_class[64] = { 0 };
	SetupDiGetDeviceRegistryPropertyW(set, item, SPDRP_CLASSGUID, NULL, (BYTE *)old_class, sizeof(old_class), NULL);
	// winusb.inf lists "WinUsb Device" for its own class only: the dongle goes in that class first, as Device
	// Manager's "Let me pick" does
	if (!SetupDiSetDeviceRegistryPropertyW(set, item, SPDRP_CLASSGUID, (const BYTE *)USB_DEVICE_CLASS, (DWORD)((wcslen(USB_DEVICE_CLASS) + 1) * sizeof(wchar_t))))
	{
		fwprintf(stderr, L"%ls: couldn't change its class (error %lu)\n", id, GetLastError());
		return 0;
	}
	SP_DEVINSTALL_PARAMS_W params = { sizeof(params) };
	SetupDiGetDeviceInstallParamsW(set, item, &params);
	wchar_t windows[MAX_PATH];
	GetWindowsDirectoryW(windows, MAX_PATH);
	swprintf(params.DriverPath, MAX_PATH, L"%ls\\INF\\winusb.inf", windows);
	params.Flags |= DI_ENUMSINGLEINF;
	params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
	SetupDiSetDeviceInstallParamsW(set, item, &params);
	int ok = 0;
	if (SetupDiBuildDriverInfoList(set, item, SPDIT_CLASSDRIVER))
	{
		SP_DRVINFO_DATA_W driver = { sizeof(driver) };
		for (DWORD i = 0; SetupDiEnumDriverInfoW(set, item, SPDIT_CLASSDRIVER, i, &driver); ++i)
		{
			if (!wcsstr(driver.Description, L"WinUsb") && !wcsstr(driver.Description, L"WinUSB"))
				continue;
			BOOL reboot = FALSE;
			if (SetupDiSetSelectedDriverW(set, item, &driver) && DiInstallDevice(NULL, set, item, &driver, 0, &reboot))
			{
				ok = 1;
				// Windows couldn't stop the device (its Bluetooth had it open): the old driver keeps running until a
				// restart. Said so, rather than reported as done.
				if (reboot)
					needs_restart = 1;
			}
			else
				fwprintf(stderr, L"%ls: installing %ls failed (error 0x%08lx)\n", id, driver.Description, GetLastError());
			break;
		}
		SetupDiDestroyDriverInfoList(set, item, SPDIT_CLASSDRIVER);
	}
	if (!ok && old_class[0])
		SetupDiSetDeviceRegistryPropertyW(set, item, SPDRP_CLASSGUID, (const BYTE *)old_class, (DWORD)((wcslen(old_class) + 1) * sizeof(wchar_t)));
	return ok;
}

static int restore_driver(HDEVINFO set, SP_DEVINFO_DATA *item)
{
	// Put on WinUSB by Zadig: its driver package (provider "libwdi", made for this adapter alone) stays in Windows and
	// could be picked again instead of the Bluetooth driver. Removed first; nothing else is touched
	HKEY key = SetupDiOpenDevRegKey(set, item, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_READ);
	if (key != INVALID_HANDLE_VALUE)
	{
		wchar_t inf[MAX_PATH] = { 0 };
		DWORD size = sizeof(inf) - sizeof(wchar_t), type = 0;
		if (RegQueryValueExW(key, L"InfPath", NULL, &type, (BYTE *)inf, &size) == ERROR_SUCCESS && type == REG_SZ && _wcsnicmp(inf, L"oem", 3) == 0)
		{
			wchar_t windows[MAX_PATH], path[MAX_PATH], provider[64] = { 0 };
			GetWindowsDirectoryW(windows, MAX_PATH);
			swprintf(path, MAX_PATH, L"%ls\\INF\\%ls", windows, inf);
			GetPrivateProfileStringW(L"Version", L"Provider", L"", provider, 64, path);
			if (_wcsicmp(provider, L"libwdi") == 0)
			{
				if (SetupUninstallOEMInfW(inf, SUOI_FORCEDELETE, NULL))
					printf("@removed %ls (Zadig's driver package)\n", inf);
				else
					fwprintf(stderr, L"%ls: couldn't remove Zadig's driver package (error %lu)\n", inf, GetLastError());
			}
		}
		RegCloseKey(key);
	}
	// Gone and found again: Windows then picks its best driver, the dongle's own
	BOOL reboot = FALSE;
	if (!DiUninstallDevice(NULL, set, item, 0, &reboot))
		return 0;
	if (reboot)
		needs_restart = 1;
	DEVINST root;
	if (CM_Locate_DevNodeW(&root, NULL, CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS)
		CM_Reenumerate_DevNode(root, CM_REENUMERATE_SYNCHRONOUS);
	return 1;
}

int wmain(int argc, wchar_t **argv)
{
	if (argc < 2)
	{
		printf("@error usage: list | install [--device <id>] | restore [--device <id>]\n");
		return 1;
	}
	const wchar_t *action = argv[1];
	const wchar_t *device = NULL;
	for (int i = 2; i + 1 < argc; ++i)
		if (wcscmp(argv[i], L"--device") == 0)
			device = argv[i + 1];
	const int list = wcscmp(action, L"list") == 0, install = wcscmp(action, L"install") == 0, restore = wcscmp(action, L"restore") == 0;
	if (!list && !install && !restore)
	{
		printf("@error unknown command\n");
		return 1;
	}

	if (!list && !elevated())
	{
		wchar_t args[600];
		swprintf(args, 600, device ? L"%ls --device \"%ls\"" : L"%ls", action, device);
		const int code = run_elevated(args);
		if (code == 0)
			printf("@done %ls\n", action);
		else if (code == 2)
			printf("@error That Bluetooth adapter isn't plugged in.\n");
		else if (code == 4)
			printf("@error Administrator rights are needed to switch the dongle's driver.\n");
		else if (code == 5)
			printf("@error Windows is still using it: the switch takes effect only after a restart.\n");
		else
			printf("@error Switching the dongle's driver failed.\n");
		return code;
	}

	HDEVINFO set = SetupDiGetClassDevsW(NULL, L"USB", NULL, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (set == INVALID_HANDLE_VALUE)
		return 3;
	int found = 0, failed = 0;
	SP_DEVINFO_DATA item = { sizeof(item) };
	for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &item); ++i)
	{
		wchar_t id[256];
		if (!SetupDiGetDeviceInstanceIdW(set, &item, id, 256, NULL))
			continue;
		if (wcsstr(id, L"&MI_") || (device && _wcsicmp(id, device) != 0))
			continue;
		const dongle_t *d = supported(id);
		// Any Bluetooth adapter when named (MicroShock names the one chosen), or listed; otherwise the table's alone
		if (!d && !((list || device) && is_bluetooth(set, &item)))
			continue;
		const wchar_t *vid = wcsstr(id, L"VID_"), *pid = wcsstr(id, L"PID_");
		unsigned vendor = 0, product = 0;
		if (!vid || !pid || swscanf(vid + 4, L"%4x", &vendor) != 1 || swscanf(pid + 4, L"%4x", &product) != 1)
			continue;
		const int built_in = is_built_in(set, &item, vendor);
		if (built_in && !device && !list)
			continue; // Windows' own Bluetooth: switched only when named
		++found;
		wchar_t service[64] = { 0 };
		SetupDiGetDeviceRegistryPropertyW(set, &item, SPDRP_SERVICE, NULL, (BYTE *)service, sizeof(service), NULL);
		const int on_winusb = _wcsicmp(service, L"WinUSB") == 0;
		if (list)
		{
			wchar_t name[256];
			name_of(set, &item, d, name, 256);
			printf("@driver %ls|%ls|%04X:%04X|%ls|%d\n", id, name, vendor, product, service[0] ? service : L"(none)", built_in);
		}
		else if (install && !on_winusb)
			failed += !install_winusb(set, &item, id);
		else if (restore && on_winusb)
			failed += !restore_driver(set, &item);
	}
	SetupDiDestroyDeviceInfoList(set);
	if (!found)
		return 2;
	return failed ? 3 : needs_restart ? 5 : 0;
}
