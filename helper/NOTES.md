# Notes: replacing BTstack in the dongle helper

## Findings (2026-11-25)

**Bumble (Python, Apache 2.0) was looked at first and set aside, in favour of our own C stack:**
- Python isn't on this PC. A PyInstaller helper would be roughly 15–30 MB with a slower start, against 0.25–0.5 MB.
- Bumble's Realtek driver (`bumble/drivers/rtk.py`) reads only the v1 "Realtech" patch format. The UB600's firmware
  is v2 "RTBTCore", so Bumble couldn't start a UB600 as it stands.
- Its transport, Classic HID host and the rest weren't needed: the helper only needs a small part of a stack.

**Own stack, C:** the same MSVC toolchain as MicroShock, no new installs. Rust isn't installed. The core is
platform-free, so macOS, Linux and Android need only a transport (libusb, or Android's USB host API plus
`libusb_wrap_sys_device`) and their own `main`.

**Licence:** BTstack's public licence is non-commercial only. jsmbt has no BTstack code. The Realtek v1 format follows
Bumble (Apache 2.0, noted in `realtek.c` and `bt.h`); v2 was written from the file layout. The Joy-Con 2 protocol
(command bytes, pairing keys, UUIDs) is the same as the BTstack helper's, from ndeadly's research and SDL.

