#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// A DualSense (or DualSense Edge) on the dongle plug-in: the helper passes on its raw input reports, and it becomes an
// SDL virtual gamepad here with Sony's IDs, so SDL types it a PS5 controller and MicroShock reads it as it reads one on
// USB or Windows Bluetooth (JS_TYPE_DS). Reports, calibration and effects are worked out as SDL's SDL_hidapi_ps5.c does.
//
// Lock order: this module's joystick lock -> SDL's joystick lock; SDL's callbacks -> the pad's effects lock -> the
// helper's lock (through send). Nothing here takes the joystick lock from an SDL callback, and none of these may be
// called with the helper's lock held.
namespace JSM::Dongle::DualSense
{
// Sends a command line to the helper ("out 49 <hex>")
using Send = std::function<bool(const std::string &line)>;
// Reads a feature report through the helper; the answer starts with the report ID
using GetFeature = std::function<bool(uint8_t id, std::vector<uint8_t> &report)>;

// It's connected: reads its calibration (which also switches it to its full report, 0x31) and its firmware version
// on a thread of its own, then makes the virtual gamepad. via is how it's connected, in its name.
void Open(const std::string &address, bool edge, Send send, GetFeature getFeature, const std::string &via);
// An input report, report ID first (0x01 or 0x31)
void Input(const std::string &address, const uint8_t *report, size_t size);
void Close(const std::string &address);
void CloseAll();
} // namespace JSM::Dongle::DualSense
