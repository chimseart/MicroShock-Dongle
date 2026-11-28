# The Claw's built-in Intel Bluetooth: findings (2026-11-25)

## What it is

USB `8087:0037`, Windows driver `ibtusb` 24.70.0.4 (oem539.inf), service BTHUSB. Windows' Intel driver keeps the
chip's answer to Intel's Read Version command (0xFC05 0xFF) in the registry, `HKLM\SYSTEM\CurrentControlSet\Enum\
USB\VID_8087&PID_0037\<instance>\Device Parameters\FWVersion`: a whole Command Complete event (`0e 9f 01 05 fc 00`
then TLVs). Decoded:

| TLV | Raw | Meaning |
|---|---|---|
| 0x10 CNVI | 0x01080900 | → 0x0190 (Bumble/Linux repacking) |
| 0x11 CNVR | 0x02001910 | → 0x0291 |
| 0x12 hardware info | 0x001E3700 | platform 0x37, **variant 0x1E: BlazarI** (Linux btintel: "BlazarI (Bzr)") |
| 0x16 / 0x17 / 0x18 | 0 / 8087 / 0037 | revision, USB IDs |
| 0x1C mode | 3 | operational (Windows' driver loaded its firmware) |
| 0x1D timestamp | 0x1D 0x1A | firmware week 29, 2026 |
| 0x2A / 0x2B | 1 / 1 | OTP lock, API lock |
| 0x50 | "usb" | firmware ID: the `-usb` image |

So it's Intel's integrated BlazarI (Core Ultra 200V, Lunar Lake). Address 6C:8C:A0:F1:5E:01 (BdAddress, low byte
first). Its Microsoft vendor extension opcode is 0xFC1E.

## Firmware

- Windows: inside `ibtusb.sys` (8 MB), no separate files. Not usable: extracting it would mean taking apart Intel's
  driver.
- Linux firmware has the matching files: `intel/ibt-0190-0291-iml.sfi` (first stage), `ibt-0190-0291-usb.sfi` and
  `ibt-0190-0291-usb.ddc`. Intel's licence (`LICENCE.ibt_firmware`) allows redistribution in binary form without
  modification; its patent grant covers use with an OSI-licensed operating system, which Windows isn't. **Needs a
  decision before shipping it on Windows.**

## Loading it

- Bumble's `bumble/drivers/intel.py` (Apache 2.0) does the single-stage load: Read Version TLV, secure send (0xFC09)
  of CSS header (type 0x00), PKI (0x03), signature (0x02), then the command stream (0x01) in 4-byte-aligned pieces,
  wait for vendor event 0x06, Intel reset 0xFC01 with the boot address, wait for vendor event 0x02, then the DDC
  records with 0xFC8B. It supports variants 0x17, 0x19, 0x1C only (USB 8087:0032/0033/0036), **not 0x1E**.
- BlazarI (variant ≥ 0x1E) loads in two stages in Linux: an IML image (`-iml.sfi`) from the bootloader to an
  "intermediate" mode, then the `-usb.sfi` firmware. Linux's btintel.c is GPL, so it can be read for behaviour but
  not copied.

## What happened when we tried (2026-11-25)

1. `JoyShockMapper-dongle-driver install --device USB\VID_8087&PID_0037\5&17FBE650&0&6` (UAC): the registry switched to
   WinUSB ("WinUsb Device", class USBDevice) and the tool said done. But Windows' Bluetooth had the chip open, so
   `DiInstallDevice` only scheduled the change for the next restart: the loaded stack stayed `BTHUSB` over Intel's
   `ibtusb` filter. The tool ignored that "restart needed" flag; it now reports it (exit code 5).
2. The helper (with the chip added as "experimental, no firmware loading") failed at `WinUsb_Initialize`, error 50.
3. `pnputil /restart-device` (UAC) was refused, also error 50: Windows won't stop its own Bluetooth adapter.
4. Restored with `pnputil /add-driver C:\Windows\INF\oem539.inf /install` (UAC): Service BTHUSB, LowerFilters
   ibtusb, class Bluetooth, Windows Bluetooth running throughout. pnputil asks for a restart (3010) only for the round
   trip; the registry now matches what has been running.

**Conclusion:** the chip can only change driver across a PC restart, and after a restart nothing loads its firmware
(Intel's Windows driver does that), so it would come up in its bootloader. The "run on Windows' firmware" shortcut
doesn't exist. Using the Intel chip needs, all of: BlazarI's two-stage firmware loading in our stack, the Linux
firmware files (licence question above), and a restart each way, with no Windows Bluetooth while it's ours. Whether
it then beats the Realtek's ~250/s for the Agyro is still unknown.

## The loader (2026-11-25)

`src/intel.c` loads Intel's unmodified files (`firmware\intel\ibt-0190-0291-iml.sfi`, `-usb.sfi`, `-usb.ddc`,
downloaded from gitlab.com/kernel-firmware/linux-firmware with `LICENCE.ibt_firmware`). Checked offline: both files
have the RSA + ECDSA headers expected, and the command stream walks exactly to the end of each file (IML: 230 runs,
boot address 0x30098800; firmware: 3,494 runs, boot address 0x10000800). Not yet run on the chip.

## First run on the chip (after the restart, 2026-11-25 19:16)

- The chip came up on WinUSB in its bootloader (mode 1, variant 0x1E, ECDSA secure boot).
- **First stage worked:** `ibt-0190-0291-iml.sfi` sent in 233 pieces, accepted (vendor event 0x06), booted
  (vendor event 0x02); the chip then reported mode 2 (intermediate) and firmware ID "usb".
- **Main firmware stalled:** `ibt-0190-0291-usb.sfi` piece 1 (CSS header) answered, piece 2 (public key) not answered
  within the stack's 3 s command timeout. Linux allows 10 s for these; the stack now does too while loading.
- After that the chip answered nothing but an Intel Reset (status 0x12, invalid parameters), ignored HCI Reset, Read
  Version and a fresh start of the download, even after `pnputil /restart-device` (that doesn't power it down). A PC
  restart is what brings it back to its bootloader.
- Changes since: no HCI Reset before Read Version for Intel (the intermediate stage ignores it), boot mode on from
  the first command, 10 s per answer, timing logged for the first pieces, `JSM_INTEL_RESUME` for testing.

## Second run, and where it was left (2026-11-25 19:22, stopped at the user's call)

- Same result with 10 s per answer: first stage sent (233 pieces, each answered in under 1 ms), accepted, booted;
  version read again (mode 2, "usb"); main firmware piece 1 answered in 16 ms; piece 2 (public key) never answered.
  So it isn't a timeout.
- **Most likely cause**, from Linux's btintel.c `btintel_bootloader_setup_tlv()`: after booting the first stage and
  reading the version, Linux calls `btintel_set_dsbr()`, which for BlazarI (BZRI/BZRIW) **in the IML stage with
  CNVi step B0** sends vendor command **0xFC0A {enable, dsbr}** and treats a failure as fatal. jsmbt doesn't send
  it. Everything else matches Linux: same Secure Send pieces and offsets, bulk OUT for 0xFC09 in both stages,
  events on bulk IN, sbe_type taken from the post-IML version read. The DSBR value's meaning and how Linux works it
  out (ACPI) weren't read; that's the next thing to look at.
- Linux also tries `intel/unlocker.sfi` before the first stage on BZRI when the API lock is set; absent files are
  skipped, so it's unlikely to matter.
- A chip left mid-download ignores everything until the PC restarts; `pnputil /restart-device` doesn't clear it.
- **Stopped here.** Windows' Intel driver was reinstalled live (`pnputil /add-driver oem539.inf /install`, no
  restart needed this time): BTHUSB over ibtusb, the chip operational again, Windows Bluetooth devices back.
- The helper keeps the Intel entry (only with `--device`), `src/intel.c`, and `JSM_INTEL_RESUME` for a later try.

## Running the test, and undoing it

1. `build\Release\JoyShockMapper-dongle-driver.exe install --device "USB\VID_8087&PID_0037\5&17FBE650&0&6"` (UAC;
   exit code 5 = after a restart).
2. Restart the PC. Windows has no Bluetooth from now until step 5.
3. `build\Release\JoyShockMapper-dongle.exe --device "USB\VID_8087&PID_0037\5&17FBE650&0&6"`: the log is
   `build\Release\data\logs\helper-5_17FBE650_0_6.log`.
4. Pair the Agyro (scan, connect), then `sniff 4 4 2 0`, `sniff 2 2 1 0`, `qos 1250` with heartbeats running.
5. **To give Windows its Bluetooth back** (any time, from an administrator PowerShell):
   `pnputil /add-driver C:\Windows\INF\oem539.inf /install`
   then restart if it says so. By hand: Device Manager > Universal Serial Bus devices > WinUsb Device > Update driver
   > Browse > Let me pick > Bluetooth > Intel(R) Wireless Bluetooth(R).

## The cheap experiment (as planned, before trying)

Switching the driver may not reset the chip. If the chip is still operational (mode 3) on WinUSB, the stack can run
on the firmware Windows loaded, with no loading code at all, long enough to measure what matters: whether this chip
accepts sniff below 6 slots or `HCI_QoS_Setup` (the UB600's Realtek refuses both, capping the Agyro at ~250/s).
If the chip comes up in the bootloader instead, restoring Windows' driver reloads it.

While the chip is on WinUSB, Windows has no Bluetooth (Wi-Fi is a separate device and unaffected). The Agyro's
pairing is per adapter, so it pairs again on the Intel chip for the test.
