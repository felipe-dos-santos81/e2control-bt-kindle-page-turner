# E2 Control: how update mode is entered

Status: static analysis only (2026-11-10). **Nothing here is confirmed on the device.** Sources: the vendor's Windows updater, the five stock firmware images, the Jieli SDK, and hlyflash's source. The analysis was done on the stock images, not on a dump of the owner's unit.

This is a short summary. A longer write-up was not produced.

## Findings

1. **Entry command.** The vendor updater sends one JSON command, `{"o":"JUMPBOOT"}`, over the USB serial port (`4c4a:4155`, 460800 baud). It then starts its flasher, `UbootHid.exe`.
2. **What the stock app does.** The app's USB serial handler writes a tag in RAM and resets the chip. This is the same in all five stock variants.
3. **What does the flashing.** After the reset, code in the boot area (`uboot.boot`, identical in all five variants) runs a USB HID updater. This is the device `UbootHid.exe` talks to.
4. **hlyflash does not apply as-is.** `hlyflash probe --enter-boot` uses a USB mass-storage command. The E2 has no mass-storage interface.
5. **ROM download mode.** The chip's mask ROM has its own USB download mode. A Jieli forced-download tool starts it. It is also reported to start when the flash does not boot. It needs the SDK's `bd19loader.bin`.

## What this means

- Entry into update mode is **firmware-assisted**: the app must handle the command. A custom app that does not handle it cannot be updated again over USB by this route.
- The HID updater is in the boot area. A flash that replaces only the app (as `tools/jlimg.py pack` does) keeps it.
- So the custom firmware must keep the USB serial device and the `JUMPBOOT` command. This is plan Task 10, and it is required.
- ROM download mode is the last line of defense. It needs extra hardware and is untested here.

## Observed on the device (2026-11-10)

Read-only `get` queries over `/dev/cu.usbmodem1301` at 460800 baud, with the stock firmware running. No other command was sent.

| Query | Reply |
|---|---|
| `{"o":"get","t":"model"}` | `{"o":"getresult","t":"model","v":"JL_BT"}` |
| `{"o":"get","t":"firmware"}` | `{"o":"getresult","t":"firmware","v":"V0.04"}` |
| `{"o":"get","t":"mac"}` | `{"o":"getresult","t":"mac","v":"20-BE-95-A2-28-A0"}` |
| `{"o":"get","t":"battery"}` | `{"o":"getresult","t":"battery","v":"100"}` |

- The serial protocol works as described: JSON at 460800 baud. The port is silent until queried.
- The MAC equals the Bluetooth address seen over BLE.
- `V0.04` does not identify the variant: all five stock images contain the string `V0.04`.

### Update command on the stock firmware (2026-11-10, with the owner's go-ahead)

- The first command after the serial port is opened gets no reply (also true for `get`). A `JUMPBOOT` sent as the first command did nothing; the app kept answering `get` queries.
- After two warm-up `get` queries, `{"o":"JUMPBOOT"}` took effect at once: the serial port disappeared ("Device not configured") and the device came back as a **USB HID device**: still `4c4a:4155` "USB Composite Device" (Jieli Technology), one interface of class 3 (HID), vendor usage page `0xFF00`, usage 1. No serial port.
- So the boot code does act on the stock app's reset: the last inferred link of the update entry is now observed. This is the device the vendor's `UbootHid.exe` talks to.
- Nothing was sent to the device in update mode.

Leaving update mode (observed, same day):

- After the owner's first re-plug of the cable, the device enumerated again as the HID updater. No serial port.
- After a second re-plug, it came back as the normal firmware: serial port `/dev/cu.usbmodem1301`, and the four `get` queries gave the same replies as before (`JL_BT`, `V0.04`, same MAC, battery 100).
- So a visit to update mode with nothing sent does not change the firmware, and the device leaves update mode without a host tool.
- Unknown: what made the difference between the two re-plugs (time unplugged, a button press, or a timeout in the boot code).
- In this run the first `get` after opening the port was answered. The dropped first command is therefore not constant; keep the warm-up `get`.

