# JoyShockMapper dongle helper on jsmbt (own Bluetooth stack)

A drop-in replacement for `JoyShockMapper-dongle.exe` (the BTstack helper), with a small Bluetooth host stack of
its own instead of BTstack, written for the Realtek RTL8761B dongles it supports (UB600, MA550H and the like). Same
command line (`--device <USB instance ID>`), same `@` lines on standard output, same commands on standard input,
same `data\` folders. The same single-instance mutex and named events, so it and the BTstack helper can never run the
same dongle at once.

**Status (2026-11-25): works on a UB600 with a Joy-Con 2 (R): firmware load, pairing, reconnect on wake, streaming
at a steady 132–134 reports/s; and with an Agyro over Classic: pairing, reconnect on wake, Onboard and Software
mode at 241–246 reports/s. See NOTES.md for what's tested.**

## Why

BTstack's licence allows personal, non-commercial use only. This stack is ours: no licence fee, no BTstack code. One
piece follows Google's Bumble (Apache 2.0): the Realtek "Realtech" patch format, as in `bumble/drivers/rtk.py`.

## What it does now

| Part | File | State |
|---|---|---|
| WinUSB transport | `src/usb_win.c` | Written. 8 reads queued per IN pipe, packets put back together by their HCI headers |
| HCI core | `src/hci.c` | Written. One command at a time, ACL flow control, L2CAP reassembly |
| Realtek firmware | `src/realtek.c` | Written and checked offline: v1 "Realtech" (MA550H) and v2 "RTBTCore" (UB600) both give the right 29 KB patch |
| LE: scan, connect, L2CAP LE, ATT plumbing | `src/le.c` | Written. Answers the peer's ATT requests, accepts parameter updates, refuses SMP |
| Joy-Con 2 / Pro Controller 2 / GameCube (Switch 2) | `src/joycon2.c` | Ported from the BTstack helper: same `@jc2-*` lines, same `joycon2-<dongle>.txt` files. Tested with a Joy-Con 2 (R) |
| Helper shell | `src/main.c` | Ported: dongle detection, firmware copy, `data\`, log, stdin commands, scan, single instance |
| WinUSB switch (replaces Zadig) | `tools/driver.c` | Written, not run (it changes a driver: needs your OK and a dongle) |
| Classic: links, pairing, encryption, L2CAP | `src/classic.c` | Written. Settings checked on the UB600 |
| Classic HID host (Agyro, DualSense) | `src/hid.c`, `src/inject.c` | Ported from `controllers.c`, with its own SDP client. Tested with an Agyro: pairing, reconnect on wake, Onboard and Software mode (241–246 reports/s). DualSense not tried |

`src/hci.c`, `src/realtek.c` and `src/le.c` make no operating system calls: macOS, Linux or Android need only a new
transport (`usb_*.c`: libusb, or Android's USB host API) and a new `main`.

## Build

```powershell
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -S . -B build -G "Visual Studio 17 2022" -A x64
```
```powershell
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" --build build --config Release
```

Out: `build\Release\JoyShockMapper-dongle.exe` (246 KB, static C runtime), `JoyShockMapper-dongle-driver.exe`
(182 KB), `fwtest.exe` (checks a firmware file: `fwtest <rtl8761bu_fw> 1`).

## The driver switch (Zadig's job, in the plugin)

`JoyShockMapper-dongle-driver.exe` binds Windows' own Microsoft-signed `winusb.inf` ("WinUsb Device") to the dongle,
as Device Manager's *Update driver > Browse > Let me pick > Universal Serial Bus devices > WinUsb Device* does. No
Zadig, no driver files of our own, no self-signed certificate in the Trusted Root store (Zadig/libwdi add one), and
nothing GPL to ship. One UAC prompt.

    JoyShockMapper-dongle-driver list                      @driver <id>|<dongle>|<VID:PID>|<service>
    JoyShockMapper-dongle-driver install [--device <id>]   to WinUSB (UAC once)
    JoyShockMapper-dongle-driver restore [--device <id>]   back to the dongle's own driver

Exit codes: 0 done, 2 no supported dongle, 3 failed, 4 UAC refused. The vendor driver still has to have been
installed once (the firmware comes from it), as now.

## Trying it by hand

With MicroShock's own dongle helper stopped (Dongle dialog > Stop), in a terminal:

```powershell
cd C:\ClaudeCode\JoyShockMapper-dongle-stack\build\Release; .\JoyShockMapper-dongle.exe
```

Expect `@dongle`, `@firmware`, `@chip ... subversion=0x4be5`, `@address`, `@state ready`, then `@paired` lines. Type
`scan`, or wake a paired Joy-Con 2: `@jc2-open`, `@jc2-mem` x6, then `@jc2-in` lines and `@jc2-stats` each second.
`quit` to stop. Its log is `data\logs\helper.log` next to it.

Its `data\` is its own (next to the exe), so it starts with no paired Joy-Cons: copy
`data\controllers\joycon2-<dongle address>.txt` from MicroShock's plugin folder to have it reconnect them, or pair
again (`jc2-connect <address>` after a `scan`).