**Zadig in the plugin:** libwdi (Zadig's library) needs the WDK to build, and installs a self-signed root
certificate. The driver tool instead binds the inbox, Microsoft-signed `winusb.inf` to the dongle (as Device
Manager's "Let me pick" does), so there's no certificate and no GPL code. **Untested:** whether
`SetupDiBuildDriverInfoList(SPDIT_CLASSDRIVER)` lists "WinUsb Device" once the dongle's class is changed to USBDevice
is the one step to watch. If it doesn't, the fallback is an INF of our own with `Include=winusb.inf`, signed by
a catalog we make (what libwdi does).

## Checked

- Builds with VS 2022 Build Tools, /W4, no warnings.
- Firmware parser on both real files (`fwtest`): MA550H v1 → chip ID 2, 29124 bytes; UB600 v2 → eco 2, 29156 bytes.
  Both start `fc 63 07 62 06 d1 05 d0`, and the UB600 patch ends `e5 4b fb 2a`: subversion 0x4be5, revision 0x2afb,
  exactly what BTstack's log shows on the patched UB600.

## Checked on hardware (UB600 37AD:0600, 2026-11-25)

- WinUSB open: events 0x81 (16-byte packets), ACL in 0x82 (64), out 0x02.
- Cold start: chip on ROM (subversion 0x8761, revision 0x000b), ROM version 1, v2 patch of 29156 bytes downloaded
  in 116 fragments in ~145 ms; then subversion 0x4be5, revision 0x2afb, as under BTstack. Address E4:43:CF:8D:F7:3A.
- Warm start (patch still in the chip): detected and skipped.
- LE buffers 8 x 135 bytes. Scanning: ~50–60 advertisements a second heard; LE HID keyboards reported as `@found`;
  a woken Joy-Con 2 (R) recognised and reported (`@found ...|Joy-Con 2 (R) (paired elsewhere)`).
- `quit`: clean, exit code 0. `@` lines come through a pipe as MicroShock reads them.

- **Joy-Con 2 (R) pairing** (`jc2-connect`, Joy-Con in sync mode): connected at 7.5 ms, MTU 512, data length 251
  both ways, characteristics found, the 6 calibration blocks read (same bytes as under BTstack), console pairing
  written, `@paired` + `@jc2-open ...|2066|1` 0.85 s after connecting.
- **Streaming: 132–134 reports/s, steady** (the 7.5 ms ceiling), against 87–134/s on BTstack with the same dongle.
  7,556 reports in the first 60 s, 11,293 in 86 s on the second run.
- **Reconnect on wake**: a button press → it advertises "paired with E4:43:CF:8D:F7:3A (this dongle)" → connected
  and streaming in ~1 s, without being asked.
- The Joy-Con had been paired to another host before the test ("paired elsewhere"); that was real, not a bug.
- One drop with reason 0x08 (supervision timeout) exactly 60 s after pairing in sync mode; not seen on the 86 s
  reconnect run. Probably the Joy-Con leaving sync mode; worth watching.

## Classic HID (written 2026-11-25)

`src/classic.c` (stack): connections in and out (we become central on incoming ones), SSP "Just Works" with link keys
kept by the helper, authentication + encryption on every link (a link not encrypted in 8 s is dropped; "key
missing" drops our key so the next connection pairs again), L2CAP basic mode (connection with "pending" until
encrypted, configuration with MTU 1024, disconnection, information, echo).
`src/hid.c` (helper): `controllers.c` ported: same `@hid-open/-failed/-closed`, `@descriptor`, `@in`, `@name`,
`@setf/@getf`, `@stats`, `@paired/@forgot`; same commands including `sniff`; same Agyro fast/safe sniff tuning,
1 s settings timeouts (3 in a row restart the connection), kept descriptors in `data\controllers\<addr>.bin`, the
"no kept descriptor: turn its channels down and call it back for SDP" behaviour. Its own SDP client reads the HID
descriptor (attribute 0x0206); a tiny SDP server answers "no services". `inject.c` copied unchanged.
Link keys: `data\pairings\<dongle>.keys` (text), beside BTstack's `.tlv` which is left alone (both dongles' `.tlv`
files hold no keys today, so nothing to import). The scan runs a Classic inquiry with names, as before.

Checked on the UB600: all Classic settings accepted, Classic buffers 6 x 1021 bytes, inquiry runs and ends the
scan, LE unaffected.

**Agyro on the UB600 (2026-11-25):**
- Found by the scan (`@found 83:25:06:36:1C:0F|classic|-52|Agyro`), paired by `connect`: SDP descriptor (258 bytes)
  → SSP Just Works (key type 4) → encrypted → `@hid-open ...|0` 1.3 s after the command, `@name ...|Agyro`.
- Reconnect on wake: it calls the dongle, kept key, encrypted, channels taken with the kept descriptor,
  `@hid-open ...|1`, fast sniff (12 → 6 slots, 2 attempts) — all within 0.4 s.
- Onboard mode: mouse reports played into Windows (none printed), up to 243/s while moving.
- Software mode (MicroShock's heartbeat `setf 9 fe` + 43 zero bytes every 200 ms): 151/151 heartbeats answered
  `@setf 0`; `@in 09...` gyro reports at a steady **241–246/s** (250/s just after the heartbeats stopped); `getf 9`
  answered with the 44-byte settings block. BTstack measured 261/s on an MA550H.
- Two things learnt: the chip refuses to page during an inquiry (0x0C), so `connect` now cancels the scan's
  inquiry; and the Agyro hangs up if authentication comes before SDP, so security is now on demand (as BTstack): SDP
  first, pairing when the HID channels open. Secure Connections host support is on, as in BTstack; the Agyro still
  pairs with P-192 (key type 4).

## Several controllers per dongle, and automatic dongle selection (asked 2026-11-25)

The user's design: a new controller goes to the next target in turn, dongle 1, dongle 2, …, then Windows
Bluetooth, then back to dongle 1 for a second controller there, and so on. MicroShock pairs through Windows itself
when a controller's turn lands on Windows Bluetooth. Controllers may share a dongle. It applies to every kind
(Joy-Con 2, Agyro, DualSense).

**Helper side (done, builds; not yet tried on hardware):** `hid.c` now holds up to 4 Classic controllers.
- Protocol 1 (default) is the old behaviour: one Classic controller, lines without addresses.
- After `protocol 2` (answered `@protocol 2`), several at once and every Classic line names its controller:
  `@in <addr> <hex>`, `@descriptor <addr>|<hex>`, `@setf <addr>|<status>`, `@getf <addr>|<status> <hex>`,
  `@stats <addr>|…`, `@hid-failed <addr>|busy|full`. Commands take an optional address after the word:
  `setf <addr> <id> <hex>`, `getf <addr> <id>`, `out <addr> <id> <hex>`, `sniff <addr> …`, `qos <addr> …`,
  `disconnect <addr>`.
- Calls go out one at a time (queued); incoming calls are taken while a slot is free.
- Radio sharing between Agyros: one alone 6 slots / 2 attempts, two at 6/1 each, three or more 12/1, re-tuned as
  controllers come and go. Joy-Con 2 were already several per dongle (up to 4).

**MicroShock side (to do, in `JoyShockMapper-akymro3\JoyShockMapper\src\win32\DonglePlugin.cpp` and the dialog):**
1. Send `protocol 2` to each helper at start; parse the address-carrying lines; track several Classic controllers
   per helper (today `said.connected` is one address).
2. Targets in order: the running helpers (dongles) in a fixed order, then Windows Bluetooth. A load count per
   target: its connected + paired-and-expected controllers.
3. Pair: one scan, then the new controller goes to the target with the lowest count, ties broken by order (so it
   fills dongle 1, dongle 2, …, Windows Bluetooth, then wraps). Dongle: `connect <addr>` (Classic) or
   `jc2-connect <addr>` (Joy-Con 2) on that helper; neither needs that helper to have seen the scan.
4. Windows Bluetooth: pair through WinRT (`DeviceInformation.Pairing.Custom.PairAsync`, accepting
   `ConfirmOnly`), from `BluetoothDevice.FromBluetoothAddressAsync` for Classic, `BluetoothLEDevice` for Joy-Con 2.
5. Wait until the DualSense session's changes to `DonglePlugin.cpp` are in, so two sessions don't edit it at once.

## Not checked yet

- Rumble (`jc2-out`): not sent during the tests.
- Joy-Con 2 (L), a pair at once, Pro Controller 2 / GameCube; `forget`, `disconnect`; unplug while running.
- MA550H (v1 firmware path): parser checked offline only.
- Running under MicroShock (only by hand through a pipe so far).
- The driver tool's install and restore.

## Left to do

1. **Hardware test** of the helper with a UB600 and an MA550H: start-up, scan, pair a fresh Joy-Con 2, reconnect a
   paired one, report rate (expect ~120/s, as BTstack), rumble (`jc2-out`), quit, unplug while running.
2. **Driver tool test** on a dongle that's on its vendor driver: install, then restore.
3. **Classic HID still to try**: a DualSense (output report 0x31 via `out`), Agyro reconnect without a kept
   descriptor (the call-back path), Agyro keyboard/media reports in Onboard mode, `forget`.
   Also: the helper keeps running when its standard input closes (as the BTstack one does; MicroShock's job object
   ends it). Quitting on end of input would be safer for runs by hand.
4. **Classic report rate: tried, the RTL8761B is the limit** (Agyro, Software mode, UB600, 2026-11-25):
   - sniff 6 slots / 2 attempts: 241–250/s (the 6-slot ceiling is ~267).
   - sniff 4/4/2, 4/4/1, 2/2/1: refused by the dongle's own chip (Command Status 0x12, invalid parameters) before
     the Agyro is asked; the helper falls back to 12 slots (~108/s), and `sniff 6 6 2 0` restores ~245/s.
   - Active mode with `HCI_QoS_Setup` (new `qos <latency us>` command; `qos 0` goes back): the chip answers 0x27,
     "QoS not supported", for 2500, 1250 and 625 us; active mode stays at its default poll, ~35/s.
   - The Agyro was never the limit: it filled every 6-slot anchor. Going faster needs a controller that accepts
     shorter sniff intervals or QoS (another chip; untested).
   - The Claw's built-in Intel BlazarI was tried as that other chip: its firmware's first stage loads with
     `src/intel.c`, the main firmware stalls (likely a missing 0xFC0A "DSBR" step). Stopped there by choice; see
     INTEL.md. Windows Bluetooth restored.
5. **MicroShock side** (not touched here): a "Set up" button in the Dongle dialog that runs the driver tool, and,
   once Classic is in, swapping the helper in `plugins\JoyShockMapper-dongle`.
6. Smaller: stop the background listen scan while a Joy-Con streams (fewer missed reports), `JSM_DONGLE_DEBUG=1` HCI
   dump, several dongles at once (one helper each already works by `--device`).
