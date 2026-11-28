#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <setupapi.h>

#include "DonglePlugin.h"
#include "DongleJoycon2.h"
#include "DongleJoycon.h"
#include "DongleDualSense.h"
#include "OnboardLink.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#pragma comment(lib, "setupapi")

namespace JSM::Dongle
{
namespace
{
// The dongles the helper runs, as its own table has them (main.c in JoyShockMapper-dongle)
struct Model
{
	const char *name;
	uint16_t vendor, product;
};
const Model MODELS[] = {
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
};

std::mutex g_pathMutex;
std::string g_exePath; // chosen by the user, or empty for the plug-in folder
constexpr size_t LOG_LINES = 40;
// Longer than the helper's own timeout, so its "timeout" answer is never taken for the next request's
constexpr auto REPLY_WAIT = std::chrono::milliseconds(3000);

std::wstring Wide(const std::string &text)
{
	int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0);
	std::wstring result(size, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.c_str(), int(text.size()), result.data(), size);
	return result;
}

std::string Narrow(const std::wstring &text)
{
	int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), nullptr, 0, nullptr, nullptr);
	std::string result(size, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.c_str(), int(text.size()), result.data(), size, nullptr, nullptr);
	return result;
}

std::filesystem::path MicroShockFolder()
{
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	return std::filesystem::path(path).parent_path();
}

std::filesystem::path ExePath()
{
	std::lock_guard guard(g_pathMutex);
	if (!g_exePath.empty())
		return std::filesystem::path(Wide(g_exePath));
	return MicroShockFolder() / L"plugins" / L"JoyShockMapper-dongle" / L"JoyShockMapper-dongle.exe";
}

