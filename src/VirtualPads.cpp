// The dongle's controllers as virtual USB controllers (see VirtualPads.h).
//
// The USB/IP server is MicroShock's own (its UsbipDevices.cpp, written from the USB/IP protocol description, the USB
// 2.0 and HID 1.11 specifications), copied here and changed to relay real controllers: reports queue instead of only
// the newest going out, so a Nintendo controller's answers to its commands aren't lost between two state reports.
// usbip-win2 is driven only through its own usbip.exe, in a process of its own.
//
// The hand-offs DonglePlugin.cpp makes (JSM::Dongle::DualSense and JSM::Dongle::Joycon) are what feeds them.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>

#include "VirtualPads.h"
#include "DongleDualSense.h"
#include "DongleJoycon.h"
#include "DongleJoycon2.h"

#include <algorithm>
#include <cctype>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace
{
// ---------------------------------------------------------------------------
// USB/IP
// ---------------------------------------------------------------------------
constexpr uint16_t USBIP_VERSION = 0x0111;
constexpr uint16_t OP_REQ_DEVLIST = 0x8005, OP_REP_DEVLIST = 0x0005;
constexpr uint16_t OP_REQ_IMPORT = 0x8003, OP_REP_IMPORT = 0x0003;
constexpr uint32_t CMD_SUBMIT = 1, CMD_UNLINK = 2, RET_SUBMIT = 3, RET_UNLINK = 4;
constexpr uint32_t DIR_OUT = 0, DIR_IN = 1;
constexpr int32_t STATUS_STALL = -32;     // -EPIPE
constexpr int32_t STATUS_UNLINKED = -104; // -ECONNRESET
constexpr uint32_t SPEED_FULL = 2;
constexpr uint16_t FIRST_PORT = 3264; // MicroShock's own server starts at 3244, usbip's at 3240, VIIPER's at 3241
constexpr int PORT_TRIES = 16;
constexpr size_t HEADER_SIZE = 48;
constexpr size_t DEVICE_INFO_SIZE = 312;
constexpr size_t QUEUE_MAX = 32; // reports waiting for Windows to ask; past that the oldest state report goes

void Put16(uint8_t *p, uint16_t v)
{
	p[0] = uint8_t(v >> 8);
	p[1] = uint8_t(v);
}
void Put32(uint8_t *p, uint32_t v)
{
	p[0] = uint8_t(v >> 24);
	p[1] = uint8_t(v >> 16);
	p[2] = uint8_t(v >> 8);
	p[3] = uint8_t(v);
}
uint16_t Get16(const uint8_t *p)
{
	return uint16_t((p[0] << 8) | p[1]);
}
uint32_t Get32(const uint8_t *p)
{
	return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint16_t Le16(const uint8_t *p)
{
	return uint16_t(p[0] | (p[1] << 8));
}
void PutLe16(uint8_t *p, uint16_t v)
{
	p[0] = uint8_t(v);
	p[1] = uint8_t(v >> 8);
}

bool RecvAll(SOCKET s, void *data, size_t size)
{
	auto *p = static_cast<char *>(data);
	while (size > 0)
	{
		const int got = recv(s, p, int(std::min<size_t>(size, 1 << 20)), 0);
		if (got <= 0)
			return false;
		p += got;
		size -= size_t(got);
	}
	return true;
}

bool SendAll(SOCKET s, const void *data, size_t size)
{
	auto *p = static_cast<const char *>(data);
	while (size > 0)
	{
		const int sent = send(s, p, int(std::min<size_t>(size, 1 << 20)), 0);
		if (sent <= 0)
			return false;
		p += sent;
		size -= size_t(sent);
	}
	return true;
}

std::vector<uint8_t> StringDescriptor(const std::string &text)
{
	std::vector<uint8_t> d{ uint8_t(2 + text.size() * 2), 3 };
	for (char c : text)
		d.push_back(uint8_t(c)), d.push_back(0);
	return d;
}

std::string Hex(const uint8_t *data, size_t size)
{
	static const char digits[] = "0123456789abcdef";
	std::string text;
	text.reserve(size * 2);
	for (size_t i = 0; i < size; ++i)
	{
		text += digits[data[i] >> 4];
		text += digits[data[i] & 15];
	}
	return text;
}

struct Setup
{
	uint8_t type = 0, request = 0;
	uint16_t value = 0, index = 0, length = 0;
};

// ---------------------------------------------------------------------------
// usbip.exe
// ---------------------------------------------------------------------------
std::wstring ToolPath()
{
	wchar_t folder[MAX_PATH] = {};
	if (GetEnvironmentVariableW(L"ProgramW6432", folder, MAX_PATH) || GetEnvironmentVariableW(L"ProgramFiles", folder, MAX_PATH))
	{
		const std::wstring path = std::wstring(folder) + L"\\USBip\\usbip.exe";
		if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
			return path;
	}
	wchar_t found[MAX_PATH] = {};
	if (SearchPathW(nullptr, L"usbip.exe", nullptr, MAX_PATH, found, nullptr))
		return found;
	return {};
}

// Runs usbip.exe with these arguments: its exit code (-1 when it couldn't run) and what it printed
int RunTool(const std::wstring &args, std::string &output, DWORD timeoutMs = 20000)
{
	output.clear();
	const std::wstring tool = ToolPath();
	if (tool.empty())
		return -1;
	SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
	HANDLE readEnd = nullptr, writeEnd = nullptr;
	if (!CreatePipe(&readEnd, &writeEnd, &sa, 0))
		return -1;
	SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOW startup{ sizeof(startup) };
	startup.dwFlags = STARTF_USESTDHANDLES;
	startup.hStdOutput = writeEnd;
	startup.hStdError = writeEnd;
	std::wstring command = L"\"" + tool + L"\" " + args;
	PROCESS_INFORMATION process{};
	const BOOL started = CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
	CloseHandle(writeEnd);
	if (!started)
	{
		CloseHandle(readEnd);
		return -1;
	}
	std::thread reader([&]
	  {
		  char buffer[512];
		  DWORD got = 0;
		  while (ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr) && got > 0)
			  output.append(buffer, got);
	  });
	DWORD code = DWORD(-1);
	if (WaitForSingleObject(process.hProcess, timeoutMs) == WAIT_OBJECT_0)
		GetExitCodeProcess(process.hProcess, &code);
	else
		TerminateProcess(process.hProcess, 1);
	reader.join();
	CloseHandle(readEnd);
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	while (!output.empty() && (output.back() == '\n' || output.back() == '\r' || output.back() == ' '))
		output.pop_back();
	return int(code);
}

// ---------------------------------------------------------------------------
// One exported HID device and its connection
// ---------------------------------------------------------------------------
class UsbDevice;

struct Server
{
	std::mutex lock;
	SOCKET listener = INVALID_SOCKET;
	uint16_t port = 0;
	std::map<std::string, UsbDevice *> devices; // by bus ID
	uint32_t next = 0;

	static Server &get()
	{
		static Server *server = new Server; // never torn down: devices may outlive static destruction order
		return *server;
	}

	std::string start();
	void acceptLoop();
	void serve(SOCKET s);
};

class UsbDevice
{
public:
	explicit UsbDevice(uint32_t number)
	  : _devnum(number)
	  , _busid("1-" + std::to_string(number))
	{
	}
	virtual ~UsbDevice() = default;

	const std::string &busid() const
	{
		return _busid;
	}
	bool connected() const
	{
		return _connected;
	}
	std::atomic<int> hubPort = 0; // where usbip-win2 plugged it in, for detaching

	// The 312 bytes OP_REP_IMPORT and OP_REP_DEVLIST describe a device with
	void describe(uint8_t *d) const
	{
		std::memset(d, 0, DEVICE_INFO_SIZE);
		const std::string path = "/microshock-dongle/usbip/" + _busid;
		std::memcpy(d, path.data(), std::min<size_t>(path.size(), 255));
		std::memcpy(d + 256, _busid.data(), std::min<size_t>(_busid.size(), 31));
		Put32(d + 288, 1);
		Put32(d + 292, _devnum);
		Put32(d + 296, SPEED_FULL);
		Put16(d + 300, Le16(&_deviceDescriptor[8]));
		Put16(d + 302, Le16(&_deviceDescriptor[10]));
		Put16(d + 304, Le16(&_deviceDescriptor[12]));
		d[306] = _deviceDescriptor[4];
		d[307] = _deviceDescriptor[5];
		d[308] = _deviceDescriptor[6];
		d[309] = 1;
		d[310] = 1;
		d[311] = _configDescriptor[4];
	}

	std::vector<std::array<uint8_t, 4>> interfaces() const
	{
		std::vector<std::array<uint8_t, 4>> list;
		for (size_t i = 0; i + 1 < _configDescriptor.size() && _configDescriptor[i] > 0; i += _configDescriptor[i])
			if (_configDescriptor[i + 1] == 4 && i + 8 < _configDescriptor.size())
				list.push_back({ _configDescriptor[i + 5], _configDescriptor[i + 6], _configDescriptor[i + 7], 0 });
		return list;
	}

	// usbip-win2 imported it: the connection is the device's from now on
	void adopt(SOCKET s)
	{
		std::thread old;
		{
			std::lock_guard guard(_lock);
			if (_stopping)
			{
				closesocket(s);
				return;
			}
			if (_socket != INVALID_SOCKET)
				closesocket(_socket);
			_socket = s;
			_pending.clear();
			_connected = true;
			old = std::move(_thread);
		}
		if (old.joinable())
			old.join();
		std::lock_guard guard(_lock);
		if (_socket == s)
			_thread = std::thread([this, s] { receive(s); });
	}

	// Unplugs it and ends its thread. Called by the final class's destructor.
	void stop()
	{
		{
			Server &server = Server::get();
			std::lock_guard guard(server.lock);
			server.devices.erase(_busid);
		}
		{
			std::lock_guard guard(_lock);
			if (_stopping)
				return;
			_stopping = true;
		}
		if (hubPort > 0)
		{
			std::string output;
			RunTool(L"detach --port " + std::to_wstring(hubPort.load()), output, 5000);
		}
		std::thread thread;
		{
			std::lock_guard guard(_lock);
			if (_socket != INVALID_SOCKET)
			{
				shutdown(_socket, SD_BOTH);
				closesocket(_socket);
				_socket = INVALID_SOCKET;
			}
			thread = std::move(_thread);
		}
		if (thread.joinable())
			thread.join();
		_connected = false;
	}

	// What the real controller sent (its Bluetooth report, ID first where it has one), and a Switch 2 controller's flash
	virtual void input(const uint8_t *report, size_t size) = 0;
	virtual void memory(uint32_t, const uint8_t *, size_t)
	{
	}

	// An input report (report ID first): out on the report endpoint now if Windows waits for one, else queued
	void publish(const uint8_t *report, size_t size)
	{
		publishOn(_reportEndpoint, report, size);
	}

	// Data for an IN endpoint: to the transfer waiting on it, else queued for the next
	void publishOn(uint32_t endpoint, const uint8_t *data, size_t size)
	{
		std::lock_guard guard(_lock);
		std::vector<uint8_t> packet(data, data + size);
		if (endpoint == _reportEndpoint)
			_last = packet;
		for (auto it = _pending.begin(); it != _pending.end(); ++it)
			if (it->endpoint == endpoint)
			{
				const Pending urb = *it;
				_pending.erase(it);
				sendReportLocked(urb, packet);
				return;
			}
		auto &queue = _queues[endpoint];
		if (queue.size() >= QUEUE_MAX)
			queue.pop_front();
		queue.push_back(std::move(packet));
	}

protected:
	// GET_REPORT for a feature report: its bytes, report ID first. SET_REPORT: an output or feature report.
	virtual std::vector<uint8_t> getFeature(uint8_t id, uint16_t length)
	{
		std::vector<uint8_t> f(std::max<uint16_t>(length, 1), 0);
		f[0] = id;
		return f;
	}
	// Data the host sent: an output report (endpoint 0 when it came as SET_REPORT), or to a bulk endpoint
	virtual void output(uint32_t endpoint, const std::vector<uint8_t> &data) = 0;
	// Vendor requests on endpoint 0 (Microsoft's OS descriptors): false stalls them
	virtual bool vendorRequest(const Setup &setup, std::vector<uint8_t> &reply)
	{
		return false;
	}

	std::vector<uint8_t> _deviceDescriptor, _configDescriptor, _reportDescriptor, _hidDescriptor;
	std::vector<std::string> _strings;
	uint32_t _reportEndpoint = 1;
	uint8_t _msVendorCode = 0; // when set: string descriptor 0xEE says Microsoft's OS descriptors are asked with it

	// One HID interface, an interrupt IN endpoint and an interrupt OUT one
	void describeHid(uint16_t vendor, uint16_t product, uint16_t release, uint8_t in, uint8_t out, uint8_t interval)
	{
		const uint16_t reportSize = uint16_t(_reportDescriptor.size());
		_deviceDescriptor = { 18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64, uint8_t(vendor), uint8_t(vendor >> 8), uint8_t(product), uint8_t(product >> 8),
			uint8_t(release), uint8_t(release >> 8), 1, 2, uint8_t(_strings.size() >= 3 ? 3 : 0), 1 };
		_hidDescriptor = { 9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, uint8_t(reportSize), uint8_t(reportSize >> 8) };
		_configDescriptor = { 9, 2, 41, 0, 1, 1, 0, 0xA0, 250, 9, 4, 0, 0, 2, 0x03, 0x00, 0x00, 0 };
		_configDescriptor.insert(_configDescriptor.end(), _hidDescriptor.begin(), _hidDescriptor.end());
		_configDescriptor.insert(_configDescriptor.end(), { 7, 5, uint8_t(0x80 | in), 0x03, 64, 0, interval, 7, 5, out, 0x03, 64, 0, interval });
		_reportEndpoint = in;
	}

private:
	struct Pending
	{
		uint32_t seqnum, endpoint, length, packets;
	};

	bool sendLocked(const uint8_t *data, size_t size)
	{
		return _socket != INVALID_SOCKET && SendAll(_socket, data, size);
	}

	bool sendRetLocked(uint32_t seqnum, int32_t status, uint32_t actual, uint32_t packets, const uint8_t *data = nullptr)
	{
		std::vector<uint8_t> packet(HEADER_SIZE + (data ? actual : 0));
		Put32(&packet[0], RET_SUBMIT);
		Put32(&packet[4], seqnum);
		Put32(&packet[20], uint32_t(status));
		Put32(&packet[24], actual);
		Put32(&packet[32], packets);
		if (data && actual)
			std::memcpy(&packet[HEADER_SIZE], data, actual);
		return sendLocked(packet.data(), packet.size());
	}

	void sendReportLocked(const Pending &urb, const std::vector<uint8_t> &report)
	{
		const uint32_t size = std::min<uint32_t>(urb.length, uint32_t(report.size()));
		sendRetLocked(urb.seqnum, 0, size, urb.packets, report.data());
	}

	bool standardRequest(const Setup &setup, std::vector<uint8_t> &reply, bool &handled)
	{
		handled = true;
		const uint8_t type = uint8_t(setup.value >> 8), index = uint8_t(setup.value);
		switch ((setup.type << 8) | setup.request)
		{
		case 0x8006: // GET_DESCRIPTOR, device
			if (type == 1)
				reply = _deviceDescriptor;
			else if (type == 2)
				reply = _configDescriptor;
			else if (type == 3 && index == 0)
				reply = { 4, 3, 0x09, 0x04 };
			else if (type == 3 && index == 0xEE && _msVendorCode)
			{
				reply = StringDescriptor("MSFT100");
				reply.push_back(_msVendorCode);
				reply.push_back(0);
				reply[0] = uint8_t(reply.size());
			}
			else if (type == 3 && index <= _strings.size())
				reply = StringDescriptor(_strings[index - 1]);
			else
				return false;
			return true;
		case 0x8106: // GET_DESCRIPTOR, interface
			if (type == 0x22)
				reply = _reportDescriptor;
			else if (type == 0x21)
				reply = _hidDescriptor;
			else
				return false;
			return true;
		case 0x8000: // GET_STATUS
		case 0x8100:
		case 0x8200:
			reply = { 0, 0 };
			return true;
		case 0x8008: // GET_CONFIGURATION
			reply = { 1 };
			return true;
		case 0x810A: // GET_INTERFACE
			reply = { 0 };
			return true;
		case 0x0009: // SET_CONFIGURATION
		case 0x010B: // SET_INTERFACE
		case 0x0001: // CLEAR_FEATURE
		case 0x0101:
		case 0x0201:
		case 0x0003: // SET_FEATURE
		case 0x0103:
		case 0x0203:
			return true;
		}
		handled = false;
		return false;
	}

	bool classRequest(const Setup &setup, const std::vector<uint8_t> &out, std::vector<uint8_t> &reply)
	{
		if ((setup.type & 0x60) == 0x40)
			return vendorRequest(setup, reply);
		const uint8_t reportType = uint8_t(setup.value >> 8), reportId = uint8_t(setup.value);
		switch ((setup.type << 8) | setup.request)
		{
		case 0xA101: // GET_REPORT
			if (reportType == 3)
				reply = getFeature(reportId, setup.length);
			else
			{
				std::lock_guard guard(_lock);
				reply = _last;
			}
			return true;
		case 0x2109: // SET_REPORT
			if (reportType == 2 && !out.empty())
				output(0, out);
			return true; // features written to it are taken and dropped: the real controller keeps its own
		case 0x210A: // SET_IDLE
		case 0x210B: // SET_PROTOCOL
			return true;
		case 0xA102: // GET_IDLE
			reply = { 0 };
			return true;
		case 0xA103: // GET_PROTOCOL
			reply = { 1 };
			return true;
		}
		return false;
	}

	void receive(SOCKET s)
	{
		uint8_t header[HEADER_SIZE];
		while (RecvAll(s, header, sizeof(header)))
		{
			const uint32_t command = Get32(header), seqnum = Get32(header + 4), direction = Get32(header + 12), endpoint = Get32(header + 16);
			if (command == CMD_SUBMIT)
			{
				const uint32_t length = Get32(header + 24), packets = Get32(header + 32);
				std::vector<uint8_t> out;
				if (direction == DIR_OUT && length > 0)
				{
					if (length > (1u << 20))
						break;
					out.resize(length);
					if (!RecvAll(s, out.data(), length))
						break;
				}
				if (packets != 0 && packets != 0xFFFFFFFF)
				{
					std::vector<uint8_t> skip(size_t(packets) * 16);
					if (!RecvAll(s, skip.data(), skip.size()))
						break;
					std::lock_guard guard(_lock);
					sendRetLocked(seqnum, STATUS_STALL, 0, packets);
					continue;
				}
				if (endpoint == 0)
				{
					Setup setup{ header[40], header[41], Le16(header + 42), Le16(header + 44), Le16(header + 46) };
					std::vector<uint8_t> reply;
					bool handled = false;
					bool ok = standardRequest(setup, reply, handled);
					if (!handled)
						ok = classRequest(setup, out, reply);
					std::lock_guard guard(_lock);
					if (!ok)
						sendRetLocked(seqnum, STATUS_STALL, 0, packets);
					else if (direction == DIR_IN)
					{
						const uint32_t size = std::min<uint32_t>({ uint32_t(reply.size()), length, setup.length });
						sendRetLocked(seqnum, 0, size, packets, reply.data());
					}
					else
						sendRetLocked(seqnum, 0, uint32_t(out.size()), packets);
				}
				else if (direction == DIR_IN)
				{
					std::lock_guard guard(_lock);
					const Pending urb{ seqnum, endpoint, length, packets };
					auto queue = _queues.find(endpoint);
					if (queue != _queues.end() && !queue->second.empty())
					{
						const auto report = std::move(queue->second.front());
						queue->second.pop_front();
						sendReportLocked(urb, report);
					}
					else
						_pending.push_back(urb);
				}
				else
				{
					// Answered first: the relay may wait on the helper
					{
						std::lock_guard guard(_lock);
						sendRetLocked(seqnum, 0, uint32_t(out.size()), packets);
					}
					if (!out.empty())
						output(endpoint, out);
				}
			}
			else if (command == CMD_UNLINK)
			{
				const uint32_t victim = Get32(header + 20);
				std::lock_guard guard(_lock);
				int32_t status = 0;
				for (auto it = _pending.begin(); it != _pending.end(); ++it)
					if (it->seqnum == victim)
					{
						_pending.erase(it);
						status = STATUS_UNLINKED;
						break;
					}
				uint8_t reply[HEADER_SIZE] = {};
				Put32(reply, RET_UNLINK);
				Put32(reply + 4, seqnum);
				Put32(reply + 20, uint32_t(status));
				sendLocked(reply, sizeof(reply));
			}
			else
				break;
		}
		std::lock_guard guard(_lock);
		if (_socket == s)
		{
			closesocket(_socket);
			_socket = INVALID_SOCKET;
		}
		_pending.clear();
		_connected = false;
	}

	uint32_t _devnum;
	std::string _busid;
	std::mutex _lock;
	SOCKET _socket = INVALID_SOCKET;
	std::thread _thread;
	std::atomic<bool> _connected = false;
	bool _stopping = false;
	std::deque<Pending> _pending;
	std::map<uint32_t, std::deque<std::vector<uint8_t>>> _queues; // by IN endpoint
	std::vector<uint8_t> _last;
};

std::string Server::start()
{
	std::lock_guard guard(lock);
	if (listener != INVALID_SOCKET)
		return {};
	static bool winsock = false;
	if (!winsock)
	{
		WSADATA data;
		if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
			return "Couldn't start Winsock for the virtual controllers";
		winsock = true;
	}
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return "Couldn't open a socket for the virtual controllers";
	BOOL exclusive = TRUE;
	setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive), sizeof(exclusive));
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // this PC only
	for (int i = 0; i < PORT_TRIES; ++i)
	{
		address.sin_port = htons(uint16_t(FIRST_PORT + i));
		if (bind(s, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
		{
			port = uint16_t(FIRST_PORT + i);
			break;
		}
	}
	if (port == 0 || listen(s, 8) != 0)
	{
		closesocket(s);
		port = 0;
		return "Couldn't listen on 127.0.0.1 for the virtual controllers";
	}
	listener = s;
	next = (GetCurrentProcessId() % 500) * 100;
	std::thread([this] { acceptLoop(); }).detach();
	return {};
}

void Server::acceptLoop()
{
	for (;;)
	{
		SOCKET s = accept(listener, nullptr, nullptr);
		if (s == INVALID_SOCKET)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
			continue;
		}
		serve(s);
	}
}

