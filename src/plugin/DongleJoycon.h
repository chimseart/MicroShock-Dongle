#pragma once

#include <cstdint>
#include <functional>
#include <string>

// A Switch Joy-Con (L or R) or Pro Controller (the first Switch's, over Classic Bluetooth) on the dongle plug-in. The
// helper passes on its raw input reports; here it's set up the way SDL's SDL_hidapi_switch.c does it (calibration read
// from its flash, motion and rumble on, the full 0x30 report), and becomes an SDL virtual gamepad with Nintendo's IDs,
// so SDL types it a Joy-Con or Pro Controller and MicroShock reads it as it reads one on Windows' Bluetooth.
//
// Not to be called with the helper's lock held: send takes it.
namespace JSM::Dongle::Joycon
{
// Sends a command line to the helper: "out <report ID> <hex>", the ID in decimal and not in the hex
using Send = std::function<bool(const std::string &line)>;

constexpr uint16_t PID_JOYCON_L = 0x2006, PID_JOYCON_R = 0x2007, PID_PRO = 0x2009;

// Its product, from the name it gives: 0 when it isn't one of these
uint16_t ProductFromName(const std::string &name);

// It's connected: sets it up on a thread of its own, then makes the virtual gamepad. via is how it's connected.
void Open(const std::string &address, uint16_t product, Send send, const std::string &via);
// An input report, report ID first (0x21 answers, 0x30 full reports, 0x3F before it's set up)
void Input(const std::string &address, const uint8_t *report, size_t size);
void Close(const std::string &address);
void CloseAll();
} // namespace JSM::Dongle::Joycon
