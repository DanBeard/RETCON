# MicroRETCON — LilyGo T3-S3 firmware

Two firmware postures for the T3-S3 (ESP32-S3 + SX1262, 4 MB flash variant),
built from one PlatformIO project:

| env | posture | state |
|---|---|---|
| `t3s3_dev` | **the microRETCON image** — a real crns node runs *in* the ESP32 (vendored crns core + bearssl PAL, no-heap/no-STL); USB-CDC is an RNS interface (simplified HDLC, byte-exact vs python `SerialInterface.py`); SX1262 is the second interface via the crns RNode air framer over RadioLib | hardware-verified 2026-11-04 (link RTT ~0.11 s + echo round-trip with python RNS 1.5.7 on the pi5) |
| `t3s3_rnode` | RNode-compatible transport node — the board is a KISS-protocol RNode and the RNS stack lives on the host: **USB-CDC** (original posture) **or WiFi → crnsd** (v2: the board joins the 2.4 GHz home WiFi and dials crnsd's RNode-over-TCP listener, crns §165, carrying the same KISS frames) | hardware-verified 2026-11-02 ("configured and powered up", announce TX txb=167, state=1); WiFi transport built green 2026-12-28, bench validation pending the crns §165 listener in the cluster |

## WiFi transport into crnsd (v2 — crns §165)

The cluster's mesh presence is crnsd (`deployment/reticulum-transport`,
nixnas). The T3-S3 becomes its LoRa edge: the board is a **TCP client** that
dials crnsd's KISS-over-TCP listener (Traefik entrypoint on the kube-vip VIP
→ IngressRouteTCP → the pod, so the address never depends on which node
the pod lands in) and carries KISS frames over that socket. The RNS stack,
identity, announces and stamps all live in crnsd; the radio carries no
mesh identity at all. Nothing in the KISS/radio logic changed — only where
the bytes go.

```
      USB-CDC (console: wifi / target / show / reboot)
                        │
  T3-S3 ── WiFi station ── TCP ──► VIP:port ──► Traefik ──► crnsd pod
     (SX1262 LoRa)                                   [[rnode listener]]  (mesh identity, stamps)
         │
     LoRa mesh (sync 0x12, US915)
```

**Provisioning** (USB-CDC console, one line per command; `help` lists them):
`wifi <ssid> <psk>` + `target <host> <port>` (the VIP and its entrypoint
port), then `reboot`. Both are stored in NVS; either command with no
args clears its value. A board with both set boots into TCP mode (CDC =
console); a board without them boots into the original CDC-KISS posture,
where a `+++` line (after a second of silence) opens the console. 2.4 GHz
only (ESP32-S3); SSIDs/PSKs with spaces are not supported by the line
protocol. Reconnects back off 1→30 s; air frames that arrive while the
link is down are counted (`show` → `drops=`) and dropped — RNS retransmits.

**Rollout recipe (the cluster side is live since 2026-12-28:** crnsd
`rns1.6.2-crnsdf019598` with the `[[T3S3 RNode]]` door on the pod's :4345,
Traefik entrypoint `rnode-kiss` → VIP `192.168.0.14:7633`; nixnas
`k8s/reticulum-transport/`):

1. Hub-side dress rehearsal (no board needed): `python3 tools/fake_t3s3.py`
   → `PASS: 6 control frames answered over the VIP door` and the hub log
   shows `RNodeTCPServer slot T3S3 RNode-0: device connected … provisioning`
   (a reconnect reclaims the same slot). Done 2026-12-28 against the live hub.
2. Flash the board: plug the T3-S3 over USB-CDC, `pio run -e t3s3_rnode -t
   upload` (or esptool with `.pio/build/t3s3_rnode/firmware.factory.bin`).
3. Console over USB-CDC (115200): `wifi <ssid> <psk>` (2.4 GHz),
   `target 192.168.0.14 7633`, `reboot`, then `show` →
   `link: wifi=<ip> tcp=connected radio=on` once the hub runs the radio init.
4. Hub log: the slot line, then the hub forwards mesh packets to the radio
   (CMD_DATA frames arrive at the board; `show` reports `drops=` while
   disconnected). RF: another RNode on the mesh (sync 0x12, US915) should see
   the board's frames — the "air interop untested" flag in `platformio.ini`
   closes with that test.

**Trust model:** KISS-over-TCP has no rns-parity IFAC layering, so the
crnsd listener is a trusted-path port on the home LAN (same class as the
existing NodePort doors). A device-side shared-secret gate is the planned
follow-up.

## Board facts (verified, no invented pins)

Authority: meshtastic `variants/esp32s3/tlora_t3s3_v1/variant.h` AND LilyGO
`LilyGo-LoRa-Series` utilities.h — they agree; this firmware follows them.

| thing | value |
|---|---|
| SoC | ESP32-S3 rev 2, 4 MB flash, PSRAM (efuse MAC on our unit: `C4:EE:5A:DA:B7:34`) |
| SPI | SCK 5 / MISO 3 / MOSI 6 / CS 7 |
| SX1262 control | RST 8, DIO1 33, BUSY 34 |
| RF switch / TCXO | DIO2 as RF switch; DIO3 TCXO @ 1.8 V |
| LED | 37 (`rgbLedWrite`; blue = booting, green = ready, amber = traffic) |
| Battery ADC | GPIO 1 |

Radio params default from `retcon_profiles/micro.config` (`[[rnode0]]`,
US915: 914.875 MHz, BW 125, SF 8, CR 5, 14 dBm). Sync word 0x12 (the RAK
R2 decision; air interop with stock RNodes on this sync word is untested —
flagged in `platformio.ini`).

