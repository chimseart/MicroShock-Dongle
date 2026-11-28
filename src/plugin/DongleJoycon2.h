#pragma once

#include <cstdint>
#include <functional>
#include <string>

// Switch 2 controllers on the dongle plug-in: the helper passes on their raw input reports (0x05), and each becomes an
// SDL virtual gamepad here, a Joy-Con 2 L or R (or a Pro Controller 2) with gyro and accelerometer, so MicroShock
// reads it as it reads one on USB. Buttons, sticks and motion are worked out as SDL's own Switch 2 driver does.
namespace JSM::Dongle::Joycon2
{
// It's connected and streaming. send carries a command line back to the helper (for rumble). via is how it's
// connected, in its name: "Dongle", "Bluetooth".
void Open(const std::string &address, uint16_t product, std::function<bool(const std::string &line)> send, const std::string &via);
// A 0x40-byte block of its flash: its stick and gyro calibration
void Memory(const std::string &address, uint32_t flashAddress, const uint8_t *data, size_t size);
// Input report 0x05
void Input(const std::string &address, const uint8_t *report, size_t size);
void Close(const std::string &address);
void CloseAll();
} // namespace JSM::Dongle::Joycon2
