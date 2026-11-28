#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

// The Q36S with the Stage 8 firmware. With its switch on X it runs its own gyro mouse, so the only things
// MicroShock does are send it settings, which it saves in its own flash, and show the pie menu when it says so.
namespace JSM::Onboard
{

constexpr size_t CONFIG_SIZE = 44;

// Button numbers the firmware reads. UNUSED means the action has no button.
constexpr uint8_t UNUSED = 255;

// What a flick can do: a keyboard usage, optionally with bit 7 for Win, or one of the mouse buttons
constexpr uint8_t ACTION_WIN = 0x80, ACTION_WIN_TAB = 0xAB, ACTION_MOUSE_BACK = 0xFE, ACTION_MOUSE_FORWARD = 0xFF;
// What else a button can do, in the button map
constexpr uint8_t ACTION_GYRO = 0xE1, ACTION_LEFT = 0xE2, ACTION_RIGHT = 0xE3, ACTION_MIDDLE = 0xE4, ACTION_PIE = 0xE6;
constexpr size_t MAP_SIDE = 24; // button numbers 0 to 23
constexpr size_t SLICE_MODS = MAP_SIDE * 2;          // the slices' modifiers follow the map's 48 entries
constexpr size_t MODS_SIZE = (MAP_SIDE * 2 + 4) / 2; // 26 bytes, 13 with each map half
constexpr uint8_t HOLD_CTRL = 1, HOLD_SHIFT = 2, HOLD_ALT = 4;

constexpr uint8_t STICK_OFF = 0, STICK_SCROLL = 1, STICK_CURSOR = 2;

struct Config
{
	float slowX = 1.65f, slowY = 1.6f, fastX = 3.2f, fastY = 2.5f;
	float thresholdLow = 52.f, thresholdHigh = 64.f;
	float calibration = 40.f, history = 0.45f;
	float scroll = 15.f, deadzone = 2.f, glide = 0.168f;
	int rateHz = 200;
	// What each button does, then what it does while the layer button is held. 0 there falls back to the first.
	std::array<uint8_t, MAP_SIDE * 2> map{};
	uint8_t layerButton = UNUSED;
	bool gyroUnlessHeld = false; // on until a gyro button is held, instead of only while one is
	float angleSnap = 0.f;       // degrees, 0 is off
	bool angleSnapEase = false;
	uint8_t scrollVertical = 1, scrollHorizontal = 2; // 0 off, 1 turn, 2 tilt, 3 roll
	bool scrollInvert = true, scrollInvertHorizontal = true, scrollMomentum = true;
	float flick = 8.f; // degrees to turn while the pie button is held
	uint8_t sliceUp = ACTION_WIN_TAB, sliceRight = ACTION_MOUSE_FORWARD, sliceDown = ACTION_WIN, sliceLeft = ACTION_MOUSE_BACK;
	// Stage 45 firmware on: older firmware ignores these bytes
	float cursorDeadzone = 0.f;               // deg/s, as GYRO_DEADZONE: taken off the cursor's speed
	bool autoCalibrate = false;               // re-measure the gyro's rest whenever the controller is still
	float stillLimit = 1.5f;                  // deg/s: slower than this on every axis counts as still
	// Akymro Stage 6 firmware on (older firmware and Agyro ignore it): what the stick does in Onboard mode
	uint8_t onboardStick = STICK_OFF;
	// Agyro Stage 58 on: the glide's decay in 1/4096 of the speed a tick (before, 1/256, which made every long glide at a
	// fast tick the same), and the coast starting at the peak times this (settings byte 5, in 1/16). Older firmware
	// reads the glide byte on its old scale, so it glides much shorter there.
	bool scrollTune = false;
	float momentumStrength = 1.5f;
	// Agyro Stage 60 on: the calibration buttons Onboard, as a mask of button numbers (settings bytes 8-10), and the
	// calibration's length k (byte 6, 256 << k samples). All held, the controller calibrates itself and saves.
	bool calKeys = false;
	uint32_t calKeysMask = 0;
	uint8_t calKeysK = 1;
	// Agyro Stage 57 on (older firmware ignores it): the modifiers held with each map entry's key, then with each slice's
	// (up, right, down, left), a nibble each: 1 Ctrl, 2 Shift, 4 Alt, 8 Win. An entry with no key presses only these.
	// Sent in the map reports' spare bytes.
	std::array<uint8_t, MODS_SIZE> mods{};
	void SetMods(size_t entry, uint8_t nibble)
	{
		mods[entry / 2] = uint8_t(mods[entry / 2] & (entry & 1 ? 0x0F : 0xF0) | (nibble & 15) << (entry & 1 ? 4 : 0));
	}
};

inline int TickMicroseconds(int rateHz)
{
	return rateHz >= 1000 ? 1000 : rateHz >= 800 ? 1250 : rateHz >= 500 ? 2000 : 4000;
}

// The block the firmware stores. Keep this in step with settings() in patches/stage8/build_stage8.py.
inline std::array<uint8_t, CONFIG_SIZE> Encode(const Config &c)
{
	constexpr double LSB_PER_DPS = 14.2842;
	const int tick = TickMicroseconds(c.rateHz);
	const double dt = tick / 1e6;
	const double half = LSB_PER_DPS / 2;
	const double low = std::clamp<double>(c.thresholdLow, 0, 2000);
	const double span = std::max(std::max<double>(c.thresholdHigh - low, 0) * half, 1.0);
	const double calibration = std::clamp<double>(c.calibration, 0.1, 200);
	const long gain = std::max(std::lround(calibration * dt / LSB_PER_DPS * 32768), 1l);
	const double limit = std::min(std::floor(127.0 * (1 << 23) / gain * 1.08), std::floor(double(0x40000000) / gain));
	const auto sens = [](float value) { return std::lround(std::clamp<double>(value, 0.05, 20) * 256); };
	const long sx0 = sens(c.slowX), sy0 = sens(c.slowY);
	const auto decay = [dt](double seconds, double scale = 256) { return std::clamp<long>(std::lround((1 - std::exp(-dt / seconds)) * scale), 1, 255); };

	std::array<uint8_t, CONFIG_SIZE> out{};
	out[4] = c.layerButton; // the firmware reads which button is the layer from here
	if (c.angleSnap > 0.f)
		out[1] = uint8_t(std::clamp<long>(std::lround(std::tan(std::clamp<double>(c.angleSnap, 0, 45) * 3.14159265358979 / 180) * 256), 1, 255));
	out[2] = uint8_t((c.gyroUnlessHeld ? 1 : 0) | (c.angleSnapEase ? 2 : 0) | (c.autoCalibrate ? 4 : 0) | (c.onboardStick & 3) << 3);
	// The cursor deadzone, in the half units the firmware measures speed in, and the still limit for recalibrating
	out[3] = uint8_t(std::min(std::lround(std::clamp<double>(c.cursorDeadzone, 0, 90) * half), 255l));
	out[7] = uint8_t(std::clamp<long>(std::lround(std::clamp<double>(c.stillLimit, 0, 20) * LSB_PER_DPS), 1, 255));
	if (c.scrollTune)
		out[5] = uint8_t(std::clamp<long>(std::lround(c.momentumStrength * 16), 0, 255));
	if (c.calKeys)
	{
		out[8] = uint8_t(c.calKeysMask), out[9] = uint8_t(c.calKeysMask >> 8), out[10] = uint8_t(c.calKeysMask >> 16);
		out[6] = c.calKeysK;
	}
	const long fields[] = {
		tick,
		std::lround(low * half),
		std::min(std::lround(65536 / span), 65535l),
		sx0,
		std::max(sens(c.fastX) - sx0, 0l), // the firmware's speed ramp only goes up
		sy0,
		std::max(sens(c.fastY) - sy0, 0l),
		gain,
		std::min(long(limit) >> 8, 65535l),
		std::min(std::lround((1 - std::clamp<double>(c.history, 0, 0.95)) * 256), 255l),
		std::lround(std::clamp<double>(c.scroll, 0, 100) * 120 / 90 / LSB_PER_DPS * 256),
		std::lround(std::clamp<double>(c.deadzone, 0, 50) * LSB_PER_DPS),
		decay(0.025),
		decay(0.15),
		decay(std::clamp<double>(c.glide, 0.01, 5), c.scrollTune ? 4096 : 256),
		std::lround(dt * 32768),
	};
	for (size_t i = 0; i < std::size(fields); ++i)
	{
		out[12 + i * 2] = uint8_t(fields[i]);
		out[13 + i * 2] = uint8_t(fields[i] >> 8);
	}
	// The flick menu sits in bytes those fields never reach
	out[11] = uint8_t((c.scrollVertical & 3) | (c.scrollHorizontal & 3) << 2 | (c.scrollInvert ? 0x10 : 0) | (c.scrollMomentum ? 0 : 0x20) | (c.scrollInvertHorizontal ? 0x40 : 0));
	out[31] = uint8_t(std::clamp<long>(std::lround(std::clamp<double>(c.flick, 1, 45) * std::clamp<double>(c.slowX, 0.05, 20) * calibration / 8), 1, 255));
	out[37] = c.sliceUp;
	out[39] = c.sliceRight;
	out[41] = c.sliceDown;
	out[43] = c.sliceLeft;
	return out;
}

// What the controller last streamed in software mode, in the units a gamepad reports
struct Live
{
	int buttons = 0;
	float gyroX = 0.f, gyroY = 0.f, gyroZ = 0.f;
	float accelX = 0.f, accelY = 0.f, accelZ = 0.f;
	// The stick, -1 to 1 with up and right positive. Only an Akymro from its Stage 5 on streams it (its one stick, the left)
	float stickX = 0.f, stickY = 0.f;
};

// Any number of Agyros can be connected at once: over Windows' Bluetooth or USB, or over an outside link such as
// the dongle plug-in. Each has a Device number of its own, never reused while MicroShock runs.
using Device = int;

// Looks for Agyros in the background. stateChanged runs on that thread, whenever one comes or goes.
void Start(std::function<void(bool connected)> stateChanged);
// Whether any Agyro is connected, and which ones
bool Connected();
std::vector<Device> Devices();
bool Connected(Device device);
// What tells this Agyro apart from the others when it connects again, for its controller ID. Empty for an Agyro on
// Windows (as before there was more than one), its Bluetooth address for an Akymro on Windows, "dongle " and its
// address on the dongle.
std::string Serial(Device device);
// How it's connected, in words: "Bluetooth", "USB", "Dongle"
std::string Connection(Device device);
// Which controller it is: "Agyro" (the Q36S) or "Akymro" (the Q36 Pro running the same link). Both speak the same
// protocol; the Pro has a stick where the Q36S has its D-pad.
std::string Model(Device device);
// Two Akymros as one controller, like a pair of Joy-Cons: the left one gives the D-pad, L, ZL, Minus, L3 and the left
// stick, the right one the face buttons, R, ZR, Plus, Home, R3, and its stick as the right stick. By serial (its
// Bluetooth address): JS_SPLIT_TYPE_LEFT, _RIGHT or _FULL (the whole controller, the default). Takes effect when
// controllers reconnect.
void SetPairSide(const std::string &serial, int splitType);
int PairSide(Device device);
// While Agyro's firmware is being updated nothing is sent to any of them
void Pause(bool paused);
// Software: buttons and gyro come to MicroShock. Onboard: the controller is its own mouse, and it goes back
// to that by itself if MicroShock closes. For every Agyro.
void SetSoftware(bool software);
Live GetLive(Device device);
// The controller's battery, 0 to 100, or -1 if not known
int BatteryPercent(Device device);
// Saves on the controller, on a background thread. done runs on that thread.
void Send(Device device, const Config &config, std::function<void(bool ok)> done);
// Has the controller measure its gyro at rest and keep the result in its own memory. done runs on a background
// thread once it has had time to finish.
// Calibrate for 256 << lengthK ticks (Akymro Stage 7C reads lengthK, 0-4; older firmware ignores it and takes 256).
// waitMs is how long the controller needs, then its save.
void Calibrate(Device device, int lengthK, int waitMs, std::function<void(bool ok)> done);

// Another way to an Agyro than Windows' HID, such as the dongle plug-in. Reports are whole, report ID first:
// settings are 1 + CONFIG_SIZE bytes.
struct ExternalLink
{
	std::function<bool(const uint8_t *report, size_t size)> setFeature;
	std::function<bool(uint8_t *report, size_t size, unsigned timeoutMs)> getFeature;
	std::string serial;     // as Serial() gives it: the same each time this Agyro comes
	std::string connection; // as Connection() gives it
	std::string model;      // as Model() gives it; empty means Agyro
};
Device AttachExternal(ExternalLink link);
void DetachExternal(Device device);
// An input report that came over that link, report ID first
void ExternalInput(Device device, const uint8_t *report, size_t size);

} // namespace JSM::Onboard