bool Alive(HANDLE process)
{
	return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

std::string ToHex(const uint8_t *data, size_t size)
{
	static const char digits[] = "0123456789abcdef";
	std::string text(size * 2, '0');
	for (size_t i = 0; i < size; ++i)
	{
		text[i * 2] = digits[data[i] >> 4];
		text[i * 2 + 1] = digits[data[i] & 15];
	}
	return text;
}

size_t FromHex(const char *text, size_t length, uint8_t *out, size_t size)
{
	const auto nibble = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
	size_t n = 0;
	for (size_t i = 0; i + 1 < length && n < size; i += 2)
	{
		const int high = nibble(text[i]), low = nibble(text[i + 1]);
		if (high < 0 || low < 0)
			break;
		out[n++] = uint8_t(high << 4 | low);
	}
	return n;
}

// Agyro's private collection: usage page 0xFF00, usage 1, report ID 9
bool IsAgyroDescriptor(const std::string &hex)
{
	const size_t vendor = hex.find("0600ff0901");
	return vendor != std::string::npos && hex.find("8509", vendor) != std::string::npos && hex.find("8509", vendor) < vendor + 32;
}

// "E4:43:CF:8D:F7:3A" at the start of text
bool StartsWithAddress(const char *text, size_t length)
{
	if (length < 17)
		return false;
	for (size_t i = 0; i < 17; ++i)
		if (i % 3 == 2 ? text[i] != ':' : !isxdigit(uint8_t(text[i])))
			return false;
	return true;
}

// One helper, running one dongle
struct Helper : std::enable_shared_from_this<Helper>
{
	std::string id; // the dongle's USB instance ID
	std::mutex mutex;
	HANDLE job = nullptr, process = nullptr, input = nullptr;
	Status said;
	std::deque<std::string> log;
	// The last controller to connect: a helper that doesn't speak protocol 2 names none in its lines, and has only it
	std::string sole;
	// What each connected Classic controller became here. agyros is also read by Stop; the others only by the reader.
	std::mutex agyroMutex;
	std::map<std::string, int> agyros; // address -> Onboard device
	std::set<std::string> dualSenses, joycons;
	// Made or closed outside the lock (see ReadOutput): SDL and the Onboard link take their own
	std::vector<std::pair<std::string, uint16_t>> switch2Opened;
	std::vector<std::string> switch2Closed;
	std::vector<std::pair<std::string, std::string>> agyroOpened; // address, model
	std::vector<std::pair<std::string, bool>> dualSenseOpened;    // address, Edge
	std::vector<std::pair<std::string, uint16_t>> joyconOpened;   // address, product
	std::vector<std::string> classicClosed;
	// Settings requests: one at a time, each waiting for its answer from its controller
	std::mutex requestMutex, replyMutex;
	std::condition_variable replyReady;
	bool haveReply = false;
	std::string reply, requestFor;

	bool Command(const std::string &line)
	{
		std::lock_guard guard(mutex);
		if (!input)
			return false;
		const std::string text = line + "\n";
		DWORD written = 0;
		return WriteFile(input, text.data(), DWORD(text.size()), &written, nullptr) && written == text.size();
	}

	bool Request(const std::string &address, const std::string &line, std::string &answer)
	{
		std::lock_guard request(requestMutex);
		{
			std::lock_guard guard(replyMutex);
			haveReply = false;
			requestFor = address;
		}
		if (!Command(line))
			return false;
		std::unique_lock wait(replyMutex);
		if (!replyReady.wait_for(wait, REPLY_WAIT, [this] { return haveReply; }))
			return false;
		answer = reply;
		return true;
	}

	// address empty: whichever request is waiting (the helper went, or it named none)
	void Answered(const std::string &address, const std::string &value)
	{
		{
			std::lock_guard guard(replyMutex);
			if (!address.empty() && !requestFor.empty() && address != requestFor)
				return;
			reply = value;
			haveReply = true;
		}
		replyReady.notify_all();
	}

	void DetachAgyro(const std::string &address)
	{
		int device = 0;
		{
			std::lock_guard guard(agyroMutex);
			auto found = agyros.find(address);
			if (found == agyros.end())
				return;
			device = found->second;
			agyros.erase(found);
		}
		JSM::Onboard::DetachExternal(device);
	}

	void DetachAgyros()
	{
		std::map<std::string, int> all;
		{
			std::lock_guard guard(agyroMutex);
			all.swap(agyros);
		}
		for (auto &[address, device] : all)
			JSM::Onboard::DetachExternal(device);
	}

	// Sends a module's "out <id> <hex>" to its own controller
	std::function<bool(const std::string &)> SenderFor(const std::string &address)
	{
		std::weak_ptr<Helper> self = weak_from_this();
		return [self, address](const std::string &line)
		{
			auto helper = self.lock();
			if (!helper)
				return false;
			return helper->Command(line.rfind("out ", 0) == 0 ? "out " + address + " " + line.substr(4) : line);
		};
	}

	// How Agyro's Onboard link reaches it through this dongle
	JSM::Onboard::ExternalLink AgyroLink(const std::string &address, const std::string &model)
	{
		JSM::Onboard::ExternalLink link;
		// Its address tells it apart from any other Agyro, on Windows or on a dongle
		link.serial = "dongle " + address;
		link.connection = "Dongle";
		link.model = model;
		std::weak_ptr<Helper> self = weak_from_this();
		link.setFeature = [self, address](const uint8_t *report, size_t size)
		{
			auto helper = self.lock();
			std::string answer;
			return helper && size > 1 && helper->Request(address, "setf " + address + " " + std::to_string(report[0]) + " " + ToHex(report + 1, size - 1), answer) && answer == "0";
		};
		link.getFeature = [self, address](uint8_t *report, size_t size, unsigned)
		{
			auto helper = self.lock();
			std::string answer;
			if (!helper || size < 1 || !helper->Request(address, "getf " + address + " " + std::to_string(report[0]), answer) || answer.rfind("0 ", 0) != 0)
				return false;
			uint8_t data[256];
			const size_t got = FromHex(answer.c_str() + 2, answer.size() - 2, data, sizeof(data));
			if (got >= size && data[0] == report[0])
				std::copy_n(data, size, report);
			else if (got == size - 1) // the answer left the report ID out
				std::copy_n(data, size - 1, report + 1);
			else
				return false;
			return true;
		};
		return link;
	}

	// Feature reads through the helper, for a DualSense's calibration. Not from the reader: it answers them.
	JSM::Dongle::DualSense::GetFeature FeatureReader(const std::string &address)
	{
		std::weak_ptr<Helper> self = weak_from_this();
		return [self, address](uint8_t id, std::vector<uint8_t> &report)
		{
			auto helper = self.lock();
			std::string answer;
			if (!helper || !helper->Request(address, "getf " + address + " " + std::to_string(id), answer) || answer.rfind("0 ", 0) != 0)
				return false;
			report.resize(256);
			report.resize(FromHex(answer.c_str() + 2, answer.size() - 2, report.data(), report.size()));
			return !report.empty();
		};
	}

	// Splits "<address><separator><rest>" (protocol 2); a line without an address is the sole controller's
	std::pair<std::string, std::string> Named(const std::string &value, char separator)
	{
		if (StartsWithAddress(value.c_str(), value.size()) && (value.size() == 17 || value[17] == separator))
			return { value.substr(0, 17), value.size() > 18 ? value.substr(18) : std::string() };
		return { sole, value };
	}

	Status::Classic *ClassicAt(const std::string &address)
	{
		for (auto &c : said.classic)
			if (c.address == address)
				return &c;
		return nullptr;
	}

	// One line of its output. Called with mutex held.
	void Heard(std::string line)
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.empty())
			return;
		if (line[0] != '@')
		{
			log.push_back(line);
			while (log.size() > LOG_LINES)
				log.pop_front();
			return;
		}
		const size_t space = line.find(' ');
		const std::string key = line.substr(1, space == std::string::npos ? std::string::npos : space - 1);
		const std::string value = space == std::string::npos ? std::string() : line.substr(space + 1);
		if (key == "state")
		{
			said.state = value;
			said.scanning = value == "scanning";
			if (value == "scanning")
				said.nearby.clear();
		}
		else if (key == "text")
			said.text = value;
		else if (key == "error")
			said.error = value;
		else if (key == "address")
			said.address = value;
		else if (key == "dongle")
		{
			said.dongle = value.substr(0, value.find('|'));
			said.dongleId = value.find('|') == std::string::npos ? std::string() : value.substr(value.find('|') + 1);
		}
		else if (key == "firmware")
			said.firmware = value;
		else if (key == "chip")
			said.chip = value;
		else if (key == "le")
			said.leOff = value == "off";
		else if (key == "scan-done")
			said.scanning = false;
		else if (key == "found")
		{
			// address|kind|rssi|name
			Nearby found;
			std::stringstream parts(value);
			std::string rssi;
			std::getline(parts, found.address, '|');
			std::getline(parts, found.kind, '|');
			std::getline(parts, rssi, '|');
			std::getline(parts, found.name);
			found.rssi = atoi(rssi.c_str());
			for (auto &known : said.nearby)
				if (known.address == found.address)
				{
					if (found.name.empty())
						found.name = known.name;
					known = found;
					return;
				}
			said.nearby.push_back(found);
		}
		else if (key == "paired")
		{
			if (std::find(said.paired.begin(), said.paired.end(), value) == said.paired.end())
				said.paired.push_back(value);
		}
		else if (key == "forgot")
			said.paired.erase(std::remove(said.paired.begin(), said.paired.end(), value), said.paired.end());
		else if (key == "hid-open")
		{
			const std::string address = value.substr(0, value.find('|'));
			sole = address;
			if (!ClassicAt(address))
			{
				Status::Classic c;
				c.address = address;
				said.classic.push_back(c);
			}
			if (said.connecting == address)
				said.connecting.clear();
			said.error.clear();
			// Connected means paired: it's kept now
			if (std::find(said.paired.begin(), said.paired.end(), address) == said.paired.end())
				said.paired.push_back(address);
		}
		else if (key == "hid-failed")
		{
			const std::string address = value.substr(0, value.find('|'));
			const std::string why = value.find('|') == std::string::npos ? value : value.substr(value.find('|') + 1);
			if (said.connecting == address || why == "busy" || why == "full")
				said.connecting.clear();
			said.error = why == "busy" ? "Another controller is connected: disconnect it first." :
			             why == "full" ? "As many Classic controllers as the dongle takes are connected." :
			                             "Couldn't connect to " + address + ". Turn it on, or put it in pairing mode to pair it.";
		}
		else if (key == "hid-closed")
		{
			const std::string address = value.substr(0, value.find('|'));
			said.classic.erase(std::remove_if(said.classic.begin(), said.classic.end(), [&](const Status::Classic &c) { return c.address == address; }),
			  said.classic.end());
			classicClosed.push_back(address);
			if (sole == address)
				sole.clear();
		}
		else if (key == "descriptor")
		{
			const auto [address, hex] = Named(value, '|');
			Status::Classic *c = ClassicAt(address);
			if (c && c->kind.empty() && IsAgyroDescriptor(hex))
			{
				// The Q36 Pro running the same link (Akymro) has the same description; its name, from the scan, tells them apart
				c->kind = "Agyro";
				for (const auto &known : said.nearby)
					if (known.address == address && known.name.find("Akymro") != std::string::npos)
						c->kind = "Akymro";
				agyroOpened.emplace_back(address, c->kind);
			}
		}
		else if (key == "name")
		{
			// address|name, asked for on each connection
			const std::string address = value.substr(0, value.find('|'));
			const std::string name = value.find('|') == std::string::npos ? std::string() : value.substr(value.find('|') + 1);
			Status::Classic *c = ClassicAt(address);
			if (!c || !c->kind.empty())
				return;
			if (name.find("DualSense") != std::string::npos)
			{
				const bool edge = name.find("Edge") != std::string::npos;
				c->kind = edge ? "DualSense Edge" : "DualSense";
				dualSenseOpened.emplace_back(address, edge);
			}
			else if (const uint16_t product = JSM::Dongle::Joycon::ProductFromName(name))
			{
				c->kind = product == JSM::Dongle::Joycon::PID_JOYCON_L ? "Joy-Con (L)" : product == JSM::Dongle::Joycon::PID_JOYCON_R ? "Joy-Con (R)" : "Pro Controller";
				joyconOpened.emplace_back(address, product);
			}
		}
		else if (key == "setf" || key == "getf")
		{
			const auto [address, rest] = Named(value, '|');
			Answered(address == sole && !StartsWithAddress(value.c_str(), value.size()) ? std::string() : address, rest);
		}
		else if (key == "jc2-open")
		{
			// address|product|just paired
			const std::string address = value.substr(0, value.find('|'));
			const std::string rest = value.find('|') == std::string::npos ? std::string() : value.substr(value.find('|') + 1);
			const uint16_t product = uint16_t(strtoul(rest.c_str(), nullptr, 16));
			Status::Switch2 pad;
			pad.address = address;
			pad.name = product == 0x2067 ? "Joy-Con 2 (L)" : product == 0x2066 ? "Joy-Con 2 (R)" : product == 0x2069 ? "Pro Controller 2" : "Switch 2 controller";
			said.switch2.erase(std::remove_if(said.switch2.begin(), said.switch2.end(), [&](auto &p) { return p.address == address; }), said.switch2.end());
			said.switch2.push_back(pad);
			if (said.connecting == address)
				said.connecting.clear();
			said.error.clear();
			if (std::find(said.paired.begin(), said.paired.end(), address) == said.paired.end())
				said.paired.push_back(address);
			switch2Opened.emplace_back(address, product);
		}
		else if (key == "jc2-closed")
		{
			said.switch2.erase(std::remove_if(said.switch2.begin(), said.switch2.end(), [&](auto &p) { return p.address == value; }), said.switch2.end());
			switch2Closed.push_back(value);
		}
		else if (key == "jc2-failed")
		{
			const std::string address = value.substr(0, value.find('|'));
			const std::string why = value.find('|') == std::string::npos ? std::string() : value.substr(value.find('|') + 1);
			if (said.connecting == address)
				said.connecting.clear();
			said.error = why == "busy" ? "Another Switch 2 controller is connecting: try again in a moment." :
			             why == "full" ? "As many Switch 2 controllers as the dongle takes are connected." :
			                             "Couldn't connect to " + address + ": " + why + ".";
		}
		else if (key == "jc2-stats")
		{
			// address|reports|interval
			std::stringstream parts(value);
			std::string address, reports, interval;
			std::getline(parts, address, '|');
			std::getline(parts, reports, '|');
			std::getline(parts, interval, '|');
			for (auto &pad : said.switch2)
				if (pad.address == address)
				{
					pad.reports = atoi(reports.c_str());
					pad.interval = atoi(interval.c_str());
				}
		}
		else if (key == "stats")
		{
			// [address|]reports|in|out|mode|interval
			const auto [address, rest] = Named(value, '|');
			std::stringstream parts(rest);
			std::string field[5];
			for (auto &f : field)
				std::getline(parts, f, '|');
			if (Status::Classic *c = ClassicAt(address))
			{
				c->linkReports = atoi(field[0].c_str());
				c->linkIn = atoi(field[1].c_str());
				c->linkOut = atoi(field[2].c_str());
				c->linkMode = field[3];
				c->linkInterval = atoi(field[4].c_str());
			}
		}
	}

	// An input report for a Classic controller, to whatever it became here. Only from the reader.
	void ClassicInput(const std::string &address, const uint8_t *report, size_t size)
	{
		int device = 0;
		{
			std::lock_guard guard(agyroMutex);
			auto found = agyros.find(address);
			if (found != agyros.end())
				device = found->second;
		}
		if (device)
			JSM::Onboard::ExternalInput(device, report, size);
		else if (joycons.count(address))
			JSM::Dongle::Joycon::Input(address, report, size);
		else if (dualSenses.count(address))
			JSM::Dongle::DualSense::Input(address, report, size);
	}

	// Only from the reader, without mutex held
	void CloseClassic(const std::string &address)
	{
		DetachAgyro(address);
		if (dualSenses.erase(address))
			JSM::Dongle::DualSense::Close(address);
		if (joycons.erase(address))
			JSM::Dongle::Joycon::Close(address);
	}

	void ReadOutput(HANDLE output)
	{
		std::string pending;
		char buffer[4096];
		DWORD read = 0;
		uint8_t report[256];
		std::weak_ptr<Helper> self = weak_from_this();
		const std::function<bool(const std::string &)> send = [self](const std::string &line)
		{
			auto helper = self.lock();
			return helper && helper->Command(line);
		};
		while (ReadFile(output, buffer, sizeof(buffer), &read, nullptr) && read > 0)
		{
			pending.append(buffer, read);
			size_t start = 0, end;
			while ((end = pending.find('\n', start)) != std::string::npos)
			{
				const char *line = pending.c_str() + start;
				size_t length = end - start;
				if (length && line[length - 1] == '\r')
					--length;
				start = end + 1;
				// Input reports come hundreds of times a second: straight to the controller's own, no lock.
				// "@in <address> <hex>", or "@in <hex>" from a helper that names none.
				if (length > 4 && memcmp(line, "@in ", 4) == 0)
				{
					const char *hex = line + 4;
					std::string address;
					if (StartsWithAddress(hex, length - 4) && length > 22 && hex[17] == ' ')
					{
						address.assign(hex, 17);
						hex += 18;
					}
					else
					{
						std::lock_guard guard(mutex);
						address = sole;
					}
					const size_t got = FromHex(hex, length - (hex - line), report, sizeof(report));
					ClassicInput(address, report, got);
					continue;
				}
				// A Switch 2 controller's input: "@jc2-in <address> <hex>", straight to its virtual gamepad
				if (length > 8 && memcmp(line, "@jc2-in ", 8) == 0)
				{
					const char *space = static_cast<const char *>(memchr(line + 8, ' ', length - 8));
					if (space)
					{
						const size_t got = FromHex(space + 1, length - (space + 1 - line), report, sizeof(report));
						JSM::Dongle::Joycon2::Input(std::string(line + 8, space - (line + 8)), report, got);
					}
					continue;
				}
				if (length > 9 && memcmp(line, "@jc2-mem ", 9) == 0)
				{
					// address|flash address|hex
					const std::string text(line + 9, length - 9);
					const size_t bar = text.find('|'), bar2 = bar == std::string::npos ? bar : text.find('|', bar + 1);
					if (bar2 != std::string::npos)
					{
						const size_t got = FromHex(text.c_str() + bar2 + 1, text.size() - bar2 - 1, report, sizeof(report));
						JSM::Dongle::Joycon2::Memory(text.substr(0, bar), uint32_t(strtoul(text.c_str() + bar + 1, nullptr, 16)), report, got);
					}
					continue;
				}
				std::vector<std::pair<std::string, uint16_t>> opened, joyconsNow;
				std::vector<std::string> gone, closed;
				std::vector<std::pair<std::string, std::string>> agyrosNow;
				std::vector<std::pair<std::string, bool>> dualSensesNow;
				{
					std::lock_guard guard(mutex);
					Heard(std::string(line, length));
					opened.swap(switch2Opened);
					gone.swap(switch2Closed);
					agyrosNow.swap(agyroOpened);
					dualSensesNow.swap(dualSenseOpened);
					joyconsNow.swap(joyconOpened);
					closed.swap(classicClosed);
				}
				for (auto &a : gone)
					JSM::Dongle::Joycon2::Close(a);
				for (auto &[a, product] : opened)
					JSM::Dongle::Joycon2::Open(a, product, send, Label(id));
				for (auto &a : closed)
					CloseClassic(a);
				for (auto &[a, model] : agyrosNow)
				{
					DetachAgyro(a);
					if (const int device = JSM::Onboard::AttachExternal(AgyroLink(a, model)))
					{
						std::lock_guard guard(agyroMutex);
						agyros[a] = device;
					}
				}
				for (auto &[a, edge] : dualSensesNow)
				{
					CloseClassic(a);
					dualSenses.insert(a);
					JSM::Dongle::DualSense::Open(a, edge, SenderFor(a), FeatureReader(a), Label(id));
				}
				for (auto &[a, product] : joyconsNow)
				{
					CloseClassic(a);
					joycons.insert(a);
					JSM::Dongle::Joycon::Open(a, product, SenderFor(a), Label(id));
				}
			}
			pending.erase(0, start);
		}
		CloseHandle(output);
		// The helper is gone, and its controllers with it
		DetachAgyros();
		for (auto &a : std::set<std::string>(dualSenses))
			CloseClassic(a);
		for (auto &a : std::set<std::string>(joycons))
			CloseClassic(a);
		std::vector<std::string> pads;
		{
			std::lock_guard guard(mutex);
			for (auto &pad : said.switch2)
				pads.push_back(pad.address);
			said.switch2.clear();
			said.classic.clear();
			said.connecting.clear();
			sole.clear();
		}
		for (auto &a : pads)
			JSM::Dongle::Joycon2::Close(a);
		Answered(std::string(), "closed");
	}

	// Called with mutex held
	void Release()
	{
		if (input)
			CloseHandle(input);
		if (process)
			CloseHandle(process);
		if (job)
			CloseHandle(job); // kills whatever is left in it, and its pipes close with it
		input = process = job = nullptr;
	}

	std::string Start()
	{
		std::unique_lock guard(mutex);
		if (Alive(process))
			return std::string();
		Release();
		const auto exe = ExePath();
		std::error_code ignored;
		if (!std::filesystem::exists(exe, ignored))
			return "The dongle helper isn't there: " + Narrow(exe.wstring());

		// Its standard output comes here and its standard input takes our commands; it gets no console of its own
		SECURITY_ATTRIBUTES inherit{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
		HANDLE outRead = nullptr, outWrite = nullptr, inRead = nullptr, inWrite = nullptr;
		if (!CreatePipe(&outRead, &outWrite, &inherit, 0))
			return "Couldn't make a pipe for the dongle helper (error " + std::to_string(GetLastError()) + ")";
		if (!CreatePipe(&inRead, &inWrite, &inherit, 0))
		{
			CloseHandle(outRead);
			CloseHandle(outWrite);
			return "Couldn't make a pipe for the dongle helper (error " + std::to_string(GetLastError()) + ")";
		}
		SetHandleInformation(outRead, HANDLE_FLAG_INHERIT, 0);
		SetHandleInformation(inWrite, HANDLE_FLAG_INHERIT, 0);

		// In a job that closes it with MicroShock, so it never stays behind holding the dongle
		job = CreateJobObjectW(nullptr, nullptr);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
		limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

		STARTUPINFOW startup{ sizeof(STARTUPINFOW) };
		startup.dwFlags = STARTF_USESTDHANDLES;
		startup.hStdOutput = outWrite;
		startup.hStdError = outWrite;
		startup.hStdInput = inRead;
		PROCESS_INFORMATION info{};
		// This dongle only
		std::wstring command = L"\"" + exe.wstring() + L"\" --device \"" + Wide(id) + L"\"";
		const std::wstring folder = exe.parent_path().wstring();
		const BOOL started = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, folder.c_str(), &startup, &info);
		const DWORD error = GetLastError();
		CloseHandle(outWrite);
		CloseHandle(inRead);
		if (!started)
		{
			CloseHandle(outRead);
			CloseHandle(inWrite);
			Release();
			return "Couldn't start the dongle helper (error " + std::to_string(error) + ")";
		}
		AssignProcessToJobObject(job, info.hProcess);
		said = Status();
		log.clear();
		input = inWrite;
		ResumeThread(info.hThread);
		CloseHandle(info.hThread);
		process = info.hProcess;

		// The reader ends on its own when the helper's output closes; it holds the helper till then
		guard.unlock();
		std::thread([self = shared_from_this(), outRead] { self->ReadOutput(outRead); }).detach();
		// Several Classic controllers at once, every line naming its controller
		Command("protocol 2");
		return std::string();
	}

	void Stop()
	{
		DetachAgyros();
		Command("quit");
		HANDLE wait = nullptr;
		{
			std::lock_guard guard(mutex);
			if (process)
				DuplicateHandle(GetCurrentProcess(), process, GetCurrentProcess(), &wait, SYNCHRONIZE, FALSE, 0);
		}
		// It lets go of the controllers and powers the dongle down first, then exits
		if (wait)
		{
			WaitForSingleObject(wait, 4000);
			CloseHandle(wait);
		}
		std::lock_guard guard(mutex);
		if (job)
			TerminateJobObject(job, 0);
		Release();
		said.state.clear();
		said.scanning = false;
	}
};