void Server::serve(SOCKET s)
{
	BOOL noDelay = TRUE;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&noDelay), sizeof(noDelay));
	DWORD timeout = 5000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
	uint8_t header[8];
	if (!RecvAll(s, header, sizeof(header)))
	{
		closesocket(s);
		return;
	}
	const uint16_t code = Get16(header + 2);
	if (code == OP_REQ_DEVLIST)
	{
		std::vector<uint8_t> reply(12, 0);
		Put16(&reply[0], USBIP_VERSION);
		Put16(&reply[2], OP_REP_DEVLIST);
		{
			std::lock_guard guard(lock);
			Put32(&reply[8], uint32_t(devices.size()));
			for (auto &[busid, device] : devices)
			{
				const size_t at = reply.size();
				reply.resize(at + DEVICE_INFO_SIZE);
				device->describe(&reply[at]);
				for (auto &itf : device->interfaces())
					reply.insert(reply.end(), itf.begin(), itf.end());
			}
		}
		SendAll(s, reply.data(), reply.size());
		closesocket(s);
		return;
	}
	if (code != OP_REQ_IMPORT)
	{
		closesocket(s);
		return;
	}
	char busid[32] = {};
	if (!RecvAll(s, busid, sizeof(busid)))
	{
		closesocket(s);
		return;
	}
	const std::string wanted(busid, strnlen(busid, sizeof(busid)));
	std::lock_guard guard(lock);
	auto it = devices.find(wanted);
	uint8_t reply[8 + DEVICE_INFO_SIZE] = {};
	Put16(reply, USBIP_VERSION);
	Put16(reply + 2, OP_REP_IMPORT);
	if (it == devices.end())
	{
		Put32(reply + 4, 1);
		SendAll(s, reply, 8);
		closesocket(s);
		return;
	}
	it->second->describe(reply + 8);
	if (!SendAll(s, reply, sizeof(reply)))
	{
		closesocket(s);
		return;
	}
	timeout = 0;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout), sizeof(timeout));
	it->second->adopt(s);
}

