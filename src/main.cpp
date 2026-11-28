// MicroShock Dongle: MicroShock's dongle window on its own. It sets USB Bluetooth adapters up as dongles (and gives
// them back), starts and stops their helpers, and finds, pairs, connects and forgets controllers on them, with the
// same helper and the same code as MicroShock's plug-in (DonglePlugin.cpp, compiled from MicroShock's source).
// Controllers on the dongles are shown to Windows and games as virtual USB controllers (VirtualPads.cpp). Settings are kept in MicroShockDongle.ini next to the exe; the helper keeps its pairings in
// plugins\JoyShockMapper-dongle\data, its own, apart from MicroShock's.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <commdlg.h>
#include <cfgmgr32.h>
#include <shellapi.h>

#include "DonglePlugin.h"
#include "dongle.h"
#include "VirtualPads.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "comdlg32")
#pragma comment(lib, "cfgmgr32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "version")
#pragma comment(lib, "advapi32")

using namespace std;
using slint::SharedString;
using slint::VectorModel;

namespace
{
optional<slint::ComponentHandle<DongleWindow>> g_ui;

// ---- Settings: key=value lines next to the exe --------------------------------------------------------------------

filesystem::path Folder()
{
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	return filesystem::path(path).parent_path();
}

map<string, string> g_memory;

void LoadMemory()
{
	ifstream in(Folder() / "MicroShockDongle.ini");
	for (string line; getline(in, line);)
		if (const size_t equals = line.find('='); equals != string::npos)
			g_memory[line.substr(0, equals)] = line.substr(equals + 1);
}

void Remember(const string &key, const string &value)
{
	g_memory[key] = value;
	ofstream out(Folder() / "MicroShockDongle.ini", ios::trunc);
	for (auto &[k, v] : g_memory)
		out << k << '=' << v << '\n';
}

// ---- What the window shows, as MicroShock's dongle window does (SlintWindow.cpp's UpdateDongle) ---------------------

string g_dongleError;              // the last start that failed, until the next one
atomic<bool> g_dongleBusy{ false }; // stopping takes a moment, on its own thread
map<string, string> g_dongleNames; // controller names by address, remembered so a paired one is named while it's off

void RememberDongleNames()
{
	string text;
	for (auto &[address, name] : g_dongleNames)
		text += address + "=" + name + ";";
	Remember("dongle_names", text);
}

void LoadDongleNames(const string &text)
{
	stringstream entries(text);
	for (string entry; getline(entries, entry, ';');)
		if (const size_t equals = entry.find('='); equals != string::npos)
			g_dongleNames[entry.substr(0, equals)] = entry.substr(equals + 1);
}

// The dongles, in the dropdown's order (each one's USB instance ID)
vector<string> g_adapterKeys;
int g_adapterIndex = 0;
string g_savedAdapter; // the one chosen last time, picked once the dongles are listed
mutex g_dongleSwitchMutex;
string g_dongleSwitching;
bool g_dongleSwitchBusy = false;
string g_confirmBuiltIn; // the PC's own adapter, clicked once: a second click switches it
chrono::steady_clock::time_point g_confirmBuiltInAt;

string SelectedAdapter()
{
	return g_adapterIndex >= 0 && g_adapterIndex < int(g_adapterKeys.size()) ? g_adapterKeys[g_adapterIndex] : string();
}

// A device's problem code (CM_PROB_...), 0 if it has none or can't be found
ULONG ProblemCode(const string &instanceId)
{
	DEVINST node = 0;
	ULONG status = 0, problem = 0;
	if (CM_Locate_DevNodeA(&node, const_cast<char *>(instanceId.c_str()), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS ||
	  CM_Get_DevNode_Status(&status, &problem, node, 0) != CR_SUCCESS)
		return 0;
	return (status & DN_HAS_PROBLEM) ? problem : 0;
}

void UpdateDongle()
{
	auto &ui = *g_ui;
	const auto dongles = JSM::Dongle::ListDongles();
	string selected = SelectedAdapter();
	if (!g_savedAdapter.empty())
	{
		selected = g_savedAdapter;
		g_savedAdapter.clear();
	}
	vector<string> keys;
	auto names = make_shared<VectorModel<SharedString>>();
	for (auto &d : dongles)
	{
		keys.push_back(d.id);
		names->push_back(SharedString(JSM::Dongle::Label(d.id) + (d.winusb ? "" : " - needs WinUSB")));
	}
	int index = 0;
	for (size_t i = 0; i < keys.size(); ++i)
		if (keys[i] == selected)
			index = int(i);
	g_adapterKeys = keys;
	g_adapterIndex = index;
	selected = SelectedAdapter();
	static vector<string> shownNames;
	vector<string> nameList;
	for (size_t i = 0; i < names->row_count(); ++i)
		nameList.push_back(string(*names->row_data(i)));
	if (nameList != shownNames)
	{
		shownNames = nameList;
		ui->set_dongle_adapters(names);
	}
	if (ui->get_dongle_adapter_index() != index)
		ui->set_dongle_adapter_index(index);

	// The USB Bluetooth adapters that aren't dongles yet, looked for every 2 s (going through every USB device takes a
	// while). One that drops off is kept for 10 s: a second adapter on Windows' Bluetooth driver keeps failing to start
	// (Windows runs one at a time, problem code 31) and drops off and comes back every couple of seconds.
	static vector<BluetoothAdapterRow> shownCandidates;
	static map<string, pair<BluetoothAdapterRow, chrono::steady_clock::time_point>> seen;
	static auto candidatesAt = chrono::steady_clock::time_point{};
	const auto now = chrono::steady_clock::now();
	if (now - candidatesAt > chrono::seconds(2))
	{
		candidatesAt = now;
		for (auto &a : JSM::Dongle::ListAdapters())
		{
			if (a.winusb)
			{
				seen.erase(a.id);
				continue;
			}
			BluetoothAdapterRow row;
			row.id = SharedString(a.id);
			row.name = SharedString(a.name);
			string detail = "USB ID " + a.usbId + (a.builtIn ? ". Built into this PC: it's Windows' Bluetooth." : ". On Windows' Bluetooth driver.");
			if (ProblemCode(a.id) == CM_PROB_FAILED_ADD)
				detail += " Windows can't start it: it runs one Bluetooth adapter at a time, so this one keeps dropping off and coming back. Use as dongle takes it off Windows' driver.";
			row.detail = SharedString(detail);
			row.built_in = a.builtIn;
			seen[a.id] = { row, now };
		}
		vector<BluetoothAdapterRow> rows;
		for (auto it = seen.begin(); it != seen.end();)
			if (now - it->second.second > chrono::seconds(10))
				it = seen.erase(it);
			else
				rows.push_back((it++)->second.first);
		if (rows != shownCandidates)
		{
			shownCandidates = rows;
			ui->set_dongle_candidates(make_shared<VectorModel<BluetoothAdapterRow>>(rows));
		}
	}
	{
		lock_guard guard(g_dongleSwitchMutex);
		ui->set_dongle_switching(SharedString(g_dongleSwitching));
		ui->set_dongle_switch_busy(g_dongleSwitchBusy);
	}

	bool namesChanged = false;
	const auto learn = [&namesChanged](const string &address, const string &name)
	{
		if (!name.empty() && g_dongleNames[address] != name)
		{
			g_dongleNames[address] = name;
			namesChanged = true;
		}
	};

	vector<DongleDevice> devices;
	set<string> listed, chosenHears;
	if (!selected.empty())
		for (auto &found : JSM::Dongle::GetStatus(selected).nearby)
			chosenHears.insert(found.address);

	JSM::Dongle::Status chosen;
	string chosenLabel;
	for (auto &dongle : dongles)
	{
		const auto status = JSM::Dongle::GetStatus(dongle.id);
		const string label = JSM::Dongle::Label(dongle.id);
		if (dongle.id == selected)
		{
			chosen = status;
			chosenLabel = label;
		}
		for (auto &found : status.nearby)
			learn(found.address, found.name);
		for (auto &c : status.classic)
			if (!c.kind.empty())
				learn(c.address, c.kind);
		const auto add = [&](const string &address, bool paired, const JSM::Dongle::Nearby *found)
		{
			DongleDevice device;
			device.address = SharedString(dongle.id + "|" + address);
			const auto name = g_dongleNames.find(address);
			string shown = name != g_dongleNames.end() ? name->second : (found && !found->name.empty() ? found->name : address);
			if (const size_t cut = shown.find(" (paired"); cut != string::npos)
				shown.erase(cut);
			device.name = SharedString(shown);
			device.paired = paired;
			const JSM::Dongle::Status::Classic *classic = nullptr;
			for (auto &c : status.classic)
				if (c.address == address)
					classic = &c;
			device.connected = classic != nullptr;
			device.connecting = status.connecting == address;
			string detail = address + "  ";
			const JSM::Dongle::Status::Switch2 *switch2 = nullptr;
			for (auto &pad : status.switch2)
				if (pad.address == address)
					switch2 = &pad;
			if (switch2)
			{
				device.connected = true;
				device.name = SharedString(switch2->name);
				char line[220];
				snprintf(line, sizeof(line), "Connected via %s: %d reports/s, link every %.2f ms (at most %.0f a second).", label.c_str(), switch2->reports,
				  switch2->interval * 1.25, switch2->interval ? 800.0 / switch2->interval : 0.0);
				detail += line;
			}
			else if (classic)
			{
				const bool typesItself = classic->kind == "Agyro" || classic->kind == "Akymro";
				detail += "Connected via " + label +
				          (typesItself ? string(": works as a mouse and keyboard.")
				                       : (!classic->kind.empty() ? ": " + classic->kind : string()) +
				                           (VirtualPads::Enabled() ? ", shown to Windows and games." : ". Show controllers to Windows and games is off (Settings)."));
			}
			else if (device.connecting)
				detail += paired ? "Connecting via " + label + ": turn it on." : "Pairing with " + label + ": keep it in pairing mode.";
			else if (paired)
				detail += "Paired with " + label + ": it connects by itself when it turns on.";
			else
				detail += "Found by " + label + ", in pairing mode: press Pair.";
			if (found && found->rssi)
				detail += "  " + to_string(found->rssi) + " dBm";
			if (classic && !switch2 && classic->linkMode.size())
			{
				char line[200];
				const double kbitIn = classic->linkIn * 8 / 1000.0, kbitOut = classic->linkOut * 8 / 1000.0;
				snprintf(line, sizeof(line), "\n%d reports/s. In %.2f kB/s (%.1f kbit/s), out %.2f kB/s (%.1f kbit/s): %.1f%% of 723 kbit/s.",
				  classic->linkReports, classic->linkIn / 1000.0, kbitIn, classic->linkOut / 1000.0, kbitOut, (kbitIn + kbitOut) / 723.2 * 100);
				detail += line;
				if (classic->linkInterval > 0)
				{
					snprintf(line, sizeof(line), " Sniff every %.2f ms: the radio is busy about %.0f%% of the time.", classic->linkInterval * 0.625,
					  min(200.0 / classic->linkInterval, 100.0));
					detail += line;
				}
				else
					detail += " Active link, no sniff.";
			}
			device.detail = SharedString(detail);
			devices.push_back(device);
		};
		for (auto &address : status.paired)
		{
			const JSM::Dongle::Nearby *found = nullptr;
			for (auto &n : status.nearby)
				if (n.address == address)
					found = &n;
			add(address, true, found);
		}
		for (auto &found : status.nearby)
			if (find(status.paired.begin(), status.paired.end(), found.address) == status.paired.end() && !listed.count(found.address) &&
			  (dongle.id == selected || !chosenHears.count(found.address)))
			{
				add(found.address, false, &found);
				listed.insert(found.address);
			}
	}
	if (namesChanged)
		RememberDongleNames();
	static vector<DongleDevice> shownDevices;
	if (devices != shownDevices)
	{
		shownDevices = devices;
		ui->set_dongle_devices(make_shared<VectorModel<DongleDevice>>(devices));
	}

	string text, nearby;
	if (selected.empty())
	{
		ui->set_dongle_running(false);
		ui->set_dongle_found(false);
		ui->set_dongle_scanning(false);
		text = "No dongle yet. Under Bluetooth adapters, press Use as dongle for the USB Bluetooth adapter to use.";
		ui->set_dongle_name(SharedString(""));
		ui->set_dongle_details(SharedString(""));
		nearby = "Controllers show here once a dongle is running.";
	}
	else
	{
		const JSM::Dongle::Adapter *adapter = nullptr;
		for (auto &d : dongles)
			if (d.id == selected)
				adapter = &d;
		ui->set_dongle_running(chosen.running);
		ui->set_dongle_found(chosen.found);
		ui->set_dongle_scanning(chosen.scanning);
		ui->set_dongle_path(SharedString(chosen.exePath));
		if (g_dongleBusy)
			text = "Stopping...";
		else if (adapter && !adapter->winusb)
			text = "This dongle is on Windows' Bluetooth driver: press Use as dongle for it under Bluetooth adapters.";
		else if (chosen.running)
			text = chosen.text.empty() ? string("Starting...") : chosen.text;
		else if (!chosen.found)
			text = "The dongle helper isn't here. Put JoyShockMapper-dongle.exe in plugins\\JoyShockMapper-dongle next to this program, or choose where it is.";
		else
			text = "Stopped. Find controllers starts it.";
		if (!chosen.error.empty())
			text += "\n" + chosen.error;
		if (!g_dongleError.empty() && !chosen.running)
			text += "\n" + g_dongleError;
		ui->set_dongle_name(SharedString(chosenLabel));
		string details;
		if (!chosen.dongleId.empty())
			details += "USB ID: " + chosen.dongleId + "\n";
		details += "Device: " + selected + "\n";
		if (!chosen.address.empty())
			details += "Address: " + chosen.address + "\n";
		if (!chosen.chip.empty())
			details += "Chip: " + chosen.chip + "\n";
		if (!chosen.firmware.empty())
			details += "Firmware: " + chosen.firmware + "\n";
		if (chosen.leOff)
			details += "Classic only: no Bluetooth LE, so no Joy-Con 2 on it\n";
		details += "Helper: " + chosen.exePath;
		ui->set_dongle_details(SharedString(details));
		nearby = chosen.leOff ?
		  (chosen.scanning ? "Looking... put a Classic controller in pairing mode (Joy-Con, Pro Controller, DualSense)." :
		                     "None yet. Press Find controllers, then put a Classic controller in pairing mode (Joy-Con, Pro Controller, DualSense).") :
		  (chosen.scanning ? "Looking... put a controller in pairing mode." : "None yet. Press Find controllers, then put a controller in pairing mode.");
	}
	ui->set_dongle_status(SharedString(text));
	ui->set_dongle_nearby(SharedString(nearby));
}

filesystem::path g_lookFrom; // the MapperWindow.ini the look came from, for About

string Narrow(const wstring &text)
{
	if (text.empty())
		return {};
	const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
	string out(size_t(size), '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), size, nullptr, nullptr);
	return out;
}

// About > Info: this copy and what it runs with
string FileVersion(const filesystem::path &file)
{
	DWORD ignored = 0;
	const DWORD size = GetFileVersionInfoSizeW(file.c_str(), &ignored);
	vector<uint8_t> data(size);
	VS_FIXEDFILEINFO *info = nullptr;
	UINT length = 0;
	if (!size || !GetFileVersionInfoW(file.c_str(), 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void **>(&info), &length) || !info)
		return {};
	return to_string(HIWORD(info->dwFileVersionMS)) + "." + to_string(LOWORD(info->dwFileVersionMS)) + "." + to_string(HIWORD(info->dwFileVersionLS)) + "." +
	  to_string(LOWORD(info->dwFileVersionLS));
}

string RegistryText(const wchar_t *name)
{
	wchar_t value[128] = {};
	DWORD size = sizeof(value);
	if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS)
		return {};
	return Narrow(value);
}

void FillAbout(DongleWindow &ui)
{
	vector<InfoRow> rows;
	const auto add = [&rows](const string &label, const string &value) { rows.push_back({ SharedString(label), SharedString(value) }); };
	add("Version", "v0.1, built " + string(__DATE__) + " (64-bit)");

	// Windows: 11 from build 22000 on, whatever the product name still says
	const string build = RegistryText(L"CurrentBuildNumber");
	DWORD ubr = 0, size = sizeof(ubr);
	RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &size);
	const bool eleven = !build.empty() && stoi(build) >= 22000;
	string edition = RegistryText(L"EditionID");
	if (edition == "Professional")
		edition = "Pro";
	const string display = RegistryText(L"DisplayVersion");
	add("Windows", string(eleven ? "Windows 11" : "Windows 10") + (edition.empty() ? "" : " " + edition) + (display.empty() ? "" : " " + display) +
	  (build.empty() ? "" : ", build " + build + (ubr ? "." + to_string(ubr) : "")));

	wchar_t backend[64] = {};
	GetEnvironmentVariableW(L"SLINT_BACKEND", backend, 64);
	add("Window", "Slint " SLINT_VERSION_STRING ", " + string(wcsstr(backend, L"software") ? "software renderer (on the CPU)" : Narrow(backend)));

	const filesystem::path helperFolder = Folder() / "plugins" / "JoyShockMapper-dongle";
	const auto found = [](const filesystem::path &p)
	{
		error_code ignored;
		return filesystem::exists(p, ignored);
	};
	add("Dongle helper", found(helperFolder / "JoyShockMapper-dongle.exe") ? "found, in the plugins folder: runs the dongles" : "missing from the plugins folder");
	add("Driver tool", found(helperFolder / "JoyShockMapper-dongle-driver.exe") ? "found: puts adapters on Windows' WinUSB" : "missing from the plugins folder");

	wchar_t usbip[MAX_PATH] = {};
	wchar_t programs[MAX_PATH] = {};
	string virtualPads = "usbip-win2 isn't installed: no virtual controllers";
	if (GetEnvironmentVariableW(L"ProgramW6432", programs, MAX_PATH) || GetEnvironmentVariableW(L"ProgramFiles", programs, MAX_PATH))
	{
		const filesystem::path tool = filesystem::path(programs) / "USBip" / "usbip.exe";
		if (found(tool))
		{
			const string version = FileVersion(tool);
			virtualPads = "usbip-win2" + (version.empty() ? string() : " " + version) + ", with this program's own USB/IP server";
		}
	}
	else if (SearchPathW(nullptr, L"usbip.exe", nullptr, MAX_PATH, usbip, nullptr))
		virtualPads = "usbip-win2, with this program's own USB/IP server";
	add("Virtual controllers", virtualPads);
	ui.set_about_info(std::make_shared<slint::VectorModel<InfoRow>>(rows));
}

// MicroShock's look (its MapperWindow.ini): colour style, light or dark, its own colours and shape. Next to this program
// first, then MicroShock's usual place; "microshock_folder" in MicroShockDongle.ini says where, if it's elsewhere.
void ApplyMicroShockLook(DongleWindow &ui)
{
	vector<filesystem::path> places;
	if (auto set = g_memory.find("microshock_folder"); set != g_memory.end() && !set->second.empty())
		places.push_back(set->second);
	places.push_back(Folder());
	places.push_back(Folder().parent_path());
	places.push_back(L"C:\\Program Files\\MicroShock");
	map<string, string> look;
	for (auto &place : places)
	{
		ifstream in(place / "MapperWindow.ini");
		if (!in)
			continue;
		for (string line; getline(in, line);)
			if (const size_t equals = line.find('='); equals != string::npos)
				look[line.substr(0, equals)] = line.substr(equals + 1);
		g_lookFrom = place / "MapperWindow.ini";
		break;
	}
	if (look.empty())
		return;
	auto &theme = ui.global<Theme>();
	const auto number = [&look](const char *key, auto setter)
	{
		if (auto found = look.find(key); found != look.end() && !found->second.empty())
			setter(stof(found->second));
	};
	number("look_gradient", [&](float v) { theme.set_look_gradient(v); });
	number("look_gradient_distance", [&](float v) { theme.set_look_gradient_distance(v); });
	number("look_shadow_size", [&](float v) { theme.set_look_shadow_size(v); });
	number("look_shadow_dark", [&](float v) { theme.set_look_shadow_dark(v); });
	number("look_glass", [&](float v) { theme.set_look_glass(v); });
	number("look_shine", [&](float v) { theme.set_look_shine(v); });
	number("look_shine_width", [&](float v) { theme.set_look_shine_width(v); });
	number("look_text_light", [&](float v) { theme.set_look_text_light(v); });
	number("look_highlight", [&](float v) { theme.set_look_highlight(v); });
	number("look_gradient_direction", [&](float v) { theme.set_look_gradient_direction(v); });
	number("look_radius", [&](float v) { theme.set_look_radius(v); });
	vector<slint::Color> custom(11, slint::Color{});
	for (size_t i = 0; i < custom.size(); ++i)
		if (auto found = look.find("look_color_" + to_string(i)); found != look.end() && found->second.size() == 6)
		{
			const unsigned long rgb = strtoul(found->second.c_str(), nullptr, 16);
			custom[i] = slint::Color::from_argb_uint8(255, uint8_t(rgb >> 16), uint8_t(rgb >> 8), uint8_t(rgb));
		}
	theme.set_custom(make_shared<VectorModel<slint::Color>>(custom));
	ui.set_look_retro(look["color_style"] == "1");
	// Theme 1 is dark, 2 follows Windows
	bool dark = look["theme"] == "1";
	if (look["theme"] == "2")
	{
		DWORD light = 1, size = sizeof(light);
		RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
		dark = light == 0;
	}
	ui.set_look_dark(dark);
}

pair<string, string> Split(const SharedString &key)
{
	const string text(key);
	const size_t bar = text.rfind('|');
	return bar == string::npos ? pair<string, string>{ SelectedAdapter(), text } : pair<string, string>{ text.substr(0, bar), text.substr(bar + 1) };
}

void Wire(DongleWindow &ui)
{

	ui.on_dongle_use([](SharedString key)
	  {
		const string id(key);
		bool builtIn = false;
		string name = id;
		for (auto &a : JSM::Dongle::ListAdapters())
			if (a.id == id)
			{
				builtIn = a.builtIn;
				name = a.name;
			}
		lock_guard guard(g_dongleSwitchMutex);
		if (g_dongleSwitchBusy)
			return;
		if (builtIn && !(g_confirmBuiltIn == id && chrono::steady_clock::now() - g_confirmBuiltInAt < chrono::seconds(10)))
		{
			g_confirmBuiltIn = id;
			g_confirmBuiltInAt = chrono::steady_clock::now();
			g_dongleSwitching = name + " is this PC's own Bluetooth: as a dongle, Windows loses its Bluetooth (mice, keyboards, headsets on it) until it's removed again. Click Use as dongle again within 10 seconds to go ahead.";
			return;
		}
		g_confirmBuiltIn.clear();
		g_dongleSwitchBusy = true;
		g_dongleSwitching = "Switching " + name + " to WinUSB... Windows asks for administrator rights.";
		thread([id, name]
		  {
			const string error = JSM::Dongle::UseAsDongle(id);
			lock_guard done(g_dongleSwitchMutex);
			g_dongleSwitchBusy = false;
			if (error.empty())
			{
				g_dongleSwitching = name + " is a dongle now: Start runs it.";
				slint::invoke_from_event_loop([id] { g_savedAdapter = id; });
			}
			else
				g_dongleSwitching = "Couldn't make " + name + " a dongle: " + error;
		  })
		  .detach();
	  });
	ui.on_dongle_remove([]
	  {
		const string id = SelectedAdapter();
		if (id.empty())
			return;
		const string name = JSM::Dongle::Label(id);
		lock_guard guard(g_dongleSwitchMutex);
		if (g_dongleSwitchBusy)
			return;
		g_dongleSwitchBusy = true;
		g_dongleSwitching = "Giving " + name + " back to Windows' Bluetooth... Windows asks for administrator rights.";
		thread([id, name]
		  {
			const string error = JSM::Dongle::RemoveDongle(id);
			lock_guard done(g_dongleSwitchMutex);
			g_dongleSwitchBusy = false;
			g_dongleSwitching = error.empty() ? name + " is back on Windows' Bluetooth." : "Couldn't remove " + name + ": " + error;
		  })
		  .detach();
	  });
	ui.on_dongle_adapter_set([](int index)
	  {
		g_adapterIndex = index;
		Remember("dongle_adapter", SelectedAdapter());
		g_dongleError.clear();
	  });
	ui.on_dongle_start_stop([]
	  {
		const string adapter = SelectedAdapter();
		if (adapter.empty())
			return;
		if (JSM::Dongle::GetStatus(adapter).running)
		{
			if (!g_dongleBusy.exchange(true))
				thread([adapter]
				  {
					JSM::Dongle::Stop(adapter);
					g_dongleBusy = false;
				  })
				  .detach();
		}
		else
			g_dongleError = JSM::Dongle::Start(adapter);
	  });
	ui.on_dongle_scan([]
	  {
		const string adapter = SelectedAdapter();
		if (adapter.empty())
			return;
		if (!JSM::Dongle::GetStatus(adapter).running)
			g_dongleError = JSM::Dongle::Start(adapter);
		JSM::Dongle::Scan(adapter);
	  });
	ui.on_dongle_connect([](SharedString key)
	  {
		const auto [adapter, address] = Split(key);
		JSM::Dongle::Connect(adapter, address);
	  });
	ui.on_dongle_disconnect([](SharedString key)
	  {
		const auto [adapter, address] = Split(key);
		JSM::Dongle::Disconnect(adapter, address);
	  });
	ui.on_dongle_forget([](SharedString key)
	  {
		const auto [adapter, address] = Split(key);
		JSM::Dongle::Forget(adapter, address);
	  });
	ui.on_dongle_autostart_toggled([](bool on) { Remember("dongle_autostart", on ? "1" : "0"); });
	ui.on_dongle_browse([]
	  {
		wchar_t file[MAX_PATH] = L"JoyShockMapper-dongle.exe";
		OPENFILENAMEW open{ sizeof(OPENFILENAMEW) };
		open.lpstrFilter = L"Dongle helper\0JoyShockMapper-dongle*.exe\0Programs\0*.exe\0";
		open.lpstrFile = file;
		open.nMaxFile = MAX_PATH;
		open.lpstrTitle = L"Where is JoyShockMapper-dongle.exe?";
		open.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
		if (GetOpenFileNameW(&open))
		{
			const string path = filesystem::path(file).string();
			JSM::Dongle::SetExePath(path);
			Remember("dongle_path", path);
			g_dongleError.clear();
		}
	  });
}
// ---- Its own settings: start with Windows, start minimized, close to the tray -------------------------------------

atomic<bool> g_closeToTray{ false };
constexpr UINT WM_TRAY = WM_APP + 1, WM_SHOW_MAIN = WM_APP + 2;
const wchar_t *const TRAY_CLASS = L"MicroShockDongleTray";
const wchar_t *const RUN_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t *const RUN_NAME = L"MicroShock Dongle";
NOTIFYICONDATAW g_tray{};

bool StartsWithWindows()
{
	return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, RUN_NAME, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

void SetStartWithWindows(bool on)
{
	HKEY key;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
		return;
	if (on)
	{
		wchar_t exe[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		const wstring command = L"\"" + wstring(exe) + L"\" --startup";
		RegSetValueExW(key, RUN_NAME, 0, REG_SZ, reinterpret_cast<const BYTE *>(command.c_str()), DWORD((command.size() + 1) * sizeof(wchar_t)));
	}
	else
		RegDeleteValueW(key, RUN_NAME);
	RegCloseKey(key);
}

// The window back from the tray (or from minimized), in front
void ShowMain()
{
	slint::invoke_from_event_loop([]
	  {
		if (!g_ui)
			return;
		(*g_ui)->show();
		(*g_ui)->window().set_minimized(false);
		if (HWND window = FindWindowW(nullptr, L"MicroShock Dongle"))
			SetForegroundWindow(window);
	  });
}

void Quit()
{
	slint::invoke_from_event_loop([] { slint::quit_event_loop(); });
}

// Closing the window: to the tray, which keeps the dongles running, or quitting
void CloseMain()
{
	if (g_closeToTray)
		(*g_ui)->hide();
	else
		slint::quit_event_loop();
}

LRESULT CALLBACK TrayProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_TRAY)
	{
		const UINT what = LOWORD(lParam);
		if (what == WM_LBUTTONUP || what == WM_LBUTTONDBLCLK)
			ShowMain();
		else if (what == WM_RBUTTONUP || what == WM_CONTEXTMENU)
		{
			POINT at;
			GetCursorPos(&at);
			HMENU menu = CreatePopupMenu();
			AppendMenuW(menu, MF_STRING, 1, L"Show");
			AppendMenuW(menu, MF_STRING, 2, L"Quit");
			SetForegroundWindow(window);
			const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, window, nullptr);
			DestroyMenu(menu);
			if (chosen == 1)
				ShowMain();
			else if (chosen == 2)
				Quit();
		}
		return 0;
	}
	if (message == WM_SHOW_MAIN) // a second start: this one shows itself instead
	{
		ShowMain();
		return 0;
	}
	return DefWindowProcW(window, message, wParam, lParam);
}