std::mutex g_helpersMutex;
std::map<std::string, std::shared_ptr<Helper>> g_helpers;

std::shared_ptr<Helper> HelperFor(const std::string &id, bool make)
{
	std::lock_guard guard(g_helpersMutex);
	auto found = g_helpers.find(id);
	if (found != g_helpers.end())
		return found->second;
	if (!make || id.empty())
		return nullptr;
	auto helper = std::make_shared<Helper>();
	helper->id = id;
	g_helpers[id] = helper;
	return helper;
}
} // namespace

std::vector<BluetoothAdapter> ListAdapters()
{
	std::vector<BluetoothAdapter> list;
	HDEVINFO set = SetupDiGetClassDevsA(nullptr, "USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
	if (set == INVALID_HANDLE_VALUE)
		return list;
	SP_DEVINFO_DATA item{ sizeof(item) };
	for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &item); ++i)
	{
		char id[256];
		if (!SetupDiGetDeviceInstanceIdA(set, &item, id, sizeof(id), nullptr) || strstr(id, "&MI_"))
			continue;
		unsigned vendor = 0, product = 0;
		const char *vid = strstr(id, "VID_"), *pid = strstr(id, "PID_");
		if (!vid || !pid || sscanf_s(vid + 4, "%4x", &vendor) != 1 || sscanf_s(pid + 4, "%4x", &product) != 1)
			continue;
		const Model *model = nullptr;
		for (const Model &m : MODELS)
			if (m.vendor == vendor && m.product == product)
				model = &m;
		// A Bluetooth adapter by its USB class, kept among its compatible IDs on any driver, WinUSB included
		bool bluetooth = model != nullptr;
		char ids[2048] = {};
		if (!bluetooth && SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_COMPATIBLEIDS, nullptr, reinterpret_cast<BYTE *>(ids), sizeof(ids) - 2, nullptr))
			for (const char *c = ids; *c; c += strlen(c) + 1)
				if (_stricmp(c, "USB\\Class_E0&SubClass_01&Prot_01") == 0)
					bluetooth = true;
		if (!bluetooth)
			continue;
		char service[64] = {};
		SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_SERVICE, nullptr, reinterpret_cast<BYTE *>(service), sizeof(service), nullptr);
		BluetoothAdapter a;
		a.id = id;
		char name[256] = {};
		if (model)
			a.name = model->name;
		else
		{
			// What Windows calls it: its friendly name (the driver tool keeps it there, as WinUSB renames it)
			if (!SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_FRIENDLYNAME, nullptr, reinterpret_cast<BYTE *>(name), sizeof(name), nullptr) || !name[0])
				SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_DEVICEDESC, nullptr, reinterpret_cast<BYTE *>(name), sizeof(name), nullptr);
			a.name = name[0] ? name : "Bluetooth adapter";
		}
		char usb[16];
		snprintf(usb, sizeof(usb), "%04X:%04X", vendor, product);
		a.usbId = usb;
		a.winusb = _stricmp(service, "WinUSB") == 0;
		// The PC's own: not removable (CM_DEVCAP_REMOVABLE, 0x4, unset), or Intel's
		DWORD caps = 0;
		a.builtIn = vendor == 0x8087 ||
		  (SetupDiGetDeviceRegistryPropertyA(set, &item, SPDRP_CAPABILITIES, nullptr, reinterpret_cast<BYTE *>(&caps), sizeof(caps), nullptr) && !(caps & 0x4));
		list.push_back(a);
	}
	SetupDiDestroyDeviceInfoList(set);
	std::sort(list.begin(), list.end(), [](const BluetoothAdapter &a, const BluetoothAdapter &b) { return a.id < b.id; });
	return list;
}