// Registers a device and has usbip-win2 plug it in. Blocks while usbip.exe runs.
bool Attach(UsbDevice &device, std::string &error)
{
	Server &server = Server::get();
	uint16_t port;
	{
		std::lock_guard guard(server.lock);
		server.devices[device.busid()] = &device;
		port = server.port;
	}
	const std::wstring busid(device.busid().begin(), device.busid().end());
	const std::wstring args = L"--tcp-port " + std::to_wstring(port) + L" attach --remote 127.0.0.1 --bus-id " + busid + L" --once --terse";
	std::string output;
	int code = RunTool(args + L" --receive-mode low-latency", output);
	if (code != 0)
		code = RunTool(args, output);
	if (code != 0)
	{
		error = std::string("usbip-win2 couldn't plug it in") + (code == -1 ? " (usbip.exe didn't run)" : "") + (output.empty() ? std::string() : ": " + output);
		return false;
	}
	const auto digits = output.find_last_not_of("0123456789");
	device.hubPort = std::atoi(output.substr(digits == std::string::npos ? 0 : digits + 1).c_str());
	for (int i = 0; i < 100 && !device.connected(); ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	return true;
}

uint32_t NextNumber()
{
	Server &server = Server::get();
	std::lock_guard guard(server.lock);
	return ++server.next;
}

// ---------------------------------------------------------------------------
// DualSense and DualSense Edge
// ---------------------------------------------------------------------------
constexpr size_t BT_REPORT_SIZE = 78; // report 0x31 both ways, report ID and CRC included

uint32_t Crc32(uint32_t crc, const uint8_t *data, size_t size)
{
	crc = ~crc;
	for (size_t i = 0; i < size; ++i)
	{
		crc ^= data[i];
		for (int b = 0; b < 8; ++b)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
	}
	return ~crc;
}

uint32_t ReportCrc(uint8_t header, const uint8_t *report, size_t size)
{
	return Crc32(Crc32(0, &header, 1), report, size);
}

// The DualSense's USB report descriptor, as MicroShock's virtual Edge has it
std::vector<uint8_t> SonyReportDescriptor()
{
	std::vector<uint8_t> d = {
		0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01,
		0x09, 0x30, 0x09, 0x31, 0x09, 0x32, 0x09, 0x35, 0x09, 0x33, 0x09, 0x34,
		0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x06, 0x81, 0x02,
		0x06, 0x00, 0xFF, 0x09, 0x20, 0x95, 0x01, 0x81, 0x02,
		0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,
		0x75, 0x04, 0x95, 0x01, 0x81, 0x42, 0x65, 0x00, 0x35, 0x00, 0x45, 0x00,
		0x05, 0x09, 0x19, 0x01, 0x29, 0x14, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x14, 0x81, 0x02,
		0x06, 0x00, 0xFF, 0x09, 0x21, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x35, 0x81, 0x02,
		0x85, 0x02, 0x09, 0x22, 0x95, 0x2F, 0x91, 0x02,
	};
	const std::pair<uint8_t, uint8_t> features[] = { { 0x05, 41 }, { 0x08, 48 }, { 0x09, 20 }, { 0x0A, 27 }, { 0x20, 64 }, { 0x21, 4 },
		{ 0x22, 64 }, { 0x80, 64 }, { 0x81, 64 }, { 0x82, 10 }, { 0x83, 64 }, { 0x84, 64 }, { 0x85, 64 }, { 0xA0, 64 }, { 0xE0, 64 },
		{ 0xF0, 64 }, { 0xF1, 64 }, { 0xF2, 16 } };
	uint8_t usage = 0x23;
	for (auto [id, size] : features)
		d.insert(d.end(), { 0x85, id, 0x09, usage++, 0x95, uint8_t(size - 1), 0xB1, 0x02 });
	d.push_back(0xC0);
	return d;
}

class SonyDevice final : public UsbDevice
{
public:
	SonyDevice(bool edge, JSM::Dongle::DualSense::Send send, JSM::Dongle::DualSense::GetFeature getFeature, std::map<uint8_t, std::vector<uint8_t>> features)
	  : UsbDevice(NextNumber())
	  , _send(std::move(send))
	  , _readFeature(std::move(getFeature))
	  , _features(std::move(features))
	{
		_reportDescriptor = SonyReportDescriptor();
		_strings = { "Sony Interactive Entertainment", edge ? "DualSense Edge Wireless Controller" : "DualSense Wireless Controller" };
		describeHid(0x054C, edge ? 0x0DF2 : 0x0CE6, 0x0100, 4, 3, 1);
	}
	~SonyDevice() override
	{
		stop();
	}

	// A Bluetooth input report from the real one, as its USB report 0x01
	void input(const uint8_t *d, size_t size) override
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x01;
		if (d[0] == 0x31 && size >= BT_REPORT_SIZE)
			std::memcpy(&r[1], d + 2, 63); // the same state, two bytes in
		else if (d[0] == 0x01 && size >= 10)
		{
			// The short report it starts with: sticks, buttons and hat, triggers
			std::memcpy(&r[1], d + 1, 4);
			r[5] = d[8], r[6] = d[9];
			std::memcpy(&r[8], d + 5, 3);
		}
		else
			return;
		publish(r.data(), r.size());
	}

protected:
	std::vector<uint8_t> getFeature(uint8_t id, uint16_t length) override
	{
		std::vector<uint8_t> f;
		{
			std::lock_guard guard(_featureLock);
			if (auto found = _features.find(id); found != _features.end())
				f = found->second;
		}
		if (f.empty() && _readFeature && _readFeature(id, f) && !f.empty() && f[0] == id)
		{
			// Those that don't change, kept: Steam reads them again and again
			if (id == 0x05 || id == 0x09 || id == 0x20)
			{
				std::lock_guard guard(_featureLock);
				_features[id] = f;
			}
		}
		if (f.empty() || f[0] != id)
		{
			f.assign(64, 0);
			f[0] = id;
			if (id == 0x05)
			{
				const int16_t values[] = { 0, 0, 0, 16384, -16384, 16384, -16384, 16384, -16384, 1000, 1000, 8192, -8192, 8192, -8192, 8192, -8192 };
				for (size_t i = 0; i < std::size(values); ++i)
					PutLe16(&f[1 + i * 2], uint16_t(values[i]));
			}
		}
		// Bluetooth's end with a CRC: past the USB report's own bytes, cut off here
		f.resize(length > 0 ? length : f.size(), 0);
		return f;
	}

	// Output report 0x02 (USB): the same effects in Bluetooth's report 0x31, with its CRC
	void output(uint32_t, const std::vector<uint8_t> &data) override
	{
		if (data.size() < 2 || data[0] != 0x02 || !_send)
			return;
		std::array<uint8_t, BT_REPORT_SIZE> bt{};
		bt[0] = 0x31;
		bt[1] = 0x00; // tag and sequence
		bt[2] = 0x10;
		std::memcpy(&bt[3], &data[1], std::min<size_t>(data.size() - 1, 47));
		const uint32_t crc = ReportCrc(0xA2, bt.data(), BT_REPORT_SIZE - 4);
		std::memcpy(&bt[BT_REPORT_SIZE - 4], &crc, 4);
		{
			// Steam sends the same light bar hundreds of times a second: only changes go on
			std::lock_guard guard(_featureLock);
			if (_sentAny && bt == _lastSent)
				return;
			_lastSent = bt;
			_sentAny = true;
		}
		_send("out 49 " + Hex(&bt[1], BT_REPORT_SIZE - 1));
	}

private:
	JSM::Dongle::DualSense::Send _send;
	JSM::Dongle::DualSense::GetFeature _readFeature;
	std::mutex _featureLock;
	std::map<uint8_t, std::vector<uint8_t>> _features;
	std::array<uint8_t, BT_REPORT_SIZE> _lastSent{};
	bool _sentAny = false;
};

