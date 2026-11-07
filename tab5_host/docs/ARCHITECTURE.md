# PHOTON Host firmware architecture

Firmware for the M5Stack Tab5 (kit K145). This image runs one application, PHOTON Host, from power-on. Changing PHOTON's port is a reboot into the same app, so each boot constructs only what that port needs. There is no plugin system, dynamic loading, event bus or user configuration in this design.

```mermaid
flowchart TD
    Boot[Boot: board_init, RTC to system clock] --> Host[PHOTON Host]
    Host -->|port button: save, app_switch, reboot| Boot
    Host -->|hold Power off, confirm: close, power off| Off[Off]
    Off -->|power button| Boot
```

## Why a reboot

USB is the deciding case:

| Port | Wired to (schematic) | Owner |
|---|---|---|
| USB-A | P4 high-speed PHY, `USB2_OTG_D±` | USB host for PHOTON when it is on USB-A; VBUS switched by `USB5V_EN` |
| USB-C | Full-speed PHY 0, GPIO24/25 | USB-Serial-JTAG (console, flashing) at reset; OTG1.1 once PHOTON Host starts, as the host for PHOTON or as a USB-MIDI device. VBUS only comes in |

The P4's OTG1.1 controller defaults to full-speed PHY 1 on GPIO26/27, and those pins carry I2S on this board. So USB on USB-C needs PHY 0 handed over from USB-Serial-JTAG, which stops the console and rules out audio for that boot. Host and device on USB-C are likewise exclusive. A reboot keeps these states apart by construction. The same reasoning covers the C6 radio stack and task teardown order. The cost is one panel restart per switch, about 1.45 s from restart to first frame.

The PHY swap lives in an always-on register block, so `board_init()` restores the default on every boot rather than trusting the reset.

## Layers

```
main/                app_main and the app table (what the app may power)
components/
  tab5_board/        Everything that knows the PCB. No policy, no UI.
  esp_lcd_st7121/    The newest panel's driver, from M5Stack's demo
  app_core/          app_t, boot target, app_switch(), app_power_off()
  shell/             Palette, button style, the power-off question, and the status widget (battery, clock, Power off)
  midi_bridge/       PHOTON on USB-A or USB-C, MIDI out on USB-C and Bluetooth
  app_host/          PHOTON Host
```

Dependencies only point downward. USB host code and the radio stack are reachable only through `midi_bridge`. The image holds esp-hosted, but its start-up constructor is deliberately left unlinked, so the radio starts only when PHOTON Host asks. An upgrade of esp-hosted must recheck that.

An app is a static descriptor in `main/app_table.c`: a title, the rails it needs, whether it takes USB-C, its charge rate, and a start function. An id in `app_core/include/app.h` with no start function, here `APP_LAUNCHER`, is not in this image, and nothing boots or switches to it. With no launcher entry, `app_home()` is PHOTON Host, so cold boot, a crash and any switch open it.

`start` runs once with the display locked, builds the UI and starts tasks. There is no stop function, because the reboot is the stop. The one exception is `app_on_close()`, an optional step that runs first in `app_switch()` and `app_power_off()`, for anything that must reach the outside world while the rails are still up, such as note releases.

Buffers that only one app uses go in PSRAM.

## Ownership

- **Board:** `board_rails_set()` is the only writer of the expander outputs. Rails the app did not ask for are off.
- **Boot target:** written only by `app_switch()`, in memory that survives a software reset and is lost at power-off. `app_switch()` flags the switch first, because the P4's restart can itself panic ([ESP-IDF #19171](https://github.com/espressif/esp-idf/issues/19171)).
- **Crashes:** a panic, watchdog or brownout reset goes to `app_home()`. In this image that is PHOTON Host again, so a crash at start repeats.
- **Before a restart:** the board stops the panel with DCS sleep-in, turns off the amplifier and USB-A, and if the radio was on, cuts its rail for about 500 ms with GPIO8-15 in high impedance. On the Tab5 only a rail cycle is reported to recover a wedged C6.
- **Expanders:** their outputs survive a software reset, so they are chip-reset only after a cold boot. A warm boot writes the intended state without dropping anything first.
- **Power off:** the power button's double click cuts the rails with no notice to firmware, so every write must tolerate power disappearing. Holding the shell's Power off button and confirming runs `app_power_off()`: the app's close step, then the same steps as before a restart, then the power-off pulse. On USB power the board can stay up, and it then reboots. The board also powers off at a low-voltage cutoff, because a pack run below 6 V has to be removed and re-seated.
- **LVGL:** one task, one lock (`board_ui_lock`). Audio, USB and network tasks post results; they never draw.
- **Shell:** the status widget sits in the app's own top bar, so the page keeps its full height. In an image with a launcher its button is Home, held for one second. Here no launcher is in the build, so `shell/CMakeLists.txt` turns it into Power off, held for one second and then confirmed.