std::vector<Adapter> ListDongles()
{
	std::vector<Adapter> list;
	for (auto &b : ListAdapters())
		if (b.winusb)
		{
			Adapter a;
			a.id = b.id;
			a.model = b.name;
			a.usbId = b.usbId;
			a.winusb = true;
			list.push_back(a);
		}
	return list;
}

namespace
{
// The driver tool next to the helper: runs it, waits (it asks Windows for administrator rights itself), and returns
// its "@error" lines, or nothing when it's done
std::string RunDriverTool(const std::wstring &action, const std::string &id)
{
	const auto tool = ExePath().parent_path() / L"JoyShockMapper-dongle-driver.exe";
	std::error_code ignored;
	if (!std::filesystem::exists(tool, ignored))
		return "The driver tool isn't there: " + Narrow(tool.wstring());
	SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
	HANDLE readEnd = nullptr, writeEnd = nullptr;
	if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0))
		return "Couldn't start the driver tool.";
	SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOW startup{ sizeof(startup) };
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = writeEnd;
	startup.hStdError = writeEnd;
	startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	PROCESS_INFORMATION info{};
	std::wstring command = L"\"" + tool.wstring() + L"\" " + action + L" --device \"" + Wide(id) + L"\"";
	const BOOL started = CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, tool.parent_path().c_str(), &startup, &info);
	CloseHandle(writeEnd);
	if (!started)
	{
		CloseHandle(readEnd);
		return "Couldn't start the driver tool (error " + std::to_string(GetLastError()) + ").";
	}
	std::string output;
	char buffer[512];
	DWORD got = 0;
	while (ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr) && got)
		output.append(buffer, got);
	CloseHandle(readEnd);
	WaitForSingleObject(info.hProcess, INFINITE);
	DWORD code = 3;
	GetExitCodeProcess(info.hProcess, &code);
	CloseHandle(info.hProcess);
	CloseHandle(info.hThread);
	std::string errors;
	std::stringstream lines(output);
	std::string line;
	while (std::getline(lines, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.rfind("@error ", 0) == 0)
			errors += (errors.empty() ? "" : "\n") + line.substr(7);
	}
	if (code != 0 && errors.empty())
		errors = "The driver tool stopped with code " + std::to_string(code) + ".";
	return errors;
}
} // namespace