// ---------------------------------------------------------------------------
// Joy-Con (L), Joy-Con (R) and Pro Controller: Nintendo's USB protocol in front of the Bluetooth one
// ---------------------------------------------------------------------------
// Input 0x30 (state), 0x21 (command answers), 0x81 (USB command answers), 0x3F (the simple report); output 0x01
// (rumble and a command), 0x10 (rumble), 0x80 (USB commands), 0x82. All 63 bytes after the ID, as on USB.
std::vector<uint8_t> NintendoReportDescriptor()
{
	std::vector<uint8_t> d = { 0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x06, 0x00, 0xFF, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x3F };
	for (uint8_t id : { 0x30, 0x21, 0x81, 0x3F })
		d.insert(d.end(), { 0x85, id, 0x09, id, 0x81, 0x02 });
	for (uint8_t id : { 0x01, 0x10, 0x80, 0x82 })
		d.insert(d.end(), { 0x85, id, 0x09, id, 0x91, 0x02 });
	d.push_back(0xC0);
	return d;
}

class NintendoDevice final : public UsbDevice
{
public:
	NintendoDevice(uint16_t product, const std::string &address, JSM::Dongle::Joycon::Send send)
	  : UsbDevice(NextNumber())
	  , _product(product)
	  , _send(std::move(send))
	{
		// The Bluetooth address, for the 0x80 0x01 answer (SDL takes the controller's serial from it)
		unsigned v[6] = {};
		if (std::sscanf(address.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
			for (int i = 0; i < 6; ++i)
				_mac[i] = uint8_t(v[i]);
		_reportDescriptor = NintendoReportDescriptor();
		const char *name = product == JSM::Dongle::Joycon::PID_JOYCON_L ? "Joy-Con (L)" : product == JSM::Dongle::Joycon::PID_JOYCON_R ? "Joy-Con (R)" : "Pro Controller";
		char serial[16];
		std::snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", _mac[0], _mac[1], _mac[2], _mac[3], _mac[4], _mac[5]);
		_strings = { "Nintendo Co., Ltd.", name, serial };
		describeHid(0x057E, product, 0x0200, 1, 1, 1);
	}
	~NintendoDevice() override
	{
		stop();
	}

	void input(const uint8_t *d, size_t size) override
	{
		std::array<uint8_t, 64> r{};
		std::memcpy(r.data(), d, std::min<size_t>(size, r.size()));
		if (d[0] == 0x30 && size >= 13)
		{
			std::lock_guard guard(_stateLock);
			std::memcpy(_state.data(), d + 2, _state.size());
		}
		publish(r.data(), r.size());
	}

protected:
	void output(uint32_t, const std::vector<uint8_t> &data) override
	{
		switch (data[0])
		{
		case 0x80: // USB commands: answered here, the real one is on Bluetooth
			if (data.size() >= 2)
				usbCommand(data[1]);
			return;
		case 0x01:
			if (data.size() >= 11 && Withheld(data[10]))
			{
				answer(data[10]);
				return;
			}
			[[fallthrough]];
		case 0x10:
		{
			uint8_t packet[48] = {};
			std::memcpy(packet, data.data() + 1, std::min<size_t>(data.size() - 1, sizeof(packet)));
			if (_send)
				_send("out " + std::to_string(data[0]) + " " + Hex(packet, sizeof(packet)));
			return;
		}
		}
	}

private:
	// Commands that would end its Bluetooth link or change its pairing or flash: answered here, never sent on
	static bool Withheld(uint8_t sub)
	{
		return sub == 0x01 || sub == 0x06 || sub == 0x07 || sub == 0x08 || sub == 0x12;
	}

	void usbCommand(uint8_t command)
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x81;
		r[1] = command;
		switch (command)
		{
		case 0x01: // status: its type and address
			r[3] = _product == JSM::Dongle::Joycon::PID_JOYCON_L ? 0x01 : _product == JSM::Dongle::Joycon::PID_JOYCON_R ? 0x02 : 0x03;
			for (int i = 0; i < 6; ++i)
				r[4 + i] = _mac[5 - i];
			break;
		case 0x04: // USB only from now on, and 0x05 back: no answer
		case 0x05:
			return;
		}
		publish(r.data(), r.size());
	}

	// A command answer (0x21) made here: the last state, then "done" for this command
	void answer(uint8_t sub)
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x21;
		r[1] = _timer++;
		{
			std::lock_guard guard(_stateLock);
			std::memcpy(&r[2], _state.data(), _state.size());
		}
		r[13] = 0x80;
		r[14] = sub;
		publish(r.data(), r.size());
	}

	uint16_t _product;
	JSM::Dongle::Joycon::Send _send;
	std::array<uint8_t, 6> _mac{};
	std::mutex _stateLock;
	std::array<uint8_t, 11> _state{ 0x8E, 0, 0, 0, 0x00, 0x08, 0x80, 0x00, 0x08, 0x80, 0x00 }; // battery full, sticks centred
	uint8_t _timer = 0;
};

