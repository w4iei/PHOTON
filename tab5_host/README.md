# PHOTON Host for the M5Stack Tab5

Firmware that turns an M5Stack Tab5 into a small screen and MIDI hub for a PHOTON instrument. PHOTON plugs into the Tab5's USB-A port, and the Tab5's USB-C goes to your computer, which gets PHOTON's MIDI over USB. Bluetooth LE MIDI works too, once turned on. The screen shows each manual's held keys and, with Trace on, a plot of key travel over the last two seconds. Apart from calibrating it, the Tab5 only reads from PHOTON.

<img src="docs/previews/host-live-trace.png" alt="The PHOTON Host page tracing one key" width="640">

## What you need

- An **M5Stack Tab5, kit K145** ([M5Stack's Tab5 documentation](https://docs.m5stack.com/en/core/Tab5)).[^rev]
- A **PHOTON instrument**, with its main board or with a sensor board as bus master (`master on`), running PHOTON's firmware ([../firmware/README.md](../firmware/README.md)).
- **Two USB cables:** USB-C to USB-A (or a USB-C cable and a USB-A adapter) from PHOTON to the Tab5's USB-A port, which also powers PHOTON;[^usb-c] and a USB-C data cable from the Tab5 to your computer.

[^rev]: The build is for ESP32-P4 chips before revision v3, such as the v1.3 on the Tab5 it was written on; esptool prints the revision when it connects. For a v3 chip, remove the two `CONFIG_ESP32P4_*` revision lines from `sdkconfig.defaults`, delete `sdkconfig` and build again (not tried).

[^usb-c]: PHOTON can plug into the Tab5's USB-C port instead (Settings, then PHOTON on: USB-C). That port gives out no 5 V, so PHOTON then needs power from elsewhere, such as a power bank on another board's USB-C, and there is no computer connection: MIDI goes out over Bluetooth only. Do not connect PHOTON to both ports at once.

## Build and flash

Install ESP-IDF 5.5.5 once:

```bash
git clone -b v5.5.5 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v5.5.5
~/esp/esp-idf-v5.5.5/install.sh esp32p4
```

Build from this folder, in each new shell (run `unset CC` first if your shell sets it):

```bash
. ~/esp/esp-idf-v5.5.5/export.sh
idf.py build
```

To flash, connect the Tab5's USB-C to your computer and hold the power button until the green LED blinks, for download mode. PHOTON Host takes over USB-C, so this is needed every time. Then, with `PORT` the port that `ls /dev/cu.usbmodem*` lists on a Mac:

```bash
cd build
python -m esptool --chip esp32p4 -p PORT --before default_reset --after watchdog_reset write_flash @flash_args
```

Use `--after watchdog_reset` rather than `idf.py flash`, whose reset leaves the Tab5 in its bootloader with a blank screen. To go back to M5Stack's firmware, see [their restore guide](https://docs.m5stack.com/en/guide/tab5/restore_factory).

## Use

A single click of the power button starts the Tab5 straight into PHOTON Host. The top row:

- **Settings**
  - **PHOTON on**: `USB-A`, the default, or `USB-C`.[^usb-c] Changing it restarts the firmware.
  - **Bluetooth**: off on a new install. Turning it on starts Bluetooth MIDI; turning it off restarts the firmware. A computer on both USB-C and Bluetooth gets every note twice.
  - **Calibrate**: see [Calibration](#calibration).
- **Trace**: turns the plot on. It is off at every start, because it adds traffic on PHOTON's bus.
- **Battery** and **Clock**. The clock reads `--:--`, because nothing sets it yet.
- **Power off (hold)**: hold it, then confirm. It releases held notes on every output first, which the power button's double click does not. On battery the Tab5 also powers itself off at 6.3 V.

Below it: PHOTON's link, USB-C, Bluetooth, the notes played and PHOTON's `id` line.

| PHOTON's link | Meaning |
|---|---|
| `Plug PHOTON into USB-A` (or USB-C) | Nothing is on that port, or it has no power |
| `PHOTON starting` | Opening the device |
| `PHOTON connected` | MIDI and PHOTON's console are up |
| `PHOTON, MIDI only` | No console, so no plot. Replug PHOTON |
| `Not a PHOTON` | Something else is on the port |
| `No MIDI from USB-A` (or USB-C) | USB did not start, or no MIDI arrives |

**Keyboards.** One per manual, stacked by MIDI channel with the lowest at the bottom, each F1 to F6. If your lower keyboard has the higher-numbered boards, give it the lower channel with PHOTON's `chmap`. Held keys light amber, brighter for a harder stroke.

**Plot.** With Trace on, the page polls every board's sensor values (PHOTON's `data`) about every 10 ms. A key joins the plot halfway to its note-on point, and a key played alone then gets PHOTON's `trace`, a value every sweep. A chord gets one colour per key, each on its own calibrated scale. The line across marks note-on.

<img src="docs/previews/host-chord-trace.png" alt="The PHOTON Host page plotting a three-key chord" width="640">

**Bluetooth MIDI on a Mac.** In Audio MIDI Setup, choose Window > Show MIDI Studio, click the Bluetooth button, then Connect beside `PHOTON Host`. There is no pairing, and one device connects at a time.

## Calibration

Settings, then **Calibrate**, shows PHOTON's own calibration view: a keyboard for each manual with a board calibrating.

| Key | Meaning |
|---|---|
| Green | Done |
| Grey | Not pressed yet |
| Yellow `?` | Press slower: no pluck seen |
| Yellow `A` | Redo alone: a neighbour went down too |
| Red `C` | The other manual moved: coupler off, then redo |
| Dark | Disabled, or its board is not calibrating |

- **Reset** starts every board's calibration again (`cal reset`).
- **Save** stores it on every board (`cal save`), after a warning that this overwrites the calibration saved there.
- **Cancel**, shown from a Reset until a Save, leaves without saving: it power-cycles PHOTON from USB-A, and the boards come back with their saved calibration. With PHOTON on USB-C, power-cycle it yourself. Otherwise the button reads **Close**.

## Status

Not yet tested on hardware: the calibration page, the Bluetooth switch, Power off, and a sensor board as bus master in place of a main board.

## More

- [M5Stack's Tab5 page](https://docs.m5stack.com/en/core/Tab5), with its schematic and pin map, and [their ESP-IDF demo for the Tab5](https://docs.m5stack.com/en/esp_idf/m5tab5/userdemo), where this firmware's board support started.
- With Bluetooth on, the link also carries a serial port (Nordic's UART service) with the log, for debugging. `tools/ble_uart.swift` is a Mac client for it.
- PHOTON's console and the commands this firmware sends it: [../firmware/README.md](../firmware/README.md#console).
- How the firmware is put together: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).
- Licences: this project's code is under the repository's BSD 3-Clause licence ([../LICENSE](../LICENSE)); third-party code is listed in [THIRD_PARTY.md](THIRD_PARTY.md).