## Layout

- `src/rnode_main.cpp` — the RNode posture (KISS full-command device
  contract: DETECT / FW_VERSION / PLATFORM / MCU / RADIO_STATE echo-back
  the way python `validateRadioState()` requires, CMD_DATA over the crns
  air framer).
- `src/device_main.cpp` — the microRETCON device image: crns `Node` +
  `UsbRnsInterface` (HDLC over CDC, python SerialInterface contract) +
  `SX1262RnsInterface` (crns air-framer packets over RadioLib). Announces
  every 10 s on both interfaces; echoes single packets and link data.
- `crns-core/` — committed vendored crns pure-logic headers (KISS codec +
  RNode air framer + command layer; no-heap/no-STL C++20). Synced from the
  crns checkout by `vendor.sh`.
- `vendor.sh` — vendors the build-time libs for `t3s3_dev` into `lib/`
  (gitignored): full crns core (headers + the cmp msgpack codec + bz2
  decode compiled units; `_compile_check.cpp` excluded — it is a host
  no-heap canary) and the pal (vendored BearSSL + ed25519-orlp +
  `crypto.cpp`). Runs against the crns checkout this repo stages
  (`CRNS_DIR` overrides, e.g. an independent clone), and records the
  source commit in `lib/CRNS_VENDORED_FROM`.

## Build + flash

On any host with PlatformIO + network (developed against homelab's
`pioarduino` platform 55.03.311):

```
./vendor.sh                  # from a repo root with crns/ staged
pio run -e t3s3_dev          # (or -e t3s3_rnode)
```

Flash from whichever USB host the board is plugged into (the board exposes
one Espressif USB-JTAG/serial port in both postures):

```
esptool --chip esp32s3 --port /dev/ttyACM0 --baud 460800 \
        write_flash 0x0 .pio/build/t3s3_dev/firmware.factory.bin
```

## Testing against the device

The device is a mesh peer over its USB cable (python RNS 1.5.7 tested on
the Raspberry Pi 5, `/dev/ttyACM0`):

```
[interfaces]
  [[t3s3-usb]]
    type = SerialInterface
    enabled = yes
    port = /dev/ttyACM0      # the board
    speed = 115200
```

With that config a python-RNS instance discovers the device announce
(~10 s cadence), can open a link to the device's `microretcon.node`
destination (RTT ≈ 110 ms over the cable), and receives echo replies for
packets sent over the link — full bidirectional RNS traffic. Test script
used for the recorded verification lives in this session's notes
(`/tmp/t3s3_link_test.py` on the pi5; worth promoting into `../../tests/`).

Over-air traffic (the SX1262 side) is the same RNode air framing stock
RNodes speak, but a second radio is needed to prove RX end-to-end — the
single SX1262 cannot hear its own transmit.

## Hardware lessons baked in (both proven the hard way this session)

1. **Never `Serial.flush()` before the host connects.** `USBCDC::flush()`
   blocks until TX completes, the app boots before the laptop enumerates
   the port → the board enumerates fine but emits nothing and looks
   bricked. Buffer output instead.
2. **RNode device contract = echo every config command back** (command
   byte + applied value in the payload). A silently-accepted config
   makes python's `validateRadioState()` fail ("did not radio power up")
   even though the radio is fine.
3. **python RNS framing families**: `SerialInterface`/TCP peers speak
   simplified **HDLC** (0x7E/0x7D); RNode peers speak **KISS** (0xC0/0xDB).
   Mixing them silently yields "no output" — check which family the peer
   speaks before debugging the radio.

## Gap to the full M2 image

- identity persistence in NVS (currently deterministic-per-boot from the
  efuse MAC + entropy)
- config off the FAT partition (crns `host::load_config` + `[micro]`)
- ESP-NOW interface (crns `pal/espnow` exists, M2 wiring pending)
- USB gadget posture (NCM/RNDIS ethernet + captive portal)

## The RNS 1.6.2 stamp era (crns 2.5.0 → 2.7.0, vendored 2026-12)

The vendored crns core is the `retcon/hosted-stamp-posture` branch line off
crns v0.1.0 (the RNS 1.6.2 / LXMF 1.3.2 parity release), currently staged
at **2.7.0** (`lib/CRNS_VENDORED_FROM` records the exact commit;
`vendor.sh` refreshes it from the staged `crns/` copy). 2.6.0 added the
§164 stamp-persistence seam, 2.7.0 the §165 RNode-over-TCP host surface
the WiFi transport above relies on. The
device firmware change it forced: `Node::ingest_wire` dropped its 4-arg
transition overload — egress (forwards, proofs, path replies) flows through
the sink this image already set (`sink_dispatch`), so both pump paths call
the 3-arg form.

**Stamp posture of this device**: `t3s3_dev` announces UNSTAMPED. The crns
core defaults enforcement OFF (crnsd and the pi's hosted nodes are the ones
that flip it ON), so the device keeps working against a RETCON pi host as
before — but a stock rns 1.6.2 peer (enforcement ON, bar 23.5) will not see
the device until either side changes posture:

- the pi lowers the bar on the device-facing interface
  (`[interfaces.<name>] destination_cost`), or
- the device stamps. The ESP32-S3 has NO SHA peripheral (crns
  `docs/upstream-162-integration.md` §2.1), so a 25.0-bit on-device mint is
  a software mint measured in minutes — the open §163-X3 row. The designed
  answer is §163-X2 **companion stamp offload** (the pi mints for the device
  over the USB-CDC channel; `host/companion_stamp.hpp` is in the vendored
core, the device-side wiring is future work).