// ---------------------------------------------------------------------------
// Switch 2 controllers: Joy-Con 2 (L, R), Pro Controller 2, GameCube controller
// ---------------------------------------------------------------------------
// On USB they have two interfaces: HID (input report 0x05, the same bytes Bluetooth notifies, after the ID; output
// reports 0x01-0x03 for rumble) and a vendor one with two bulk endpoints for commands, <cmd> 91 00 <sub> 00 <len> 00 00
// <data>, each answered. SDL and Steam read the factory calibration from the flash with command 0x02 and turn features
// on. Over the dongle the helper has already done that and read the calibration, so the commands are answered here:
// flash reads from what the helper read, the rest with a plain "done". The vendor interface asks Windows for WinUSB
// itself (Microsoft's OS descriptors), so programs can open it without Zadig.
constexpr uint16_t PID_SWITCH2_JOYCON_R = 0x2066, PID_SWITCH2_JOYCON_L = 0x2067, PID_SWITCH2_PRO = 0x2069, PID_SWITCH2_GAMECUBE = 0x2073;
constexpr uint8_t MS_VENDOR_CODE = 0x20;
constexpr const char *SWITCH2_INTERFACE_GUID = "{6B2E6A8B-4D3F-4C7E-9E1A-5A4D2C1B7F30}";

using Flash = std::map<uint32_t, std::vector<uint8_t>>; // 0x40-byte blocks by their address

std::vector<uint8_t> Switch2ReportDescriptor()
{
	std::vector<uint8_t> d = { 0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x06, 0x00, 0xFF, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x3F };
	for (uint8_t id : { 0x05, 0x09 })
		d.insert(d.end(), { 0x85, id, 0x09, id, 0x81, 0x02 });
	for (uint8_t id : { 0x01, 0x02, 0x03 })
		d.insert(d.end(), { 0x85, id, 0x09, uint8_t(0x10 + id), 0x91, 0x02 });
	d.push_back(0xC0);
	return d;
}

class Switch2Device final : public UsbDevice
{
public:
	Switch2Device(uint16_t product, const std::string &address, std::function<bool(const std::string &)> send, Flash flash)
	  : UsbDevice(NextNumber())
	  , _product(product)
	  , _address(address)
	  , _send(std::move(send))
	  , _flash(std::move(flash))
	{
		_reportDescriptor = Switch2ReportDescriptor();
		const char *name = product == PID_SWITCH2_JOYCON_L ? "Joy-Con 2 (L)" : product == PID_SWITCH2_JOYCON_R ? "Joy-Con 2 (R)"
		  : product == PID_SWITCH2_GAMECUBE                 ? "GameCube Controller"
		                                                    : "Pro Controller 2";
		std::string serial;
		for (char c : address)
			if (c != ':')
				serial += char(std::toupper(uint8_t(c)));
		_strings = { "Nintendo Co., Ltd.", name, serial };
		const uint16_t reportSize = uint16_t(_reportDescriptor.size());
		_deviceDescriptor = { 18, 1, 0x00, 0x02, 0x00, 0x00, 0x00, 64, 0x7E, 0x05, uint8_t(product), uint8_t(product >> 8), 0x00, 0x01, 1, 2, 3, 1 };
		_hidDescriptor = { 9, 0x21, 0x11, 0x01, 0x00, 1, 0x22, uint8_t(reportSize), uint8_t(reportSize >> 8) };
		_configDescriptor = { 9, 2, 64, 0, 2, 1, 0, 0xA0, 250, 9, 4, 0, 0, 2, 0x03, 0x00, 0x00, 0 };
		_configDescriptor.insert(_configDescriptor.end(), _hidDescriptor.begin(), _hidDescriptor.end());
		_configDescriptor.insert(_configDescriptor.end(), {
		                                                    7, 5, 0x81, 0x03, 64, 0, 1, // HID in
		                                                    7, 5, 0x01, 0x03, 64, 0, 1, // HID out
		                                                    9, 4, 1, 0, 2, 0xFF, 0x00, 0x00, 0, // commands
		                                                    7, 5, 0x02, 0x02, 64, 0, 0, // bulk out
		                                                    7, 5, 0x82, 0x02, 64, 0, 0, // bulk in
		                                                  });
		_reportEndpoint = 1;
		_msVendorCode = MS_VENDOR_CODE;
	}
	~Switch2Device() override
	{
		stop();
	}

	// Bluetooth's input report 0x05: the same bytes after the ID on USB
	void input(const uint8_t *d, size_t size) override
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x05;
		std::memcpy(&r[1], d, std::min<size_t>(size, 63));
		publish(r.data(), r.size());
	}

	void memory(uint32_t address, const uint8_t *data, size_t size) override
	{
		std::lock_guard guard(_flashLock);
		_flash[address].assign(data, data + size);
	}

protected:
	void output(uint32_t endpoint, const std::vector<uint8_t> &data) override
	{
		if (endpoint == 2)
		{
			command(data);
			return;
		}
		// Rumble: <report 1 (Joy-Con) or 2 (Pro)> <0x50 | sequence> <HD rumble...>; the helper takes it with byte 0 as 0,
		// 17 bytes for a Joy-Con, 33 for the Pro Controller 2 (its second block at 0x11)
		if ((data[0] != 0x01 && data[0] != 0x02) || data.size() < 2 || !_send)
			return;
		const size_t size = _product == PID_SWITCH2_PRO ? 33 : 17;
		std::vector<uint8_t> packet(size, 0);
		std::memcpy(packet.data() + 1, data.data() + 1, std::min(data.size(), size) - 1);
		_send("jc2-out " + _address + " " + Hex(packet.data(), packet.size()));
	}

	bool vendorRequest(const Setup &setup, std::vector<uint8_t> &reply) override
	{
		if (setup.request != MS_VENDOR_CODE)
			return false;
		if (setup.index == 0x0004) // compatible ID: WinUSB for interface 1
		{
			reply.assign(40, 0);
			reply[0] = 40;
			PutLe16(&reply[4], 0x0100);
			PutLe16(&reply[6], 0x0004);
			reply[8] = 1;
			reply[16] = 1; // the interface
			reply[17] = 1;
			std::memcpy(&reply[18], "WINUSB", 6);
			return true;
		}
		if (setup.index == 0x0005) // extended properties: its interface GUID, for programs that open it by one
		{
			const std::string name = "DeviceInterfaceGUID", value = SWITCH2_INTERFACE_GUID;
			const uint32_t nameSize = uint32_t((name.size() + 1) * 2), valueSize = uint32_t((value.size() + 1) * 2);
			const uint32_t property = 14 + nameSize + valueSize;
			reply.assign(10 + property, 0);
			uint8_t *p = reply.data();
			auto le32 = [](uint8_t *at, uint32_t v) { at[0] = uint8_t(v), at[1] = uint8_t(v >> 8), at[2] = uint8_t(v >> 16), at[3] = uint8_t(v >> 24); };
			le32(p, uint32_t(reply.size()));
			PutLe16(p + 4, 0x0100);
			PutLe16(p + 6, 0x0005);
			PutLe16(p + 8, 1);
			p += 10;
			le32(p, property);
			le32(p + 4, 1); // REG_SZ
			PutLe16(p + 8, uint16_t(nameSize));
			for (size_t i = 0; i < name.size(); ++i)
				p[10 + i * 2] = uint8_t(name[i]);
			p += 10 + nameSize;
			le32(p, valueSize);
			for (size_t i = 0; i < value.size(); ++i)
				p[4 + i * 2] = uint8_t(value[i]);
			return true;
		}
		return false;
	}

private:
	// A command on the bulk endpoint, answered on the other: flash reads from the helper's copy, the rest "done"
	void command(const std::vector<uint8_t> &c)
	{
		if (c.size() < 4)
			return;
		std::vector<uint8_t> reply(16, 0);
		reply[0] = c[0];
		reply[1] = 0x01;
		reply[3] = c[3];
		reply[4] = 0x10;
		reply[5] = 0x78;
		if (c[0] == 0x02 && c[3] == 0x01 && c.size() >= 16)
		{
			const uint32_t address = uint32_t(c[12] | c[13] << 8 | c[14] << 16 | uint32_t(c[15]) << 24);
			reply.resize(0x50, 0);
			std::memcpy(&reply[12], &c[12], 4);
			std::lock_guard guard(_flashLock);
			for (auto &[start, block] : _flash)
				if (address >= start && address < start + block.size())
				{
					const size_t from = address - start;
					std::memcpy(&reply[16], block.data() + from, std::min<size_t>(block.size() - from, 0x40));
					break;
				}
		}
		// In 64-byte packets: a shorter one ends the answer
		for (size_t at = 0; at < reply.size(); at += 64)
			publishOn(2, reply.data() + at, std::min<size_t>(64, reply.size() - at));
	}

	uint16_t _product;
	std::string _address;
	std::function<bool(const std::string &)> _send;
	std::mutex _flashLock;
	Flash _flash;
};

