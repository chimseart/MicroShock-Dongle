#pragma once

#include <string>

// The dongle's controllers shown to Windows and games as USB controllers of their own kind: a DualSense or DualSense
// Edge, a Joy-Con (L or R) or Pro Controller. Each is a virtual USB device on a small USB/IP server in this program,
// plugged in through the usbip-win2 driver (its usbip.exe, run as a process of its own). The device relays the real
// controller: its reports go to Windows as they come, and what a game sends back (rumble, lights, the Nintendo
// controllers' commands) goes to the real one through the helper. So Steam and games set it up and read it as they
// would the real controller on a cable, with its own calibration.
namespace VirtualPads
{
// On or off ("virtual_pads" in MicroShockDongle.ini). Off lets the virtual controllers go; on makes them for the
// controllers already connected.
void SetEnabled(bool on);
bool Enabled();

// A line for the window: how many are shown, or what went wrong
std::string Status();
// usbip-win2's usbip.exe is installed
bool UsbipInstalled();

// When this program closes: unplugs every virtual controller
void Shutdown();

// MicroShockDongle.exe --virtual-test [seconds]: plugs in one of each kind with no real controller behind it, idle,
// for that long, and returns what happened. For checking that Windows takes them without a dongle.
std::string SelfTest(int seconds);
} // namespace VirtualPads