## Board facts

From M5Stack's published schematic ([M5Stack's Tab5 page](https://docs.m5stack.com/en/core/Tab5)) and source ([M5Tab5-UserDemo](https://github.com/m5stack/M5Tab5-UserDemo)).

| Part | Connection | Use here |
|---|---|---|
| ESP32-P4 | 360 MHz on pre-v3 silicon, 16 MB flash, 32 MB PSRAM at 200 MHz | Everything except the radio |
| ESP32-C6-MINI-1U | SDIO, GPIO8-13; reset GPIO15; power `WLAN_PWR_EN` | BLE through esp-hosted, with the C6's stock firmware |
| System I2C | SCL GPIO32, SDA GPIO31 | All chips below |
| PI4IOE5V6408 at 0x43 | P0 antenna, P1 `SPK_EN`, P2 `EXT5V_EN`, P4 `LCD_RST`, P5 `TP_RST`, P6 `CAM_RST`, P7 `HP_DET` | Rails and resets |
| PI4IOE5V6408 at 0x44 | P0 `WLAN_PWR_EN`, P3 `USB5V_EN`, P4 `PWROFF_PULSE`, P5 `nCHG_QC_EN`, P6 `CHG_STAT`, P7 `CHG_EN` | Rails and power |
| Panel | Three revisions, detected at runtime (below); backlight GPIO22; touch interrupt GPIO23 | Natively portrait; the UI is landscape |
| ES7210 at 0x40, ES8388 at 0x10 | I2S on GPIO26-30 | Microphones and output. Not used by PHOTON Host |
| RX8130CE at 0x32 | Supercap backup; interrupt to the wake circuit | Wall clock |
| BMI270 at 0x68 | On the standby rail; interrupt to the wake circuit | Not used by PHOTON Host |
| INA226 at 0x41 | 5 mΩ shunt in the battery lead | Battery voltage and net battery current, for the battery guess, `# POWER` and the low-voltage cutoff. There is no fuel gauge |

**Panel detection.** Read the touch controller at 0x55: firmware version 1 is ST7121, 3 is ST7123. If 0x55 does not answer and a GT911 acks at 0x14, it is ILI9881C. This order comes from M5GFX, and Espressif's BSP 1.3.2 detects it the same way. The ST7121 driver is vendored from M5Stack's demo. Only the ST7121 panel has been run with this firmware.

**Silicon.** ESP-IDF 5.5.5 treats P4 revisions below 3.0 and from 3.0 as separate images, and defaults to 3.1. `sdkconfig.defaults` selects pre-v3 with a v1.0 minimum, for the v1.3 chip on the Tab5 this was written on. Espressif has announced the end of v1.3, so a later Tab5 may carry v3 silicon, which would need a separate build; the bootloader would refuse this one. v1.3 has known errata in Espressif's errata sheet; APM-560 is the one to keep in mind: an unauthorized PSRAM or flash access by a bus master such as USB OTG can stall later valid transfers until a reset.

## PHOTON Host

PHOTON Host connects to the PHOTON main board's composite USB device (VID 0x1B4F, PID 0x0039: a CDC console and USB-MIDI) on USB-A by default, or on USB-C, chosen in its Settings panel. On USB-A it powers PHOTON from VBUS; a four-board system measured 1.08 W at 5 V. Its MIDI goes straight out again over Bluetooth LE MIDI and, with PHOTON on USB-A, on USB-C as a USB-MIDI device (VID 0x1B4F, PID 0x003A). `components/app_host/host_api.h` lays out its modules.

- **Which port:** a saved setting in NVS, USB-A unless changed. A tap saves it and reopens the app, because USB-C's role is settled once per boot. With PHOTON on USB-C, TinyUSB does not start, so Bluetooth is the only MIDI output and the Bluetooth UART the only log.
- **No 5 V out of USB-C.** `USB_5VIN` reaches the board through `U34` (ideal diode) and `D17` (Schottky), both pointing in, and CC has only 5.1 kΩ pull-downs (sheets 4 and 5 of the schematic). Firmware cannot change that, so PHOTON on USB-C needs 5 V from elsewhere. Every PHOTON board's USB-C VBUS is on the same `+5V` net, so a power bank on another board powers the chain, and the Tab5 through this cable as well. The charger is off in this mode, because that current would come through PHOTON's rail and bus connectors. **Do not feed PHOTON from this Tab5's USB-A while its USB-C is also connected:** USB-A's 5 V would reach `USB_5VIN`, `VBK_LCK` would cut the battery buck, and USB-A is itself fed from that buck, so it should collapse and retry (inferred, not tried).
- **Bluetooth:** a saved setting in its own NVS key, off unless turned on, because a computer on USB-C that has also joined over Bluetooth gets every note twice. While off, the radio's rail stays down. Turning it on starts the radio at once; turning it off reopens the app, since nothing else brings the radio stack down.
- **Bluetooth UART:** Nordic's UART service, beside MIDI on the same link. It sends the ESP log, PHOTON's console text except trace samples, `# DIAG`, and a `# POWER` line of volts, amps and watts each second, positive when discharging. The last 96 or so lines wait for whoever connects. MIDI goes first: text is sent only while MIDI has nothing queued and the controller holds nothing, and it shares MIDI's stall handling, so a lost packet ends the link rather than leaving the count stuck. There is no pairing, as with MIDI, so what comes in reaches PHOTON only as `id`, `nodes`, `stats`, `disable`, `chmap`, `minmax <node>` or `cal compare <node>`. `tools/ble_uart.swift` is the Mac's end. One central at a time, so it and a MIDI central must be the same machine.
- **MIDI path:** every message goes from the USB transfer to the outputs on one task, with nothing queued behind the screen. The UI reads snapshots and cannot delay a note.
- **Read-only towards PHOTON:** a whitelist in `host_model.c` lets only `id`, `disable`, `chmap`, `stats`, `nodes`, `minmax`, `cal compare`, `data` and `trace` reach its console (`disable` and `chmap` only in their bare, listing form), so this app cannot change calibration or configuration.
- **Stuck notes:** losing PHOTON, a port switch or Power off releases every held note on every output, and a Bluetooth central that reconnects after a link loss gets the releases it missed. A crash skips this, and so does the power button's double click.
- **Key position:** the Trace switch, off at each start because it adds traffic on PHOTON's bus. Off hides the plot; the keyboards stay the same size either way, one per manual PHOTON reports through `nodes`, `chmap` and its discovery lines. When on, the page polls `data <node>` for every board at about 10 ms a point, because PHOTON says nothing about a key until note-on, and with four boards that is 400 more frames a second on its bus. A key goes on the plot once it is halfway from rest to where it fires note-on, so its line shows it coming up to that and keys at rest stay off. After note-on a key on its own gets PHOTON's `trace <sensor> <node>`, every sweep. PHOTON has one trace, so a second key beside it stops that, and the rows draw them all, each in its own colour and on its own calibrated scale, so the lines read as percent of travel. PHOTON's `[EVT]` lines and `cal compare` table name each key's node, sensor and note directly, so nothing has to be inferred from its banner, whose wording changes between builds. The window is fixed for a key: its calibrated range, widening only if the sensor goes outside it, and a line marks where that key fires note-on (min plus its percentage of the range, plus any margin the build's banner gives). Times of rows are arrival times, so a chord's lines are good to about 10 ms. A key's swing from before its first poll is not there at all.

## Clock

The RX8130 is the time source at every boot (`board_rtc_sync_system()`). If its backup was lost or it was never set, the clock reads `--:--` instead of a false time. Nothing sets it yet.

## Verification boundaries

The build proves the code compiles and links for this silicon and nothing else. What has run on hardware is listed in the [README](../README.md#status). Anything about the panel, USB role swap, Bluetooth timing and power-off needs the board.