// ---------------------------------------------------------------------------
// A Joy-Con 2 shown as a Joy-Con of the first Switch
// ---------------------------------------------------------------------------
// Steam and SDL take every button of a Joy-Con, SL and SR too, and SDL reaches it without libusb. So a Joy-Con 2 (L or
// R) becomes a Joy-Con (L or R): its input made into the Joy-Con's report 0x30, and the Joy-Con's commands answered
// here, its flash made up from the Joy-Con 2's own calibration. Rumble goes back to the Joy-Con 2. Its C button and
// mouse sensor have no place on a Joy-Con.
//
// The two report the same buttons in the same bits (Joy-Con 2 bytes 4-6 are the Joy-Con's 3-5), the sticks as the
// same 12-bit pairs, and the accelerometer at 4096 a g. The gyro is 2000 degrees/s over 32767 on the Joy-Con 2 and
// 0.07 degrees/s a count on the Joy-Con, and the axes are turned from one to the other so SDL ends up with the same
// motion from both (its two drivers' conversions, run backwards).
constexpr float SWITCH2_GYRO_RAD = 34.8f;                                              // rad/s at full scale
constexpr float SWITCH2_GYRO_TO_JOYCON = SWITCH2_GYRO_RAD * 57.2957795f / 32767.f / 0.07f; // Joy-Con counts per Joy-Con 2 count
constexpr uint16_t JOYCON_GYRO_SENSITIVITY = 13371;                                    // 936 / 13371 = 0.07 degrees/s a count
constexpr uint16_t JOYCON_ACCEL_SENSITIVITY = 16384;                                   // 4 / 16384 g a count: 4096 a g

class Joycon2AsJoycon final : public UsbDevice
{
public:
	Joycon2AsJoycon(bool left, const std::string &address, std::function<bool(const std::string &)> send, Flash flash)
	  : UsbDevice(NextNumber())
	  , _left(left)
	  , _address(address)
	  , _send(std::move(send))
	  , _flash(std::move(flash))
	{
		unsigned v[6] = {};
		if (std::sscanf(address.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6)
			for (int i = 0; i < 6; ++i)
				_mac[i] = uint8_t(v[i]);
		_reportDescriptor = NintendoReportDescriptor();
		char serial[16];
		std::snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", _mac[0], _mac[1], _mac[2], _mac[3], _mac[4], _mac[5]);
		_strings = { "Nintendo Co., Ltd.", left ? "Joy-Con (L)" : "Joy-Con (R)", serial };
		describeHid(0x057E, left ? JSM::Dongle::Joycon::PID_JOYCON_L : JSM::Dongle::Joycon::PID_JOYCON_R, 0x0200, 1, 1, 1);
		_rumbler = std::thread([this] { rumbleLoop(); });
	}
	~Joycon2AsJoycon() override
	{
		_stopRumble = true;
		if (_rumbler.joinable())
			_rumbler.join();
		stop();
	}

	void memory(uint32_t address, const uint8_t *data, size_t size) override
	{
		std::lock_guard guard(_stateLock);
		_flash[address].assign(data, data + size);
	}

	// The Joy-Con 2's report 0x05 (after the ID), as the Joy-Con's report 0x30
	void input(const uint8_t *d, size_t size) override
	{
		if (size < 0x3C)
			return;
		std::array<uint8_t, 64> r{};
		r[0] = 0x30;
		const auto s16 = [d](int at) { return float(int16_t(d[at] | d[at + 1] << 8)); };
		float sample[6];
		{
			std::lock_guard guard(_stateLock);
			r[1] = _timer++;
			r[2] = 0x8E; // battery full, a Joy-Con
			if (_left)
			{
				r[4] = uint8_t(d[5] & 0x29); // Minus, L stick, Capture
				r[5] = d[6];                 // the D-pad, SR, SL, L, ZL
				std::memcpy(&r[6], d + 10, 3);
				PutStick(&r[9], 2048, 2048);
			}
			else
			{
				r[3] = d[4];                 // Y, X, B, A, SR, SL, R, ZR
				r[4] = uint8_t(d[5] & 0x16); // Plus, R stick, Home
				PutStick(&r[6], 2048, 2048);
				std::memcpy(&r[9], d + 13, 3);
			}
			std::memcpy(&_state[0], &r[2], _state.size());
			// Motion: its bias taken off (the Joy-Con's own leaves that to the flash, which here says 0), then in the
			// Joy-Con's axes: accelerometer x y z, gyro x y z
			const float bias[3] = { gyroBias(0), gyroBias(1), gyroBias(2) }; // in Joy-Con 2 counts, for 0x36, 0x38, 0x3A
			const float a30 = s16(0x30), a32 = s16(0x32), a34 = s16(0x34);
			const float g36 = (s16(0x36) - bias[0]) * SWITCH2_GYRO_TO_JOYCON, g38 = (s16(0x38) - bias[1]) * SWITCH2_GYRO_TO_JOYCON,
			            g3A = (s16(0x3A) - bias[2]) * SWITCH2_GYRO_TO_JOYCON;
			const bool motion = d[0x2A] | d[0x2B] | d[0x2C] | d[0x2D]; // its timestamp: 0 until motion is on
			if (_left)
			{
				const float now[6] = { a32, -a30, a34, g38, -g36, g3A };
				std::memcpy(sample, now, sizeof(sample));
			}
			else
			{
				const float now[6] = { a32, a30, -a34, g38, g36, -g3A };
				std::memcpy(sample, now, sizeof(sample));
			}
			if (!motion)
				std::fill(std::begin(sample), std::end(sample), 0.f);
			// Three samples a report, the newest first: this one, and two between it and the last
			for (int s = 0; s < 3; ++s)
			{
				const float t = 1.f - s / 3.f;
				for (int i = 0; i < 6; ++i)
				{
					const float value = _haveLast ? _last[i] + (sample[i] - _last[i]) * t : sample[i];
					PutLe16(&r[13 + s * 12 + i * 2], uint16_t(int16_t(std::clamp(value, -32768.f, 32767.f))));
				}
			}
			std::memcpy(_last, sample, sizeof(_last));
			_haveLast = true;
		}
		publish(r.data(), r.size());
	}

protected:
	void output(uint32_t, const std::vector<uint8_t> &data) override
	{
		switch (data[0])
		{
		case 0x80:
			if (data.size() >= 2)
				usbCommand(data[1]);
			return;
		case 0x01:
		case 0x10:
			if (data.size() >= 10)
				rumble(&data[2]);
			if (data[0] == 0x01 && data.size() >= 11)
				subcommand(data[10], data.data() + 11, data.size() - 11);
			return;
		}
	}

private:
	static void PutStick(uint8_t *p, uint16_t x, uint16_t y)
	{
		p[0] = uint8_t(x);
		p[1] = uint8_t(((x >> 8) & 0x0F) | ((y & 0x0F) << 4));
		p[2] = uint8_t(y >> 4);
	}

	// Under _stateLock. The Joy-Con 2's gyro bias (three floats in rad/s at 0x13040), in its counts, for 0x36, 0x38, 0x3A
	float gyroBias(int i)
	{
		auto found = _flash.find(0x13040);
		if (found == _flash.end() || found->second.size() < 16)
			return 0.f;
		float bias;
		std::memcpy(&bias, found->second.data() + 4 + i * 4, 4);
		if (!std::isfinite(bias) || std::fabs(bias) > 1.f)
			return 0.f;
		// MicroShock and SDL take bias 0, 1, 2 off 0x36, 0x38, 0x3A each in rad/s: here in counts, before the turning
		return bias * 32767.f / SWITCH2_GYRO_RAD;
	}

	// Under _stateLock. Its stick's calibration, 9 bytes: neutral, max, min, as the Joy-Con 2 keeps it (its own stick
	// first, whichever side it is); the player's own when there is one
	std::array<uint8_t, 9> stickCalibration()
	{
		std::array<uint8_t, 9> c{};
		auto user = _flash.find(0x1FC040);
		auto factory = _flash.find(0x13080);
		if (user != _flash.end() && user->second.size() >= 11 && user->second[0] == 0xB2 && user->second[1] == 0xA1)
			std::memcpy(c.data(), user->second.data() + 2, 9);
		else if (factory != _flash.end() && factory->second.size() >= 0x31)
			std::memcpy(c.data(), factory->second.data() + 0x28, 9);
		else
		{
			PutStick(&c[0], 2048, 2048);
			PutStick(&c[3], 1400, 1400);
			PutStick(&c[6], 1400, 1400);
		}
		return c;
	}

	// The Joy-Con's flash, as far as programs read it: what's not set here reads 0xFF, like erased flash
	uint8_t flashByte(uint32_t address)
	{
		if (address >= 0x6020 && address < 0x6038) // factory motion calibration: zero points, sensitivities
		{
			uint8_t imu[24] = {};
			for (int i = 0; i < 3; ++i)
			{
				PutLe16(&imu[6 + i * 2], JOYCON_ACCEL_SENSITIVITY);
				PutLe16(&imu[18 + i * 2], JOYCON_GYRO_SENSITIVITY);
			}
			return imu[address - 0x6020];
		}
		if (address >= 0x603D && address < 0x604F) // factory sticks: left [above, centre, below], right [centre, below, above]
		{
			const auto c = stickCalibration(); // neutral 0-2, max 3-5, min 6-8 (max and min as distances from neutral)
			uint8_t sticks[18];
			std::memcpy(&sticks[0], &c[3], 3);
			std::memcpy(&sticks[3], &c[0], 3);
			std::memcpy(&sticks[6], &c[6], 3);
			std::memcpy(&sticks[9], &c[0], 3);
			std::memcpy(&sticks[12], &c[6], 3);
			std::memcpy(&sticks[15], &c[3], 3);
			return sticks[address - 0x603D];
		}
		if (address >= 0x6050 && address < 0x605C) // colours: body, buttons, left grip, right grip
		{
			static const uint8_t colours[12] = { 0x31, 0x31, 0x31, 0x0F, 0x0F, 0x0F, 0x31, 0x31, 0x31, 0x31, 0x31, 0x31 };
			return colours[address - 0x6050];
		}
		if (address >= 0x6086 && address < 0x6098) // stick parameters (dead zone, range), a Joy-Con's usual ones
		{
			static const uint8_t parameters[18] = { 0x0F, 0x30, 0x61, 0x96, 0x30, 0xF3, 0xD4, 0x14, 0x54, 0x41, 0x15, 0x54, 0xC7, 0x79, 0x9C, 0x33, 0x36, 0x63 };
			return parameters[address - 0x6086];
		}
		if (address == 0x6012)
			return _left ? 0x01 : 0x02;
		if (address >= 0x6080 && address < 0x6086) // the accelerometer's horizontal offsets
			return 0x00;
		return 0xFF;
	}

	void usbCommand(uint8_t command)
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x81;
		r[1] = command;
		switch (command)
		{
		case 0x01:
			r[3] = _left ? 0x01 : 0x02;
			for (int i = 0; i < 6; ++i)
				r[4 + i] = _mac[5 - i];
			break;
		case 0x04:
		case 0x05:
			return;
		}
		publish(r.data(), r.size());
	}