std::string UseAsDongle(const std::string &id)
{
	return RunDriverTool(L"install", id);
}

std::string RemoveDongle(const std::string &id)
{
	// Its helper lets go of it first: Windows can't change the driver of a device that's open
	Stop(id);
	return RunDriverTool(L"restore", id);
}

std::string Label(const std::string &dongle)
{
	const auto list = ListDongles();
	for (size_t i = 0; i < list.size(); ++i)
		if (_stricmp(list[i].id.c_str(), dongle.c_str()) == 0)
			return "Dongle " + std::to_string(i + 1) + " (" + list[i].model + ")";
	return "Dongle";
}

void SetExePath(const std::string &path)
{
	std::lock_guard guard(g_pathMutex);
	g_exePath = path;
}

Status GetStatus(const std::string &dongle)
{
	Status status;
	if (auto helper = HelperFor(dongle, false))
	{
		std::lock_guard guard(helper->mutex);
		status = helper->said;
		if (helper->process && !Alive(helper->process))
			helper->Release();
		status.running = Alive(helper->process);
		status.log.assign(helper->log.begin(), helper->log.end());
	}
	const auto exe = ExePath();
	std::error_code ignored;
	status.found = std::filesystem::exists(exe, ignored);
	status.exePath = Narrow(exe.wstring());
	if (!status.running)
	{
		status.scanning = false;
		status.classic.clear();
		status.connecting.clear();
		status.switch2.clear();
	}
	return status;
}

