# MicroRETCON — LilyGo T3-S3 transport node

The **T3-S3 (SX1262)** build of MicroRETCON: the board boots into an
**RNode-compatible transport node** whose USB-CDC serial port is the mesh
interface. A laptop (or the RETCON Pi) opens python-RNS's `RNodeInterface`
on the cable and the board becomes a mesh peer — the design doc's
*transport mode* posture ("USB exposes a serial Reticulum interface so a
laptop is a peer").

## What's inside

- `src/main.cpp` — the device firmware. The RNode KISS responder (DETECT /
  FW_VERSION / PLATFORM / MCU / RADIO_STATE echo-back contract, byte-exact
  vs RNS `RNodeInterface.py` — the same contract RETCON's BLE bridge and
  `usb_autodetect` speak) plus the real radio data path.
- `crns-core/` — vendored crns pure-logic headers (no-heap/no-STL C++20,
  pin-synced from the crns checkout the image builds libcrns.so from —
  keep in sync when crns core changes): `kiss_framer.hpp` (KISS codec),
  `rnode_air_framer.hpp` (508 B RNS packet ⇄ raw LoRa frames, split/rejoin
  with the stock-RNode header-byte scheme), `rnode_kiss_host.hpp` (the
  command-set slice). This firmware carries **no python** and **no
  python-RNS**; python only rides the USB cable.

## Radio settings

Authority: `retcon_profiles/micro.config` (`[[rnode0]]`, US915) — 914.875
MHz, BW 125, SF 8, CR 5, 14 dBm, sync word 0x12 (RAK R2 decision; stock
RNode air interop with this sync word is untested — flagged in
`platformio.ini`). python-RNS can override frequency/bandwidth/power at
open time — same keys as the Pi.

## Board facts (verified, no invented pins)

| thing | value | authority |
|---|---|---|
| SoC | ESP32-S3, 4 MB flash, PSRAM | meshtastic `tlora_t3s3_v1` / LilyGO `t3_s3_v1_x.json` |
| SPI | SCK 5 / MISO 3 / MOSI 6 / CS 7 | both sources agree |
| RST / DIO1 / BUSY | 8 / 33 / 34 | both sources |
| RF switch | DIO2 (`setDio2AsRfSwitch(true)`), TCXO on DIO3 @ 1.8 V | both sources |
| LED | 37 (WS2812 family via `rgbLedWrite`, active drive) | LilyGO utilities.h |
| Battery ADC | GPIO 1 | LilyGO utilities.h |

## Build + flash

```
pio run                                        # build on any host with pio
esptool --chip esp32s3 --port /dev/ttyACM0 \
        --baud 460800 write_flash 0x0 \
        .pio/build/t3s3/firmware.factory.bin   # from the USB host machine
```

## Verification status (2026-11-02, real hardware)

- SX1262 present and driver-confirmed (RadioLib `begin()` `err_NONE`).
- python RNS 1.5.7 on the Raspberry Pi 5 host over `/dev/ttyACM0`:
  `RNodeInterface[t3s3] is configured and powered up`, `online=True`,
  announce transmitted over the air (`txb=167`), radio `state=1`.
- Over-air **RX** requires a second radio (self-hearing is physically
  impossible); the decode path is the vendored crns codec exercised by
  crns's own unit tests.
- Remaining gap to the M2 image (see `../esp32/`): running the crns *node*
  itself on-device (identity in NVS, config off FAT), vs the RNode posture
  where the mesh stack lives on the Pi. This transport node is usable by
  RETCON today — it speaks the exact RNode contract RETCON's console and
  `usb_autodetect` already support.