Consequence for the custom firmware: a host tool should send a `get` (or any bytes) before `JUMPBOOT`, or send `JUMPBOOT` twice. The custom firmware's own matcher accepts `JUMPBOOT` anywhere in the stream, including as the first bytes.

## The updater's protocol (static analysis, 2026-11-10)

Sources: the vendor's `UbootHid.exe` and the boot code `uboot.boot`, read side by side. Not yet run against the device.

`uboot.boot` is LZ4-compressed: 16-byte header, 16 bytes of fields, then one LZ4 block at offset `0x20`. The dictionary is the whole mask ROM (`0x7000` bytes). It unpacks to `0x2940` bytes that load at RAM `0x2000`.

Packets go in 64-byte HID reports, the same layout both ways:

```
AA 55 | len u16 | cmd | status | payload | crc16
```

`len` = payload + 2. `cmd`..payload are XORed with `4e 61 bc 00` (repeating). The CRC is the image CRC-16, over `AA`..payload after the XOR.

| Cmd | Payload | What the boot code does |
|---|---|---|
| `C0` init | name[16], flag | Selects a region by name: a boot-table entry (`app_dir_head`, ...) or `uboot_zone` (flash `0`..`0x10000`). Replies address, length, base offset, block size. |
| `C2` erase | address, type | Erases; type 1 / 2 / 3 = `0x100` / `0x1000` / `0x10000` bytes (the boot code's table and the vendor tool's assembly agree). |
| `C3` write | address, length, data | Programs up to 41 bytes (vendor tool's chunk). |
| `C4` crc | address, length, block size | Replies one CRC-16 per block. The block size is the device's own, not the packet's. |
| `CA` reboot | none | Writes the "ok" tag to RAM `0x800` and resets. |
| `C1`, `CB` | | Not used by the vendor tool. `CB` writes a header record; do not send it. |

Facts that matter:

- **There is no read command.** A byte-for-byte backup through the updater is not possible.
- **The CRC command covers any region**, so the device can be compared with a known image block by block. If every block matches a vendor image, that image is the backup of the app area.
- **The vendor tool only writes the app area** (from the `app_dir_head` offset). It never touches the boot code.
- **Order of a flash:** erase block 0, write the other changed blocks, write block 0 without its first 32 bytes, then those 32 bytes, then compare all CRCs.
- **Entry into update mode at power-on** (inferred from the boot code): the tag `ubootZst` at RAM `0x800`, or an app-area head whose CRC check fails. So an interrupted flash comes back in update mode. An app with valid CRCs that does not run is not caught by this.

`tools/e2boot.py` implements `info`, `verify`, `flash`, `reboot`, `enter` and `rescue` (wait for the unit, then flash). `flash` first compares the boot area's CRCs with the image and refuses an image whose boot area differs. `tools/test_e2boot.py` tests it against a model of the handlers above.

## Observed with `tools/e2boot.py` (2026-11-10)

Only `enter`, `info`, `verify` (init and CRC commands) and `reboot` were sent. No erase, no write.

- `info`: `app_dir_head` = address `0x3000`, length `0xffffffff`, base offset `0`, block size `0x1000`. `uboot_zone` = address `0`, length `0x10000`, base offset `0`, block size `0x1000`.
- **The unit runs the `zoom-phone-tablet` image.** 41 of its 42 app-area blocks match. The other four images match in 0 blocks.
- **The boot area is the vendor's.** Flash `0`..`0x3000` matches the image, block for block.
- **One block differs:** flash `0x2c000`..`0x2d000`, the last block before the `VM` partition. In the image it holds 3170 bytes that follow `cfg_tool.bin`, then `0xff`. What the unit holds there is unknown and cannot be read. The vendor tool would overwrite this block with the image's on any update.
- **The flash is 256 KB.** CRCs repeat after 64 blocks.
- `reboot` works: the serial port came back within 4 s and the `get` replies were unchanged.

## Restore proof (2026-11-10)

`e2boot.py flash firmware/e2control-zoom-phone-tablet.bin --yes`, with the owner's go-ahead. The first write to the unit.

- Before: 41 of 42 blocks matched. The tool erased and rewrote block 0 and the one differing block (erase type 2, 41-byte writes, head last).
- After: 42 of 42 blocks match. `reboot` brought the stock firmware back: serial port present, `get` replies unchanged (`V0.04`, same MAC).
- So erase, write and the write order work on this unit with `tools/e2boot.py`. The unit's former content of flash `0x2c000`..`0x2d000` is gone.
- Still to check by the owner: Bluetooth pairing and the three buttons on the restored stock firmware.

## First custom flash (2026-11-10)

`e2boot.py flash fw/out/e2-kindle.bin --yes` (SHA-256 `e6459768…cac5faa`, built on the `zoom-phone-tablet` image), with the owner's go-ahead, after the owner confirmed that the restored stock firmware paired and all three buttons worked.

- Items 4 and 5 of the "Before flashing" checklist in `fw/README.md` (pins measured on the board) were open. The owner was told and chose to go ahead.
- 41 of 42 blocks written; 42 of 42 match afterwards.
- After `reboot` the custom firmware enumerates as USB serial `4c4a:4155`.
- **The update path works from the custom firmware:** `e2boot.py enter` (its `JUMPBOOT` handler) put the unit into the HID updater, `verify` matched 42 of 42, `reboot` brought the firmware back.
- Not yet tested: Bluetooth advertising, pairing with the Kindle, the buttons, power-off and wake-up.
- To return to stock: `e2boot.py enter PORT --yes`, then `e2boot.py flash firmware/e2control-zoom-phone-tablet.bin --yes`, then `e2boot.py reboot --yes`.

## Lockout after the first custom flash (2026-11-10, open)

Observed:

- The custom firmware started twice, both times by the updater's `reboot` (a reset, not a power-on). It answered on USB.
- A few minutes later the owner moved the selector to Off and back. Since then the unit has not appeared on USB (no serial port, no HID updater) and does not advertise over Bluetooth (12 s scan from the Mac).
- Tried without effect: USB re-plug, the previous and next buttons, the selector, both page keys held at switch-on.

Inferred cause (not proven on the unit):

- The SDK's `app_main` runs `check_power_on_voltage` before the app starts: 11 readings of the chip's own VBAT below 3.30 V, then soft power-off. That happens before USB and Bluetooth start.
- The stock firmware replaced this check. Its `app_main` (`0x1E0A0B0`) measures the battery on PA8 (`adc_get_voltage(AD_CH_PA8) * 2 / 10`, `0x1E0557A`) and powers off below 2.80 V (`0x118`). The constant 330 does not occur in it. So on this board the chip's VBAT reading is not the battery, or sits near 3.3 V.
- Not explained: why the two starts by reset passed the check.
- Other candidate: the unit is in soft power-off and its wake-up does not work. Wake-up was never tested.

Fix in the sources (not on the unit): the SDK's battery detect is off (`TCFG_SYS_LVD_EN 0`: no VBAT check at start, no low-battery event), self power-off is off (`TCFG_E2_SELF_POWER_OFF 0`) until wake-up is proven, LED on PB5 driven, and a status line on the serial port (send `?`).

Ways back in: a start that passes the check (then `e2boot.py enter PORT --yes` at once, or `make fw-write reboot=1` waiting for it (then named `make fw-rescue yes=1`)), or the mask ROM's USB download mode, which needs a forced-download tool.

Forced download, read from this chip's ROM listing (`sdk/rom.lst`, `usb_key_isr` at `0x106350`, `check_key_type` at `0x10563a`):

- The ROM takes a 16-bit key, `0x16EF`, shifted in most significant bit first. A timer captures edges on D+ (`set_timer3_captrue_dp`), so D+ is the clock and D- the data. This agrees with kagaimiq's `jielie/isp/usb/usb-key.md` (clock about 50 kHz, repeated until acknowledged).
- On a match the ROM drives both lines low for 2 ms, then starts its USB download mode (`usb_slave_mode`).
- Not read yet: when after a reset the ROM listens, and for how long. Not tried on the unit.
- After that, a host tool for the ROM loader is needed (`hlyflash` or `jl-uboot-tool`, with the BD19 loader from the SDK). hlyflash states that BD19 is untested.

## Back in, and first pairing (2026-11-15)

Observed:

- Five days after the lockout the unit was on USB as a serial device again, running the first custom build. What brought it back is unknown; it had been left alone since 2026-11-10.
- `e2boot.py rescue` flashed the fixed build (36 of 42 blocks differed, verified) and rebooted it. For the first minute the serial port was busy; then the update command went through.
- Status line of the fixed build, on USB power: `vbat=406 pa8=2025 pa1=642 usb=1 pb6=0`. PA7 reads high with the cable in. PB6 reads low.
- A Bluetooth scan from the Mac saw the unit as connectable, with manufacturer data `71 01 04 43`, service `1812` and the name `E2 Control(BLE)`.
- **The Kindle Colorsoft listed it and paired with it as a "Kindle Click".**

Inferred:

- The chip's own VBAT reading (4.06 V) and the battery pin (2.02 V x 2) agree, so on this board the chip's VBAT pin is the battery.
- The Kindle accepts this chip's legacy pairing.

Consequence for the lockout: a battery at 4.06 V does not fail the SDK's 3.30 V check, so that check as the cause is in doubt unless the battery was low on 2026-11-10 (the stock firmware reported 100). The cause stays unknown.

Later the same day the owner reported: next and previous turn pages, and a long press on the third button puts the Kindle to sleep. A short press on the third button did nothing in that build.

## Brightness mode on the unit (2026-11-15)

Observed:

- `e2boot.py enter`, `flash` (36 of 42 blocks differed, written and verified), `verify` (42 of 42 blocks match) and `reboot` put the brightness build on the unit. Image: `fw/out/e2-kindle.bin`, SHA-256 starting `49047d7822605b87`.
- The serial port came back within seconds and the status line answered.
- The owner ran the five checks of `docs/superpowers/plans/2026-11-15-brightness-mode.md`, Task 4, and reported that all of them worked:
  1. Next and previous turn pages after start.
  2. A short press on the third button: LED steady on; next makes the screen brighter, previous dimmer, also while held.
  3. A second short press: next and previous turn pages again.
  4. A short press, then 15 s without a press: the LED leaves steady on, and next turns a page.
  5. A short press, then a long press on the third button: the Kindle sleeps; after waking, next turns a page.
- The unit reconnected to the Kindle after the reboot without a new pairing.

Inferred:

- The update path works from the custom firmware every time it was used (three times so far).
- The Kindle Colorsoft acts on consumer usages `0x006F` and `0x0070`, and keeps up with one step every 0.15 s.
- The LED is on PB5, as in the stock firmware. Checks 2 and 4 name the LED and the owner reported them as working; the owner did not describe the LED separately.

Unknown:

- Why the status line read differently right after this reboot: `vbat=460 pa8=2310..2393 pb6=1` at `up=18`, against `vbat=406 pa8=2025 pb6=0` earlier the same day. Both readings were on USB power. One reading of it: the battery was charging earlier (PB6 low) and was full later (PB6 high, about 4.6 V on the pin with the charger connected). That is not measured.

Not on the unit yet: the build with the review fixes (third button as a click-only key, the 0.4 s rule at the 15 s return, no brightness mode without a link). The unit still runs the image above.

Not yet reported: reconnection after the Kindle sleeps for a long time.

## Not starting again (2026-11-15, evening, open)

Observed:

- About 20:25 the owner plugged the unit in to have the build with the review fixes flashed. The Mac saw no E2 on USB, in either mode, also after a re-plug. The owner reported: the remote did not act on the Kindle, and the side selector had been moved, or the remote switched off, since the last flash.
- At 20:41:03 the unit started: at 20:41:22 the status line read `vbat=443 pa8=2312 pa1=906 usb=1 pb6=1 up=19`. What started it is not known.
- `e2boot.py enter` put it in update mode. `flash` answered "device already holds this image", and `verify` gave 42 of 42 blocks for the build with the review fixes (image SHA-256 starting `844d93be71d46da1`) and 6 of 42 for the first brightness build. So the unit already held the newer build. That write is not in this record; who made it and when is not known.
- `e2boot.py reboot` took the unit out of update mode. It did not come back on USB: nothing for 45 s, and nothing after a re-plug. In both flashes earlier that day the same command had it back within seconds.
- The owner then reported: LED dark, no reaction on the Kindle, selector in the "turn pages horizontal" position.

Inferred:

- The build with the review fixes can start and run: it answered on USB at 20:41.
- Twice now (2026-11-10 and this evening) the unit stopped starting after the selector was moved or the remote was switched off.

Unknown:

- Whether the unit is off, or running without USB and Bluetooth.
- What started it at 20:41:03.
- Whether the newer build plays a part. It differs from the first brightness build in the third key's value (`0x83`), in how the LED state is read, and in the mode logic. Two readings of the sources and the build listing (one independent) found no change that runs at start, powers the unit off, or writes to flash: the key value is not used at start (`TCFG_POWER_ON_NEED_KEY 0`, `TCFG_SOFTOFF_WAKEUP_KEY_DRIVER_ENABLE` off, long-press reset disabled in `board_power_init`), and the other changes run only on key, link and timer events.

Later the same evening:

- The owner held the third button for about 20 s, and later for about 28 s with the unit not running: no LED, no effect.
- 21:03: still no E2 on USB.

Read from the sources (both builds):

- USB does not start first. In `app_start` it starts after the 3 s key check, the clock setup, the Bluetooth pre-init and `btstack_init()`. A hang or reset before that point gives exactly this picture: no USB, LED dark, no Bluetooth. The LED stays dark until the first advertising event, so a dark LED does not tell "off" from "stuck early".
- The status line's VBAT readings on USB power were 4.06 V with the charge pin low (afternoon), then 4.60 V and 4.43 to 4.48 V with the charge pin high. A lithium cell does not read 4.4 to 4.6 V. One reading of it: at those moments the battery was not connected to the chip, and the chip ran from USB power alone. Not measured.

## A second, new unit, and the 10 s build (2026-12-06)

Observed:

- About 18:10: an E2 was on USB in normal mode (serial port, product ID `0x0411`). The owner said afterwards (19:05) that this was a new, second unit. The first unit has not started since 2026-11-15, 20:45; leaving it alone for three weeks did not bring it back.
- So the second unit ran the vendor's stock firmware until 18:17. Its variant was not checked with `verify` before the write, because it was taken for the first unit. The flash tool accepted the image, so its boot area equals the `zoom-phone-tablet` image's.
- 18:17: `make fw-write reboot=1` wrote the build of the current sources (image SHA-256 starting `893b657b5f38d24c`; the hold that forgets the pairing is about 10 s). 42 of 42 blocks differed, all were written and verified. The unit came back on USB in normal mode.

Unknown:

- Which stock variant the second unit held.
- Whether the build works on the Kindle. The owner has not checked it yet.

Read from the SDK sources and from the stock firmware's disassembly:

- The stock firmware calls `usb_start()` after `btstack_init()` (`fw/README.md`, "USB update entry"). So do the SDK examples `trans_data`, `ftms` and `dongle`. One SDK example starts it early: `apps/hid/examples/standard_keyboard` calls `usb_start()` right after `clk_set`, before `bt_pll_para` and `btstack_init()`.
- An earlier start covers only a hang inside `app_start`, not a unit that is off or stuck in the SDK's board start.

## USB started early (2026-12-06)

The owner decided to start USB earlier. `app_start` now runs: clock setup, `e2_update_usb_start()`, the 3 s key check, the Bluetooth start.

Observed:

- 18:28: `make fw-write reboot=1` wrote that build (image SHA-256 starting `13641e43b500084d`). 36 of 42 blocks differed, all were written and verified.
- The unit came back on USB in normal mode. Status line: `vbat=447 pa8=2096 pa1=3012 usb=1 pb6=0 up=9`, and 30 s later `up=39`. So the app runs and does not restart.

Unknown:

- Whether Bluetooth works with USB started before it. The owner has not checked the Kindle yet.

## Not starting, third time (2026-12-06, evening, open)

Observed:

- 18:28: the unit ran the build with the early USB start on USB power (`pa8=2096`, so the battery pin read 4.19 V; `pa1=3012`).
- After that the owner unplugged it and moved the selector to Off. The owner then reported that it no longer works.
- 18:53 and 18:55: no E2 on USB. At 18:55 the owner had it plugged in with the selector on Volume.
- Tried by the owner without effect, with the cable in: next and previous pressed once each; next and previous held together while plugging in, and for 5 s after. 19:00: no E2 on USB, in neither mode.
- Also tried without effect: cable out, selector to Off, 10 s wait, cable in with the selector still on Off. 19:11: no E2 on USB. So a start on USB power with the selector on Off does not bring it back either.

Inferred:

- The battery was not empty: it read 4.19 V less than half an hour earlier.
- Three times out of three, on two units, the remote stopped starting right after the selector went to Off (first unit: 2026-11-10 and 2026-11-15; second unit: today).
- So the cause is in the firmware or in how it meets this board, not in one worn unit.
- The early USB start does not help here. So the unit is off or stuck before `app_start`, or USB itself does not come up.

Unknown:

- Whether the selector's Off position cuts the battery or is only a level on PA1.
- Whether this firmware has ever started from a switch-on. Every start seen so far followed the updater's `reboot`, or happened with nobody watching.
- Whether the Kindle checks of 2026-11-15 were made on battery or on USB power.

## Power cut and a second host (2026-12-06, 19:20 to 19:30)

Observed (second unit):

- The owner lifted the battery's red wire from `B+` and plugged the cable into the Mac. 19:21 and 19:24: no E2 on USB. A watch that logged every USB change from 19:24:34 to 19:26:14 saw none.
- The owner saw the LED blink red about three times. When it blinks and what follows are not known yet.
- The owner then plugged the unit into a Linux host. The kernel log there shows no new USB line at all (no device, no failed enumeration), and `lsusb` lists no `4c4a` device.
- The LED is red, the same single LED the stock firmware uses, and it blinks about three times on every plug-in.
- 19:43: the owner tried again on the Linux host (the two-key entry had been asked for: next and previous held while plugging in). No USB line in its kernel log in the 20 minutes before, and no `4c4a` device.

Inferred:

- A power-on reset on USB power does not start the unit. So the lockout is not a state that the battery keeps alive.
- The chip does not touch the USB lines: a host that logs failed enumerations saw nothing.

Unknown:

- What the red blinks are: the chip running for a moment, or the charge indicator with no battery connected.

## The board, from the owner's photos (2026-12-06)

Observed (second unit, case open):

- Battery: one cell marked `KM502030 3.7V 250mAh 0.925Wh 2025.11.17`, with a small protection board under tape. Its red and black wires are soldered to the pads `B+` and `B-` at the end of the board. There is no plug.
- The `B+` trace runs to a group of parts next to the pads: Q1, Q2 (three-pin transistors), D2 (diode), R13, R14, R16.
- The selector is a slide switch (SW1) next to the USB-C socket, with small resistors (R5 to R8) beside it and thin traces leading away.
- Two round test pads marked `DM` and `DP` sit next to the chip (U1, Jieli logo; Y1 is its crystal).
- U3, a small five-pin part, sits near R1 (marked `100`) and R2 (marked `202`).

Inferred:

- The selector only makes a level for the chip to read. It is not in the battery's path, so Off does not cut the power. This agrees with the stock firmware, which watches the selector and has PA1 in its wake-up table.
- So the battery powers the chip at all times. No cable, button or selector move gives the chip a power-on reset while the battery holds charge.
- That fits the first unit's first lockout: 250 mAh in five days is about 2 mA, the draw of a chip that is awake. It came back when the battery was empty and USB power gave it a fresh start. Not measured.

Unknown:

- What state the chip is in while it does not start (awake and stuck, or powered down with wake-up not working).
- What Q1, Q2 and U3 are.

## The chip's documents (2026-12-06)

The SDK clone holds the vendor's documents in `fw/sdk/doc/datasheet/AC632N/`: one datasheet and reference schematic per package, and the AC632N user manual (100 pages). The datasheet of this board's part is copied to [`docs/datasheet/AC6323A_Datasheet_V1.3.pdf`](datasheet/AC6323A_Datasheet_V1.3.pdf).

Observed:

- The chip on the board has 20 pads (five per side), so it is the QFN20 part, **AC6323A**. Its pin list holds exactly the pins the firmware uses: PA0, PA1, PA2, PA7, PA8, PB5, PB6, PB7, USB0DP, USB0DM.
- Datasheet: the chip has its own lithium charger (5 V on `LDOIN`, battery on `VBAT`, 4.2 V, 20 to 200 mA). Absolute maximum on `VBAT`: 4.5 V.
- Datasheet and reference schematic: PA9 (pin 5, pulled up) is the default long-press reset pin. A low level held for 4 s resets the chip. Software can switch that off; our board init does (`gpio_longpress_pin0_reset_config(IO_PORTA_09, 0, 0)`).
- Reference schematic, "test points for updates": a USB update needs `USB0DM`, `USB0DP`, `VBAT` and `GND`. The E2's `DM` and `DP` pads are those points.
- User manual, chapter 17: the PWM LED module cannot run in soft power-off.

Inferred:

- The LED blinks seen at plug-in mean the chip is awake and runs code for those seconds.
- The status line's `vbat` readings on USB power (4.43 to 4.60 V on the first unit, 4.47 V on the second) are at or above the chip's absolute maximum. Our build has the SDK's charge control off (`TCFG_CHARGE_ENABLE` disabled). Whether the stock firmware gives the same reading is unknown, so this is a lead, not a cause.

## Plan: forced download (2026-12-06)

- The owner ordered a "JieLi JL Forced Download Tool" (a USB dongle that sends the ROM's key on D+ and D-). Work on the units resumes when it arrives.
- First write, once a unit is in the ROM's download mode: the vendor's stock image, not the own firmware.
- Not known yet: which host tool works with this chip. Jieli's downloader is a Windows program; `jl-uboot-tool` and `hlyflash` are untested on BD19.
- Until then the second unit stays open, with the battery's red wire lifted from `B+` and taped.

## Open questions for the device step

- What the unit holds in the one differing block, and whether anything needs it.
- Does ROM download mode start on this unit with a forced-download tool?

## Effect on the plan

Plan Task 3 names `hlyflash` for the backup. That route does not fit this unit, and the updater cannot read flash. The backup becomes: prove with `verify` which vendor image the unit holds, and keep that image. Data outside the app area (pairing data, settings) cannot be saved; the flash does not touch it.