// The tray icon, on a thread of its own with a hidden window for its messages
void StartTray()
{
	thread([]
	  {
		WNDCLASSW wc{};
		wc.lpfnWndProc = TrayProc;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = TRAY_CLASS;
		RegisterClassW(&wc);
		HWND window = CreateWindowW(TRAY_CLASS, L"", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
		g_tray.cbSize = sizeof(g_tray);
		g_tray.hWnd = window;
		g_tray.uID = 1;
		g_tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
		g_tray.uCallbackMessage = WM_TRAY;
		g_tray.hIcon = static_cast<HICON>(LoadImageW(wc.hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
		wcscpy_s(g_tray.szTip, L"MicroShock Dongle");
		Shell_NotifyIconW(NIM_ADD, &g_tray);
		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0) > 0)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	  })
	  .detach();
}
} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR commandLine, int)
{
	// The virtual controllers on their own, for checking them without a dongle: the log goes next to the program
	if (const wchar_t *test = commandLine ? wcsstr(commandLine, L"--virtual-test") : nullptr)
	{
		const int seconds = std::max(1, _wtoi(test + 14));
		wchar_t exe[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		ofstream(filesystem::path(exe).parent_path() / "virtual-test.log") << VirtualPads::SelfTest(seconds == 1 ? 10 : seconds);
		return 0;
	}
	// One at a time: two of them would fight over the same dongles
	HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\MicroShockDongle");
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		// The one running shows itself, even from the tray
		if (HWND other = FindWindowW(TRAY_CLASS, nullptr))
			PostMessageW(other, WM_SHOW_MAIN, 0, 0);
		return 0;
	}
	LoadMemory();
	if (auto path = g_memory.find("dongle_path"); path != g_memory.end() && !path->second.empty())
		JSM::Dongle::SetExePath(path->second);
	if (auto names = g_memory.find("dongle_names"); names != g_memory.end())
		LoadDongleNames(names->second);
	if (auto adapter = g_memory.find("dongle_adapter"); adapter != g_memory.end())
		g_savedAdapter = adapter->second;

	// As MicroShock: Slint's software renderer, on the CPU and only what changed. The GPU renderer loads the graphics
	// driver into the program (far more memory) and keeps the GPU busy. SLINT_BACKEND set beforehand still wins.
	if (GetEnvironmentVariableW(L"SLINT_BACKEND", nullptr, 0) == 0)
		SetEnvironmentVariableW(L"SLINT_BACKEND", L"winit-software");
	auto ui = DongleWindow::create();
	g_ui = ui;
	{
		wchar_t backend[64] = {};
		GetEnvironmentVariableW(L"SLINT_BACKEND", backend, 64);
		ui->global<Theme>().set_flat(wcsstr(backend, L"software") != nullptr); // it squares off gradients: plain colours
	}
	ui->set_version("v0.1");
	ui->set_dongle_autostart(g_memory["dongle_autostart"] == "1");
	ApplyMicroShockLook(*ui);
	FillAbout(*ui);
	Wire(*ui);
	if (g_memory["dongle_autostart"] == "1")
		g_dongleError = JSM::Dongle::StartAll();

	// Its own settings
	g_closeToTray = g_memory["close_to_tray"] == "1";
	ui->set_pref_start_windows(StartsWithWindows());
	ui->set_pref_start_minimized(g_memory["start_minimized"] == "1");
	ui->set_pref_close_tray(g_closeToTray);
	VirtualPads::SetEnabled(g_memory["virtual_pads"] != "0");
	ui->set_pref_virtual_pads(VirtualPads::Enabled());
	ui->on_pref_toggled([](SharedString key, bool on)
	  {
		if (key == "start_windows")
		{
			SetStartWithWindows(on);
			(*g_ui)->set_pref_start_windows(StartsWithWindows());
			return;
		}
		Remember(string(key), on ? "1" : "0");
		if (key == "close_to_tray")
			g_closeToTray = on;
		if (key == "virtual_pads")
			VirtualPads::SetEnabled(on);
	  });
	ui->on_open_url([](slint::SharedString url)
	  { ShellExecuteA(nullptr, "open", string(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL); });
	ui->on_close([] { CloseMain(); });
	ui->window().on_close_requested([]
	  {
		CloseMain();
		return slint::CloseRequestResponse::HideWindow;
	  });
	StartTray();

	UpdateDongle();
	slint::Timer tick(chrono::milliseconds(300), []
	  {
		  UpdateDongle();
		  if (g_ui)
			  (*g_ui)->set_virtual_status(slint::SharedString(VirtualPads::Status()));
	  });
	// Start minimized: to the tray when closing goes there, else minimized on the taskbar
	const bool minimized = g_memory["start_minimized"] == "1";
	if (!(minimized && g_closeToTray))
	{
		ui->show();
		if (minimized)
			ui->window().set_minimized(true);
	}
	slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
	ui->hide();
	Shell_NotifyIconW(NIM_DELETE, &g_tray);
	// The helpers close with this program (their job object does it), after letting go of their dongles
	VirtualPads::Shutdown(); // the virtual controllers unplugged first
	JSM::Dongle::StopAll();
	g_ui.reset();
	CloseHandle(single);
	return 0;
}