	// The Joy-Con's commands, answered as a Joy-Con answers them (report 0x21)
	void subcommand(uint8_t sub, const uint8_t *args, size_t size)
	{
		std::array<uint8_t, 64> r{};
		r[0] = 0x21;
		{
			std::lock_guard guard(_stateLock);
			r[1] = _timer++;
			std::memcpy(&r[2], _state.data(), _state.size());
			r[13] = 0x80;
			r[14] = sub;
			switch (sub)
			{
			case 0x02: // device info: firmware, type, its address, colours from the flash
				r[13] = 0x82;
				r[15] = 0x04, r[16] = 0x33;
				r[17] = _left ? 0x01 : 0x02;
				r[18] = 0x02;
				std::memcpy(&r[19], _mac.data(), 6);
				r[25] = 0x01;
				r[26] = 0x01;
				break;
			case 0x10: // flash read: address (4 bytes), length
				if (size >= 5)
				{
					const uint32_t address = uint32_t(args[0] | args[1] << 8 | args[2] << 16 | uint32_t(args[3]) << 24);
					const uint8_t length = std::min<uint8_t>(args[4], 0x1D);
					r[13] = 0x90;
					std::memcpy(&r[15], args, 4);
					r[19] = length;
					for (uint8_t i = 0; i < length; ++i)
						r[20 + i] = flashByte(address + i);
				}
				break;
			case 0x21: // NFC/IR set-up: answered "done" the way it answers
				r[13] = 0xA0;
				break;
			}
		}
		publish(r.data(), r.size());
	}

	// The Joy-Con's HD rumble, 8 bytes (left motor 0-3, right 4-7; a single Joy-Con uses its own side): its
	// amplitudes, back to the Joy-Con 2's encoding, sent on every 12 ms while it's on (it stops by itself otherwise)
	void rumble(const uint8_t *data)
	{
		const uint8_t *m = data + (_left ? 0 : 4);
		const int high = (m[1] & 0xFE) >> 1;                         // 0..100 on a log scale
		const int low = std::max(0, ((m[3] & 0x7F) - 0x40) * 2 + (m[2] >> 7)); // the same
		const auto linear = [](int index) { return index <= 0 ? 0.f : std::min(1.f, std::exp2f((index - 100) / 16.f)); };
		std::lock_guard guard(_rumbleLock);
		_rumbleLow = uint16_t(linear(low) * 65535.f);
		_rumbleHigh = uint16_t(linear(high) * 65535.f);
	}

	void rumbleLoop()
	{
		uint16_t lastLow = 0, lastHigh = 0;
		uint8_t sequence = 0;
		while (!_stopRumble)
		{
			uint16_t low, high;
			{
				std::lock_guard guard(_rumbleLock);
				low = _rumbleLow, high = _rumbleHigh;
			}
			if ((low || high || lastLow || lastHigh) && _send)
			{
				// As MicroShock's Joy-Con 2 rumble: <0> <0x50 | sequence> <one HD rumble sample>, 17 bytes
				constexpr uint16_t HIGH_FREQUENCY = 0x187, LOW_FREQUENCY = 0x112;
				constexpr int MAX = 29000;
				uint8_t packet[17]{};
				const uint16_t lowAmp = uint16_t(int(low) * MAX / 65535), highAmp = uint16_t(int(high) * MAX / 65535);
				packet[1] = uint8_t(0x50 | (sequence++ & 0x0F));
				uint8_t *p = packet + 2;
				p[0] = uint8_t(HIGH_FREQUENCY & 0xFF);
				p[1] = uint8_t(((highAmp >> 4) & 0xFC) | ((HIGH_FREQUENCY >> 8) & 0x03));
				p[2] = uint8_t((highAmp >> 12) | (LOW_FREQUENCY << 4));
				p[3] = uint8_t((lowAmp & 0xC0) | ((LOW_FREQUENCY >> 4) & 0x3F));
				p[4] = uint8_t(lowAmp >> 8);
				_send("jc2-out " + _address + " " + Hex(packet, sizeof(packet)));
			}
			lastLow = low, lastHigh = high;
			std::this_thread::sleep_for(std::chrono::milliseconds(12));
		}
	}

	bool _left;
	std::string _address;
	std::function<bool(const std::string &)> _send;
	std::array<uint8_t, 6> _mac{};
	std::mutex _stateLock; // the flash copy, the state and the timer
	Flash _flash;
	std::array<uint8_t, 11> _state{ 0x8E, 0, 0, 0, 0x00, 0x08, 0x80, 0x00, 0x08, 0x80, 0x00 };
	uint8_t _timer = 0;
	float _last[6]{};
	bool _haveLast = false;
	std::mutex _rumbleLock;
	uint16_t _rumbleLow = 0, _rumbleHigh = 0;
	std::atomic<bool> _stopRumble{ false };
	std::thread _rumbler;
};

// ---------------------------------------------------------------------------
// The controllers
// ---------------------------------------------------------------------------
struct Pad
{
	std::string address;
	bool sony = false, edge = false;
	uint16_t product = 0;
	JSM::Dongle::DualSense::Send sonySend;
	JSM::Dongle::DualSense::GetFeature getFeature;
	JSM::Dongle::Joycon::Send nintendoSend;
	bool switch2 = false;
	std::function<bool(const std::string &)> switch2Send;
	std::shared_ptr<UsbDevice> device;
	bool making = false;
	bool closed = false;
};

std::mutex g_lock;
std::map<std::string, std::shared_ptr<Pad>> g_pads;
std::atomic<bool> g_enabled{ true };
std::string g_error;
std::map<std::string, Flash> g_flash; // Switch 2 controllers' calibration as the helper read it, by address

// Lets a device go on a thread of its own: unplugging runs usbip.exe
void Release(std::shared_ptr<UsbDevice> device)
{
	if (device)
		std::thread([device = std::move(device)]() mutable { device.reset(); }).detach();
}

// Makes its virtual controller, on a thread of its own: usbip.exe takes a moment
void Make(const std::shared_ptr<Pad> &pad)
{
	{
		std::lock_guard guard(g_lock);
		if (pad->making || pad->device || pad->closed || !g_enabled)
			return;
		pad->making = true;
	}
	std::thread([pad]
	  {
		  std::string error = Server::get().start();
		  if (error.empty() && ToolPath().empty())
			  error = "usbip-win2 isn't installed";
		  std::shared_ptr<UsbDevice> device;
		  if (error.empty())
		  {
			  if (pad->sony)
			  {
				  // Its calibration first: reading it also switches it to the full report, with motion and touches
				  std::map<uint8_t, std::vector<uint8_t>> features;
				  for (uint8_t id : { 0x05, 0x20, 0x09 })
				  {
					  std::vector<uint8_t> report;
					  for (int attempt = 0; attempt < 3 && !pad->closed; ++attempt)
						  if (pad->getFeature && pad->getFeature(id, report) && !report.empty() && report[0] == id)
						  {
							  features[id] = report;
							  break;
						  }
				  }
				  device = std::make_shared<SonyDevice>(pad->edge, pad->sonySend, pad->getFeature, std::move(features));
			  }
			  else if (pad->switch2)
			  {
				  Flash flash;
				  {
					  std::lock_guard guard(g_lock);
					  flash = g_flash[pad->address];
				  }
				  // A Joy-Con 2 shows as a Joy-Con, which Steam and SDL take all of; the others as themselves
				  if (pad->product == PID_SWITCH2_JOYCON_L || pad->product == PID_SWITCH2_JOYCON_R)
					  device = std::make_shared<Joycon2AsJoycon>(pad->product == PID_SWITCH2_JOYCON_L, pad->address, pad->switch2Send, std::move(flash));
				  else
					  device = std::make_shared<Switch2Device>(pad->product, pad->address, pad->switch2Send, std::move(flash));
			  }
			  else
				  device = std::make_shared<NintendoDevice>(pad->product, pad->address, pad->nintendoSend);
			  if (!Attach(*device, error))
				  device.reset();
		  }
		  std::lock_guard guard(g_lock);
		  pad->making = false;
		  g_error = error;
		  if (!device)
			  return;
		  if (pad->closed || !g_enabled)
			  Release(std::move(device));
		  else
			  pad->device = std::move(device);
	  })
	  .detach();
}

std::shared_ptr<UsbDevice> DeviceOf(const std::string &address)
{
	std::lock_guard guard(g_lock);
	auto found = g_pads.find(address);
	return found == g_pads.end() ? nullptr : found->second->device;
}

