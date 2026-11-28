#pragma once

#include <string>
#include <vector>

// The dongle plug-in: runs the JoyShockMapper dongle helper (JoyShockMapper-dongle, a separate program built on
// BTstack) in the background, one for each Bluetooth dongle plugged in. Each drives its dongle on its own (TP-Link
// UB600, Mercusys MA550H or another Realtek RTL8761B adapter), apart from Windows' Bluetooth, so game controllers
// paired to it don't mix with the PC's other Bluetooth devices. The helper keeps the pairings; MicroShock starts and
// stops it, tells it which controller to connect, and reads what the controllers send. Agyro on a dongle goes to the
// Onboard link like Agyro on Windows' Bluetooth. The helper runs in its protocol 2, so several Classic controllers
// share a dongle and every line names its controller. Turn the plug-in off with the JSM_DONGLE_PLUGIN option.
namespace JSM::Dongle
{
// A supported dongle plugged in
struct Adapter
{
	std::string id;    // its USB instance ID, as Windows names it: USB\VID_37AD&PID_0600\E443CF8DF73A
	std::string model; // "UB600", "MA550H", ...
	std::string usbId; // "37AD:0600"
	bool winusb = false; // switched to WinUSB, so the helper can run it
};
// In a steady order: Dongle 1, Dongle 2... Every USB Bluetooth adapter on WinUSB, of any make
std::vector<Adapter> ListDongles();

// A USB Bluetooth adapter plugged in, a dongle or not (by its USB class, E0/01/01)
struct BluetoothAdapter
{
	std::string id;     // its USB instance ID
	std::string name;   // the dongle table's, or what Windows calls it
	std::string usbId;  // "33FA:0012"
	bool winusb = false;  // a dongle already
	bool builtIn = false; // the PC's own Bluetooth (not removable, or Intel's): Windows loses its Bluetooth without it
};
std::vector<BluetoothAdapter> ListAdapters();
// Switches the adapter to WinUSB, so it becomes a dongle, with the driver tool (Windows asks for administrator rights
// once). Takes until it's done or refused; run it off the window's thread. Returns an error message, or nothing.
std::string UseAsDongle(const std::string &id);
// Stops its helper and gives the adapter back to its own Bluetooth driver. The same, off the window's thread.
std::string RemoveDongle(const std::string &id);
// "Dongle 1 (UB600)": how it's named in the window and in its controllers' names
std::string Label(const std::string &dongle);

// A controller the helper saw while scanning
struct Nearby
{
	std::string address;
	std::string kind; // "classic" or "le"
	std::string name;
	int rssi = 0;
};

struct Status
{
	bool found = false;   // the helper is there to start
	bool running = false; // started from here and still running
	bool scanning = false;
	std::string exePath;
	std::string state;    // the helper's own: starting, firmware, ready, scanning, stopping, error
	std::string text;     // what it's doing, in words
	std::string error;    // its last error, until the next start
	std::string dongle;   // which dongle the helper found: "UB600", "MA550H", ...
	std::string dongleId; // its USB ID, as "37AD:0600"
	std::string address;  // the dongle's Bluetooth address
	std::string firmware; // the firmware file it loaded
	std::string chip;     // the chip's version facts
	bool leOff = false;   // Classic only (a CSR dongle): no Bluetooth LE, so no Joy-Con 2 on it
	std::vector<Nearby> nearby;
	std::vector<std::string> paired; // addresses of the controllers paired with this dongle
	std::string connecting;          // the controller being connected to, or empty
	// The Classic controllers connected now (several share a dongle: a Joy-Con pair, an Agyro beside them...)
	struct Classic
	{
		std::string address;
		std::string kind; // "Agyro", "Akymro", "DualSense", "DualSense Edge", "Joy-Con (L)", "Joy-Con (R)", "Pro Controller",
		                  // or empty for a controller MicroShock doesn't read yet
		// What its link carries, each second: input reports, L2CAP bytes each way (headers included), and the link's
		// mode with its sniff interval in 625 us slots (0 when it isn't sniffing)
		int linkReports = 0, linkIn = 0, linkOut = 0, linkInterval = 0;
		std::string linkMode;
	};
	std::vector<Classic> classic;
	// Switch 2 controllers (Joy-Con 2 and the like) connected over Bluetooth LE, alongside the Classic one
	struct Switch2
	{
		std::string address;
		std::string name;    // "Joy-Con 2 (L)" ...
		int reports = 0;     // input reports a second
		int interval = 0;    // the link's connection interval, in 1.25 ms units
	};
	std::vector<Switch2> switch2;
	std::vector<std::string> log;    // its other output, the last few lines
};

// Where it is: the path chosen before, or plugins\JoyShockMapper-dongle\JoyShockMapper-dongle.exe next to MicroShock
void SetExePath(const std::string &path);
// The helper for this dongle (an Adapter's id)
Status GetStatus(const std::string &dongle);
// Starts it hidden. It closes when MicroShock does. Returns an error message, or nothing on success.
std::string Start(const std::string &dongle);
// Every dongle on WinUSB that isn't running yet. Returns the errors, if any.
std::string StartAll();
// Asks it to let go of the dongle and close, then makes sure. Takes up to a few seconds.
void Stop(const std::string &dongle);
void StopAll();
// Whether any is running
bool AnyRunning();
// Looks for controllers for a few seconds
void Scan(const std::string &dongle);
// Connects to a controller, pairing it first if it isn't yet. It must be in pairing mode for that.
void Connect(const std::string &dongle, const std::string &address);
void Disconnect(const std::string &dongle, const std::string &address);
// A Switch 2 controller to have on this dongle: now if it's heard, else as soon as it wakes, paired here if it isn't
void ConnectSwitch2(const std::string &dongle, const std::string &address);
// Drops its pairing, and its connection if it has one
void Forget(const std::string &dongle, const std::string &address);
} // namespace JSM::Dongle
