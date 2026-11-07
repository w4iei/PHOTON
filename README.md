# PHOTON
**PHysical Optical Tracking of Notes system**

PHOTON is a modular, open-source optical sensing platform for high-resolution key and motion tracking. Each module combines a KiCad-designed linear array of **VCNT2025X01** reflective sensors, **TLA2518** high-speed SPI ADCs, and an **RP2350** MCU. Modules can run standalone over USB-C or daisy-chain over RS-485 for large sensing surfaces.

## Paper
[PHOTON: Non-Invasive Optical Tracking of Key-Lever Motion in Historical Keyboard Instruments](https://arxiv.org/abs/2604.21682) (arXiv:2604.21682)

## Demo
<a href="https://www.youtube.com/playlist?list=PLzCRAfVYuoWGEnWNO6l8IuFvaSUI3v1Gd">
  <img src="docs/images/photon_harpsichord.jpg" alt="PHOTON demo playlist thumbnail" width="640">
</a>

[Watch the PHOTON demo playlist on YouTube](https://www.youtube.com/playlist?list=PLzCRAfVYuoWGEnWNO6l8IuFvaSUI3v1Gd)

## Highlights
- **Sensors:** [VCNT2025X01](https://www.vishay.com/en/product/84895/) reflective array with per-sensor enable lines
- **Digitization:** [TLA2518](https://www.ti.com/product/TLA2518) SPI ADCs for high-speed readout
- **MCU:** [RP2350](https://www.raspberrypi.com/products/rp2350/) (dual-core Cortex-M33)
- **Comms:** [THVD1424](https://www.ti.com/product/THVD1424) RS-485 transceivers; firmware-controlled termination on the main board (idle-bus failsafe via the transceiver's internal receiver thresholds on this hardware rev)
- **I/O:** USB-C (power + USB-MIDI/CDC), QWIIC/I2C expansion
- **Black box:** a microSD card in the bridge records every performance as Standard MIDI Files, host or no host (see [firmware/README.md](firmware/README.md#microsd-recorder-bridge))
- **Open:** KiCad 9 hardware, native C firmware (Pico SDK)

## Performance
- Full 31-sensor board sweep in ~770 µs — ~1.3 kHz open-loop; production runs two-phase, pace-throttled at 600 Hz (half the peak emitter current, 1.67 ms velocity quantisation) with µs-resolution velocity timing either way
- RS-485 bus at 4 Mbaud, bridge-polled: zero collisions by construction, zero event loss across ~500k sequence-accounted bench events, sub-ms worst-case event latency with four boards on the bus

## Firmware (native C, dual-core)
CircuitPython support is gone: it capped the system at a ~250 Hz single-core scan loop and could not prevent bus collisions, so it was retired for performance. The native Pico-SDK firmware ships as **one UF2 for every board** — each board probes its own hardware at boot and becomes a sensor node or the main bridge automatically:
- **Core 1** owns the sensor array: pipelined TLA2518 scanning, running entirely from SRAM so flash and USB activity can never stall a sweep.
- **Core 0** owns everything else: USB (CDC console + USB-MIDI), the RS-485 protocol, calibration and configuration storage.
- **RS-485:** one board is the sole bus master — the main board, or with `master on` the sensor board that carries the USB cable — and polls each sensor board in turn; nodes never transmit unsolicited, and every event batch is acknowledged before a node releases it — collision-free and lossless by design.
- **Scanning:** free-runs open-loop at ~1.3 kHz; throttled to a paced 600 Hz (two-phase mode) for production use.
- **microSD recorder:** a card in the bridge records every performance automatically as Standard MIDI Files, numbered per power-on and per playing episode, with no host, no setup and no clock required.

Build and flash instructions: `firmware/README.md`.

## Architecture (Short)
- Sensor boards: VCNT2025X01 array -> TLA2518 SPI ADCs -> RP2350
- Main board: RP2350 + THVD1424 RS-485 + bias resistors + termination control
- Bus: RS-485 differential, terminated at endpoints

## Hardware
See `hardware/README.md` for board-specific notes and layout sources.

## Tab5 Host
An [M5Stack Tab5](https://docs.m5stack.com/en/core/Tab5) (kit K145) can host a PHOTON instrument. It shows the keys as they move, calibrates PHOTON from its touch screen, and sends PHOTON's MIDI to a computer over USB or Bluetooth. See [`tab5_host/README.md`](tab5_host/README.md).

## Getting Started
**Hardware**
- PHOTON module(s)
- USB-C cable
- JST-SH 4-pin cables (1.0 mm pitch, "reverse double head" type as used by Qwiic; see `hardware/README.md`)
- Mounting screws: **M2.3 x 5 mm pan head**, through the boards' 2.7 mm (M2.5) holes; at least three per board over 250 mm long, one at each end and one near the middle (see [hardware/README.md](hardware/README.md#design-recommendations))

**Software**
- PHOTON firmware UF2 (build from `firmware/`, see `firmware/README.md`)
- KiCad 9 (download: https://www.kicad.org/download/)
- DAW or MIDI viewer (Pianoteq, Ableton Live, Reaper, Max/MSP, etc.)

## Build & Flash
1. A new board arrives with empty flash, so it comes up in BOOTSEL on its own: connect via USB-C and copy `photon.uf2` to the mounted `RP2350` drive. The same image runs every board.
2. On each sensor board, set its bus id once via the USB console (`setid N`); in an instrument without a main board, also `master on` on each (see `firmware/README.md`).
3. Calibrate. Three ways:
   - **One board, on its own USB console:** `r` clears that board's table and starts learning; play every key it covers once, one at a time, with a normal full stroke; `s` freezes the table and saves it (`x` aborts without saving).
   - **The whole instrument, from the bridge console:** `cal reset` clears every sensor board and starts learning on all of them; play every key on every manual; `cal save` then stores each board's table in its own flash. To redo a single board without disturbing the others, give its bus id: `cal reset <id>`, play that board's keys, `cal save <id>`.
   - **The whole instrument, from a Tab5 running PHOTON Host:** Settings, then Calibrate, shows the bridge's calibration view on the touch screen, with Reset and Save buttons for the same two commands (see [`tab5_host/README.md`](tab5_host/README.md#calibration)).

   Calibration and configuration persist in flash and survive reflashing; only `cal reset`, `r` and `setid` clear them.
4. Boards already running PHOTON reflash over USB alone: the `bootsel` console command re-enters the bootloader, so the `RP2350` drive comes back without touching the board. **USB-BOOT** (hold while connecting USB-C, or short the jumper) is only needed to recover a board whose console is unreachable.

## Notes
- **Double-manual harpsichords** run on a single bus: each manual is a pair of sensor boards mapped to its own MIDI channel (`chmap` console command). The polled protocol eliminates inter-board collisions, so simultaneous playing on both manuals loses nothing.

## Citation
```bibtex
@inproceedings{photon2026,
  title       = {PHOTON: Non-Invasive Optical Tracking of Key-Lever Motion in Historical Keyboard Instruments},
  author      = {Noah Jaffe and John Ashley Burgoyne},
  booktitle   = {Proceedings of the 2026 International Conference on New Interfaces for Musical Expression (NIME)},
  year        = {2026},
  address     = {London, UK},
  note        = {23--26 June 2026. Preprint: arXiv:2604.21682},
  url         = {https://arxiv.org/abs/2604.21682},
}
```