std::string Start(const std::string &dongle)
{
	auto helper = HelperFor(dongle, true);
	return helper ? helper->Start() : "No such dongle.";
}

std::string StartAll()
{
	std::string errors;
	for (auto &a : ListDongles())
		if (a.winusb)
		{
			const std::string error = Start(a.id);
			if (!error.empty())
				errors += (errors.empty() ? "" : "\n") + error;
		}
	return errors;
}

void Stop(const std::string &dongle)
{
	if (auto helper = HelperFor(dongle, false))
		helper->Stop();
}

void StopAll()
{
	std::vector<std::shared_ptr<Helper>> all;
	{
		std::lock_guard guard(g_helpersMutex);
		for (auto &[id, helper] : g_helpers)
			all.push_back(helper);
	}
	for (auto &helper : all)
		helper->Stop();
}

bool AnyRunning()
{
	std::lock_guard guard(g_helpersMutex);
	for (auto &[id, helper] : g_helpers)
	{
		std::lock_guard inner(helper->mutex);
		if (Alive(helper->process))
			return true;
	}
	return false;
}

void Scan(const std::string &dongle)
{
	if (auto helper = HelperFor(dongle, false))
		helper->Command("scan");
}

void Connect(const std::string &dongle, const std::string &address)
{
	auto helper = HelperFor(dongle, false);
	if (!helper)
		return;
	{
		std::lock_guard guard(helper->mutex);
		helper->said.connecting = address;
		helper->said.error.clear();
	}
	helper->Command("connect " + address);
}

void Disconnect(const std::string &dongle, const std::string &address)
{
	if (auto helper = HelperFor(dongle, false))
		helper->Command("disconnect " + address);
}

void ConnectSwitch2(const std::string &dongle, const std::string &address)
{
	auto helper = HelperFor(dongle, false);
	if (!helper)
		return;
	{
		std::lock_guard guard(helper->mutex);
		helper->said.connecting = address;
		helper->said.error.clear();
	}
	helper->Command("jc2-connect " + address);
}

void Forget(const std::string &dongle, const std::string &address)
{
	if (auto helper = HelperFor(dongle, false))
		helper->Command("forget " + address);
}
} // namespace JSM::Dongle
