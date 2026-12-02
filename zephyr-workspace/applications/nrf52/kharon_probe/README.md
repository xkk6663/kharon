# kharon_probe

Single-board capability probe for a nice!nano (nRF52840), separate from the
verified `sysmon_bridge` application.

## Build

```powershell
$venv = "<repo-root>\kharon-ide\.deps\venv"
$env:ZEPHYR_BASE = "<repo-root>\zephyr-workspace\zephyr"
$env:PATH = "$venv\Scripts;$env:PATH"
west build -p always -d build/kharon_probe -b promicro_nrf52840/nrf52840/uf2 applications/nrf52/kharon_probe
```

Expected UF2:

```text
<repo-root>\zephyr-workspace\build\kharon_probe\zephyr\zephyr.uf2
```

## Flash

One command, no RST shorting when the probe CDC port is alive:

```powershell
pwsh -File applications/nrf52/kharon_probe/host/deploy_probe.ps1
```

`deploy_probe.ps1` finds `VID_2FE3:0002` CDC, sends `BOOT` over it, waits for
the standard `NICENANO` UF2 volume, copies the probe UF2, and verifies the
application USB comes back.

If the application USB is dead, double-tap `RST` to enter the standard
Adafruit bootloader, then the same script just copies the UF2.

Restore the bridge firmware later with:

```powershell
pwsh -File applications/nrf52/sysmon_bridge/host/flash_uf2.ps1 `
  -Uf2 build/sysmon_test/zephyr/zephyr.uf2
```

## USB

`VID:PID = 2FE3:0002`

Composite device:
- CDC ACM console at 115200 (`COMx`, pass `--port COMx` to `nrf_console.py`)
- boot-protocol keyboard HID
- mouse HID

Console commands are ASCII lines terminated by CR/LF:

```text
HELP
STATUS
INFO
BAT
LED <0..100>
GPIO
I2C
SPI
FS
WD
SCAN
SELFTEST
REBOOT
BOOT
HID TEXT <ascii>
HID KEY <usage>
MOUSE <dx> <dy> [buttons]
```

`HID TEXT` types into the host. `HID KEY` uses raw HID usage IDs, e.g.
`HID KEY 41` is Escape. `MOUSE 20 -10` moves the pointer; `MOUSE 0 0 1` clicks
left, then releases.

## Bootloader entry

The board uses the standard Adafruit nice!nano UF2 bootloader (0.9.2). Entry
does not require shorting RST/GND:

- `BOOT` command over USB CDC or BLE NUS writes `GPREGRET=0x57` and resets.
- Opening the CDC port at 1200 bps also triggers bootloader entry.
- If USB bring-up fails before enumeration, the firmware blinks the failing
  step on the blue LED and resets itself into UF2 after a few seconds.
- A normal double-tap of `RST` also enters the standard UF2 bootloader.

The failure-step blink counts are 1..8 in `probe_usbd_start()`, 9 for CDC
device not ready, 10 for HID registration.

## BLE

- Name: `kharon probe`
- Service: `6e400001-b5a3-f393-e0a9-e50e24dcca9e`
- TX notify: `6e400003-...`
- RX write-without-response: `6e400002-...`

NUS TX CCC and RX writes require an encrypted link. Pair from the phone/PC first.
The same ASCII command set is accepted over RX; responses go to TX notify when
subscribed.

## What this actually verifies on one board

| Capability | How it is verified |
|---|---|
| USB composite | Windows enumerates `2FE3:0002`: CDC + keyboard + mouse |
| USB HID keyboard | `HID TEXT hello` types into a focused editor |
| USB HID mouse | `MOUSE 30 -20` moves pointer; click test |
| USB failure recovery | USB init failure blinks the step and auto-enters UF2 |
| BLE NUS | Pair, subscribe TX, write `STATUS` over RX |
| BLE scan | `SCAN` lists nearby advertisers for 5 s |
| Battery ADC | `BAT` reads P0.04/AIN2 in mV |
| PWM LED | `LED 20` dims / `LED 100` full |
| GPIO | `GPIO` writes and reads back D18/P1.15 |
| I2C | `I2C` scans D2/D3; no device means zero found |
| SPI | `SPI` clocks 0x55/0xAA on D4/D5/D6; floating MISO is expected |
| LittleFS | `FS` creates/writes/reads `/lfs/probe.txt` in the 32 KiB storage partition |
| Watchdog | `WD` installs a 10 s reset timeout; command thread feeds it |
| Reboot / UF2 | `REBOOT` warm-resets; `BOOT` enters Adafruit UF2 bootloader |

## Quick verification

Single-board, no external parts:

```powershell
pwsh -File applications/nrf52/kharon_probe/host/verify_board.ps1
```

Checks `STATUS`, `INFO`, `BAT`, `GPIO`, `I2C`, `SPI`, `FS`, `SELFTEST`, and
`SCAN`; exits 0 only when all checks pass and writes
`host/verify_board.txt`.

Keyboard HID needs a foreground window and a disabled IME:

```powershell
pwsh -STA -File applications/nrf52/kharon_probe/host/verify_keyboard.ps1
```

The script opens a topmost text box, clicks it to take foreground, disables the
IME, sends `HID TEXT kharon` over CDC, and checks the text box content. Expected:
`KEYBOARD_HID=PASS`. Mouse is checked manually with `MOUSE 40 20` while watching
the pointer.

`I2C` currently reports `0 device(s)` with nothing wired; that is a pass for the
bus itself. To verify a real device, connect an I2C sensor to D2/D3 and rerun
`I2C`; its address should appear. `SPI` with a floating MISO is also a bus-level
pass only.

`BAT` reads 0.19 V with no LiPo connected and no calibrated divider; it is not a
real battery percentage. `BLE NUS` advertising and the GATT service are visible,
but encrypted NUS writes still need a phone/PC pairing test.

## Deliberately not claimed

These need a second node, an antenna, or an external peripheral and are not
counted as verified by this single-board probe:

- 802.15.4 / Thread / Zigbee link
- NFC tag with an antenna
- I2S / PDM microphone or audio codec
- external I2C/SPI sensors
- BLE multi-connection stress with a second node
- external QSPI flash
- USB MSC
- BLE HID / OTA
