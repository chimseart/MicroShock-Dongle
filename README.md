# MicroShock Dongle

MicroShock Dongle is part of a small plugin of MicroShock (mapper).
<img width="1442" height="843" alt="Screenshot 2026-11-28 214303" src="https://github.com/user-attachments/assets/023a29a4-7fd1-41a1-827d-0576ab513713" />
What it does, the same way MicroShock's dongle window does:
- **Bluetooth adapters**: Use as dongle switches a USB Bluetooth adapter to WinUSB (one administrator prompt); Remove gives
  the chosen dongle back to Windows' Bluetooth. The PC's own Bluetooth needs a second click.
- **Start / Stop** a dongle's helper, **Find controllers**, **Pair / Connect / Disconnect / Forget**, live rates and link
  details, the chosen dongle's chip and firmware.
- **Start the dongles with this program**.
- **Settings**: Start with Windows (your user's Run key), Start minimized, and Close to the tray, which keeps the
  dongles running; the tray icon's menu has Show and Quit. Starting it again while it runs shows the one running.
- **Show controllers to Windows and games** (Settings, on by default): a controller on a dongle becomes a virtual USB
  controller of the same kind (`src/VirtualPads.cpp`, a USB/IP server based on MicroShock's, plugged in with
  usbip-win2's `usbip.exe`; no VIIPER):
  - DualSense, DualSense Edge: reports passed on, rumble and lights sent back, its own calibration and firmware info.
  - Joy-Con (L), Joy-Con (R), Pro Controller: Nintendo's USB handshake answered here, its commands relayed to the real
    one (which answers with its own calibration). Commands that would end its link, change its pairing or erase its
    flash are answered here and not sent.
  - Joy-Con 2 (L, R): shown as a Joy-Con (L, R) of the first Switch, which Steam and SDL take every button of (SL and
    SR too) and SDL reaches without libusb. Its input is made into the Joy-Con's report (same button bits, same 12-bit
    sticks, motion turned into the Joy-Con's axes and units, its gyro bias taken off), the Joy-Con's commands are
    answered here with a flash made from its own calibration, and rumble goes back to it. Its C button and mouse
    sensor have no place on a Joy-Con.
  - Pro Controller 2, GameCube controller: input passed on, rumble sent back. Their USB command
    channel is answered here (the helper has set them up already), flash reads from the calibration the helper read.
    It asks Windows for WinUSB itself, no Zadig. SDL reaches Switch 2 controllers on Windows only through libusb, so
    a game's SDL without it doesn't list them; Steam is what this is for.
- `MicroShockDongle.exe --virtual-test [seconds]` plugs in one of each, idle, with no dongle, and writes
  `virtual-test.log`: for checking that Windows takes them.
- **About**, in tabs: About (what it does), Credits (design Chimse: GitHub, Ko-fi; code Claude; Slint, SDL, usbip-win2,
  Zadig; the Slint badge), Info (version, Windows, renderer, helper, usbip-win2) and License (MIT, `LICENSE.md`, and the parts under their own licences). Its panel is `ui/about.slint.part`.

Its icon is MicroShock's dongle plug-in tile (the rail's "BT"), drawn by `make_icon.ps1` into `app.ico` and
`ui/icon.png`. The helper is the one in `plugins\JoyShockMapper-dongle` next to the exe.

What it doesn't: read controllers. An Agyro or Akymro works on its own as a mouse and keyboard (the helper types what it
sends). A DualSense, Joy-Con or Switch 2 controller connects and shows its rate, but its buttons and motion need
MicroShock.

Settings go in `MicroShockDongle.ini` next to the exe. The helper keeps its pairings in
`plugins\JoyShockMapper-dongle\data`, its own, apart from MicroShock's. A dongle runs in one program at a time: stop it
in MicroShock first (or close MicroShock) to run it here, and the other way round.

Like MicroShock it draws with Slint's software renderer (about 27 MB; the GPU renderer loads the graphics driver into
the program and takes far more). `SLINT_BACKEND` set beforehand still picks another.

The look comes from MicroShock's `MapperWindow.ini` (colour style, light or dark, its colours and shape): next to this
program, then the folder above, then `C:\Program Files\MicroShock`, or `microshock_folder=` in `MicroShockDongle.ini`.

## Building

Everything it needs is in this repository. Install Visual Studio 2022 (Desktop development with C++), CMake 3.21 or
newer, and Slint 1.18 for C++ (from slint.dev's releases; put it in `%LOCALAPPDATA%\JSM-build-tools\slint-1.18.1` or
pass `-DCMAKE_PREFIX_PATH=<its folder>`).

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --target MicroShockDongle
```

`build\Release` then holds `MicroShockDongle.exe`, `slint_cpp.dll`, the font licence, and
`plugins\JoyShockMapper-dongle\` with the helper and its driver tool: copy the folder anywhere. The virtual
controllers need [usbip-win2](https://github.com/vadimgrn/usbip-win2/releases) installed.

What's where:

- `src/main.cpp`: the window's logic (MicroShock's dongle window without the PC's own Bluetooth), Settings, tray,
  About.
- `src/VirtualPads.cpp`: the virtual USB controllers and their USB/IP server.
- `src/stubs.cpp`: the plug-in's hand-offs to MicroShock this program has no use for.
- `src/plugin/`: MicroShock's dongle plug-in (`DonglePlugin.cpp` and the headers it and the hand-offs use), copied
  from MicroShock unchanged.
- `helper/`: the dongle helper (its own Bluetooth stack, `JoyShockMapper-dongle.exe`) and the driver tool
  (`JoyShockMapper-dongle-driver.exe`), with Intel's Bluetooth firmware under its own licence
  (`helper/firmware/intel/LICENCE.ibt_firmware`). See `helper/README.md`.
- `ui/dongle.slint`: the window, generated by `make_ui.py` from MicroShock's `ui/mapper.slint` (its Theme, the widgets
  the dongle window uses, the dongle window), plus `ui/about.slint.part`. To regenerate it, MicroShock's source must
  be next to this folder (or its path given): `py -I make_ui.py [MicroShock's JoyShockMapper folder]`.
- `make_icon.ps1`: draws `app.ico` and `ui/icon.png`.