void Open(std::shared_ptr<Pad> pad)
{
	std::shared_ptr<UsbDevice> old;
	{
		std::lock_guard guard(g_lock);
		if (auto found = g_pads.find(pad->address); found != g_pads.end())
		{
			found->second->closed = true;
			old = std::move(found->second->device);
		}
		g_pads[pad->address] = pad;
	}
	Release(std::move(old));
	Make(pad);
}

void Close(const std::string &address)
{
	std::shared_ptr<UsbDevice> device;
	{
		std::lock_guard guard(g_lock);
		auto found = g_pads.find(address);
		if (found == g_pads.end())
			return;
		found->second->closed = true;
		device = std::move(found->second->device);
		g_pads.erase(found);
	}
	Release(std::move(device));
}
} // namespace

// ---------------------------------------------------------------------------
// The hand-offs from DonglePlugin.cpp
// ---------------------------------------------------------------------------
namespace JSM::Dongle::DualSense
{
void Open(const std::string &address, bool edge, Send send, GetFeature getFeature, const std::string &)
{
	auto pad = std::make_shared<Pad>();
	pad->address = address;
	pad->sony = true;
	pad->edge = edge;
	pad->sonySend = std::move(send);
	pad->getFeature = std::move(getFeature);
	::Open(std::move(pad));
}
void Input(const std::string &address, const uint8_t *report, size_t size)
{
	if (size < 1)
		return;
	if (auto device = DeviceOf(address))
		device->input(report, size);
}
void Close(const std::string &address)
{
	::Close(address);
}
void CloseAll()
{
	std::vector<std::string> sony;
	{
		std::lock_guard guard(g_lock);
		for (auto &[address, pad] : g_pads)
			if (pad->sony)
				sony.push_back(address);
	}
	for (auto &address : sony)
		::Close(address);
}
} // namespace JSM::Dongle::DualSense

namespace JSM::Dongle::Joycon
{
void Open(const std::string &address, uint16_t product, Send send, const std::string &)
{
	auto pad = std::make_shared<Pad>();
	pad->address = address;
	pad->product = product;
	pad->nintendoSend = std::move(send);
	::Open(std::move(pad));
}
void Input(const std::string &address, const uint8_t *report, size_t size)
{
	if (size < 1)
		return;
	if (auto device = DeviceOf(address))
		device->input(report, size);
}
void Close(const std::string &address)
{
	::Close(address);
}
void CloseAll()
{
	std::vector<std::string> nintendo;
	{
		std::lock_guard guard(g_lock);
		for (auto &[address, pad] : g_pads)
			if (!pad->sony && !pad->switch2)
				nintendo.push_back(address);
	}
	for (auto &address : nintendo)
		::Close(address);
}
} // namespace JSM::Dongle::Joycon

namespace JSM::Dongle::Joycon2
{
void Open(const std::string &address, uint16_t product, std::function<bool(const std::string &line)> send, const std::string &)
{
	auto pad = std::make_shared<Pad>();
	pad->address = address;
	pad->product = product;
	pad->switch2 = true;
	pad->switch2Send = std::move(send);
	::Open(std::move(pad));
}
void Memory(const std::string &address, uint32_t flashAddress, const uint8_t *data, size_t size)
{
	std::shared_ptr<UsbDevice> device;
	bool switch2 = false;
	{
		std::lock_guard guard(g_lock);
		g_flash[address][flashAddress].assign(data, data + size); // it may come before the controller opens
		if (auto found = g_pads.find(address); found != g_pads.end())
			device = found->second->device, switch2 = found->second->switch2;
	}
	if (device && switch2)
		device->memory(flashAddress, data, size);
}
void Input(const std::string &address, const uint8_t *report, size_t size)
{
	if (size < 1)
		return;
	if (auto device = DeviceOf(address))
		device->input(report, size);
}
void Close(const std::string &address)
{
	::Close(address);
}
void CloseAll()
{
	std::vector<std::string> switch2;
	{
		std::lock_guard guard(g_lock);
		for (auto &[address, pad] : g_pads)
			if (pad->switch2)
				switch2.push_back(address);
	}
	for (auto &address : switch2)
		::Close(address);
}
} // namespace JSM::Dongle::Joycon2

// ---------------------------------------------------------------------------
// Public
// ---------------------------------------------------------------------------
namespace VirtualPads
{
void SetEnabled(bool on)
{
	g_enabled = on;
	std::vector<std::shared_ptr<Pad>> pads;
	{
		std::lock_guard guard(g_lock);
		for (auto &[address, pad] : g_pads)
		{
			if (!on)
				Release(std::move(pad->device));
			pads.push_back(pad);
		}
		if (!on)
			g_error.clear();
	}
	if (on)
		for (auto &pad : pads)
			Make(pad);
}

bool Enabled()
{
	return g_enabled;
}

bool UsbipInstalled()
{
	return !ToolPath().empty();
}

std::string Status()
{
	std::lock_guard guard(g_lock);
	if (!g_enabled)
		return "Off: games don't see the dongle's controllers.";
	if (ToolPath().empty())
		return "usbip-win2 isn't installed: it's what plugs the virtual controllers in.";
	int shown = 0, waiting = 0;
	for (auto &[address, pad] : g_pads)
		pad->device && pad->device->connected() ? ++shown : ++waiting;
	std::string text;
	if (shown == 0 && waiting == 0)
		text = "On. No DualSense, Joy-Con or Pro Controller (1 or 2) on the dongles yet";
	else
	{
		text = "On: " + std::to_string(shown) + (shown == 1 ? " controller" : " controllers") + " shown to Windows";
		if (waiting > 0)
			text += ", " + std::to_string(waiting) + " not yet";
	}
	if (!g_error.empty())
		text += ". " + g_error;
	return text + ".";
}

std::string SelfTest(int seconds)
{
	std::string log, error = Server::get().start();
	if (!error.empty() || ToolPath().empty())
		return "server: " + (error.empty() ? std::string("usbip-win2 isn't installed") : error);
	std::vector<std::pair<std::string, std::shared_ptr<UsbDevice>>> devices = {
		{ "DualSense", std::make_shared<SonyDevice>(false, nullptr, nullptr, std::map<uint8_t, std::vector<uint8_t>>{}) },
		{ "DualSense Edge", std::make_shared<SonyDevice>(true, nullptr, nullptr, std::map<uint8_t, std::vector<uint8_t>>{}) },
		{ "Joy-Con (L)", std::make_shared<NintendoDevice>(JSM::Dongle::Joycon::PID_JOYCON_L, "02:00:00:00:00:01", nullptr) },
		{ "Pro Controller", std::make_shared<NintendoDevice>(JSM::Dongle::Joycon::PID_PRO, "02:00:00:00:00:02", nullptr) },
		{ "Joy-Con 2 (L) as Joy-Con", std::make_shared<Joycon2AsJoycon>(true, "02:00:00:00:00:03", nullptr, Flash{}) },
		{ "Joy-Con 2 (R) as Joy-Con", std::make_shared<Joycon2AsJoycon>(false, "02:00:00:00:00:05", nullptr, Flash{}) },
		{ "Pro Controller 2", std::make_shared<Switch2Device>(PID_SWITCH2_PRO, "02:00:00:00:00:04", nullptr, Flash{}) },
	};
	for (auto &[name, device] : devices)
	{
		std::string why;
		const bool ok = Attach(*device, why);
		log += name + ": " + (ok ? (device->connected() ? "attached, connected" : "attached, not connected") : "failed: " + why) + "\n";
	}
	for (int i = 0; i < seconds * 100; ++i)
	{
		const uint8_t sony[78] = { 0x31, 0, 128, 128, 128, 128, 0, 0, 0, 8 };
		const uint8_t nintendo[49] = { 0x30, uint8_t(i), 0x8E, 0, 0, 0, 0x00, 0x08, 0x80, 0x00, 0x08, 0x80, 0 };
		// A Joy-Con 2 lying flat (1 g on 0x34), turning at 1000 counts on 0x36, SL and SR held, sticks centred
		uint8_t switch2[63] = {};
		switch2[0] = uint8_t(i);
		switch2[4] = 0x30, switch2[6] = 0x30;
		const uint8_t centre[3] = { 0x00, 0x08, 0x80 };
		std::memcpy(&switch2[10], centre, 3);
		std::memcpy(&switch2[13], centre, 3);
		switch2[0x2A] = uint8_t(i + 1), switch2[0x2B] = uint8_t((i + 1) >> 8);
		PutLe16(&switch2[0x34], 4096);
		PutLe16(&switch2[0x36], 1000);
		devices[0].second->input(sony, sizeof(sony));
		devices[1].second->input(sony, sizeof(sony));
		devices[2].second->input(nintendo, sizeof(nintendo));
		devices[3].second->input(nintendo, sizeof(nintendo));
		devices[4].second->input(switch2, sizeof(switch2));
		devices[5].second->input(switch2, sizeof(switch2));
		devices[6].second->input(switch2, sizeof(switch2));
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	for (auto &[name, device] : devices)
		log += name + ": " + (device->connected() ? "still connected" : "dropped") + "\n";
	devices.clear();
	return log;
}

void Shutdown()
{
	g_enabled = false;
	std::vector<std::shared_ptr<UsbDevice>> devices;
	{
		std::lock_guard guard(g_lock);
		for (auto &[address, pad] : g_pads)
		{
			pad->closed = true;
			if (pad->device)
				devices.push_back(std::move(pad->device));
		}
	}
	devices.clear(); // each unplugs itself here, before the program ends
}
} // namespace VirtualPads
