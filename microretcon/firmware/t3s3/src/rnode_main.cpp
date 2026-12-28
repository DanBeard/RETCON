// MicroRETCON device image v2 — LilyGo T3-S3 as a crns-framer RNode, with a
// WiFi transport into the cluster's crnsd.
//
// Transport mode per MICRORETCON-DESIGN §5: the USB-CDC serial port speaks
// the RNode KISS contract (byte-exact vs RNS RNodeInterface.py — the same
// contract RETCON's BLE bridge implements), the radio is the board's real
// SX1262 (RadioLib), and BOTH the KISS decode and the RNode air
// split/reassembly framer are the vendored crns pure-logic headers
// (no-heap/no-STL C++20 — the same tested code that runs behind libcrns).
//
// v2 — KISS over WiFi (crns §165): the board joins the home WiFi (station)
// and DIALS crnsd's RNode-over-TCP listener (k3s: Traefik entrypoint on the
// kube-vip VIP -> IngressRouteTCP -> the reticulum-transport pod), then
// carries the same KISS frames over that TCP connection. The device is the
// TCP client on purpose: crnsd stays addressable at the VIP:port whichever
// pod it lives in, and the board reconnects on its own when the link drops.
// Nothing about the KISS/radio logic changed — only where the bytes go.
//
// Transports, chosen at boot from NVS:
//   TCP    NVS holds wifi creds + a target host:port. KISS flows over the
//          TCP client; USB-CDC is the provisioning console (line protocol
//          below). Reconnects with 1..30 s backoff; air frames that arrive
//          while disconnected are counted and dropped (RNS retransmits).
//   CDC    unconfigured board (today's posture, unchanged): KISS over
//          USB-CDC from the first byte. The console is reached with a
//          "+++" line (modem-style escape); `kiss` returns to KISS mode.
//
// Console (USB-CDC, one line per command, CR or LF terminated):
//   help                       this text
//   wifi <ssid> <psk>          store WiFi credentials in NVS ("wifi" alone clears)
//   target <host> <port>       store the crnsd listener ("target" alone clears)
//   show                       current config (psk masked) + link status
//   kiss                       CDC back to KISS mode (CDC transport only)
//   reboot                     apply (ESP.restart)
// SSIDs/PSKs with spaces are not supported by this line protocol.
//
// Pin authority (no invented pins): meshtastic
// variants/esp32s3/tlora_t3s3_v1/variant.h AND LilyGO LilyGo-LoRa-Series
// utilities.h — both agree:
//   SPI SCK 5 / MISO 3 / MOSI 6 / CS 7, RST 8, DIO1 33, BUSY 34,
//   DIO2 = RF switch, DIO3 = TCXO 1.8 V, LED 37 (active HIGH), BAT ADC 1.
// Radio params from retcon_profiles/micro.config (US915):
//   914.875 MHz, BW 125 kHz, SF 8, CR 5, 14 dBm — the boot defaults; crnsd's
//   [interfaces] radio keys set them over KISS at bringup.
// Sync word: 0x12 — the RAK R2 firmware's RNode private sync word choice
// (microretcon/firmware/rak/src/main.cpp:87); air interop with stock RNodes
// is untested this session and flagged below.
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <WiFi.h>
#include <Preferences.h>

// ---- vendored crns pure-logic (no heap, no STL) --------------------------
#include "core/byte_view.hpp"
#include "core/kiss/kiss_framer.hpp"
#include "core/lora/rnode_air_framer.hpp"
#include "core/lora/rnode_kiss_host.hpp"

#define RADIO_SCLK_PIN 5
#define RADIO_MISO_PIN 3
#define RADIO_MOSI_PIN 6
#define RADIO_CS_PIN   7
#define RADIO_RST_PIN  8
#define RADIO_DIO1_PIN 33
#define RADIO_BUSY_PIN 34
#define BOARD_LED      37
#define BAT_ADC_PIN    1

SX1262 radio = new Module(RADIO_CS_PIN, RADIO_DIO1_PIN, RADIO_RST_PIN, RADIO_BUSY_PIN);

static bool radio_on = false;
static float freq_mhz = 914.875f;   // retcon_profiles/micro.config, US915
static float bw_khz = 125.0f;
static uint8_t sf = 8, cr = 5, txp = 14;
static uint32_t freq_hz = 914875000, bw_hz = 125000;  // echo-back state
static uint8_t r_state = 0;

// --- host KISS decoder: full-command-byte RNode mode, capture ALL commands
// (the control layer: DETECT/FW_VERSION/... arrive as non-CMD_DATA frames).
constexpr size_t KISS_MTU = 512;
static crns::kiss::Decoder<KISS_MTU, /*FullCommandByte=*/true,
                           /*CaptureAllCommands=*/true> cmd_decoder;
static uint8_t cmd_buf[KISS_MTU];
static uint8_t cmd_byte = 0;

// --- air framer (crns): the same codec stock RNode firmware uses to carry
// one RNS packet (<=508 B) across raw LoRa frames (<=254 B payload each).
static crns::lora::Decoder air_decoder;
static uint8_t air_buf[2 * crns::lora::SINGLE_MTU];  // 508 = 2 frames

// RNG for the air-framer seq nibble — esp_fill_random via Arduino core.
class EspRng final : public crns::pal::IRng {
  bool fill(uint8_t* buf, size_t n) noexcept override {
    while (n) {
      uint32_t r = esp_random();
      size_t chunk = n < 4 ? n : 4;
      memcpy(buf, &r, chunk);
      buf += chunk;
      n -= chunk;
    }
    return true;
  }
};
static EspRng esp_rng;

static void led(bool on) { rgbLedWrite(BOARD_LED, 30, 20, 0); }  // amber heartbeat
static void led_off() { rgbLedWrite(BOARD_LED, 0, 0, 0); }

// ---- host transport (v2): TCP client to crnsd, or USB-CDC -----------------

static Preferences prefs;
static bool tcp_mode = false;      // NVS has wifi + target => KISS over WiFi
static WiFiClient host_client;
static String target_host;         // crnsd listener (VIP or hostname)
static uint16_t target_port = 0;
static bool cdc_kiss = true;       // CDC carries KISS (false = console)
static uint32_t reconnect_at = 0;
static uint32_t reconnect_backoff_ms = 1000;
static size_t tcp_drops = 0;       // air frames lost while disconnected
static bool wifi_seen_up = false;

// KISS frames back to the host: whichever transport is live.
static uint8_t kiss_out[KISS_MTU + 8];
static void kiss_send(uint8_t command, const uint8_t* payload, size_t len) {
  size_t n = crns::kiss::encode_frame(
      command, crns::ByteView{payload, len}, crns::MutableByteView{kiss_out, sizeof kiss_out});
  if (!n) return;
  if (tcp_mode) {
    if (host_client.connected()) {
      size_t off = 0;  // whole frame per write; finish short writes when lwIP is tight
      while (off < n && host_client.connected()) {
        int w = host_client.write(kiss_out + off, n - off);
        if (w <= 0) break;
        off += (size_t)w;
      }
    }
    return;
  }
  if (cdc_kiss) Serial.write(kiss_out, n);
}

// ---- radio config / state ------------------------------------------------
static int begin_radio() {
  int st = radio.begin(freq_mhz, bw_khz, sf, cr, /*syncWord=*/0x12, txp,
                       /*preambleLen=*/8, /*tcxoVoltage=*/1.8,
                       /*useRegulatorLDO=*/false);
  if (st != RADIOLIB_ERR_NONE) return st;
  // DIO2 is the RF switch on this module (meshtastic variant mandate;
  // begin() resets it, so set it after).
  radio.setDio2AsRfSwitch(true);
  return RADIOLIB_ERR_NONE;
}

static void radio_state_on() {
  if (!radio_on) {
    if (begin_radio() != RADIOLIB_ERR_NONE) { { uint8_t zero=0; kiss_send(0x06, &zero, 1); } return; }
    int rst = radio.startReceive();
    radio_on = (rst == RADIOLIB_ERR_NONE);
  }
  led(radio_on);
}
static void radio_state_off() {
  if (radio_on) { radio.standby(); radio_on = false; }
  led(false);
}

// ---- host->device CMD_DATA: transmit the RNS packet over LoRa -------------
static bool tx_busy = false;
static uint8_t tx_frame[256];
static size_t tx_frame_len = 0;

static void tx_rns_packet(crns::ByteView packet) {
  // crns air framer does the split decision; our only job is
  // on_air_send(header, payload).
  auto res = crns::lora::encode(packet, esp_rng, [](uint8_t header, crns::ByteView payload) {
    (void)header;  // quiet, capture below instead of nested capture issues
    tx_frame_len = 0;
    tx_frame[tx_frame_len++] = header;
    memcpy(tx_frame + tx_frame_len, payload.data(), payload.size());
    tx_frame_len += payload.size();
    radio.transmit(tx_frame, tx_frame_len);  // blocking; fine for v1
  });
  (void)res;
}

// ---- radio -> host --------------------------------------------------------
volatile bool dio1_rx_flag = false;
void on_dio1() { dio1_rx_flag = true; }

static void poll_air_rx() {
  if (!radio_on || !dio1_rx_flag) return;
  dio1_rx_flag = false;
  size_t len = radio.getPacketLength();
  static uint8_t rx_buf[256];
  if (len > 0 && len <= sizeof rx_buf) {
    int st = radio.readData(rx_buf, len);
    if (st == RADIOLIB_ERR_NONE) {
      uint8_t header = rx_buf[0];
      size_t got = air_decoder.feed_frame(
          header, crns::ByteView{rx_buf + 1, len - 1},
          crns::MutableByteView{air_buf, sizeof air_buf});
      if (got > 0) {
        if (tcp_mode && !host_client.connected()) {
          tcp_drops++;  // nobody listening: RNS retransmits, we just count
        } else {
          kiss_send(0x00, air_buf, got);  // CMD_DATA frame -> host
        }
        led(false); led(true);          // flash on delivered packet
      }
    }
  }
  radio.startReceive();  // back to RX (v1: unconditionally after every packet)
}

// ---- host control frames -------------------------------------------------
static void handle_host_frame(uint8_t command, const uint8_t* payload, size_t len) {
  // Stock RNode echoes each config command back with the applied value in
  // the payload — that is how python's validateRadioState() reads back the
  // reported state. Match that shape byte-for-byte (command byte echoed,
  // payload = value).
  auto echo_u32 = [&](uint8_t cmd, uint32_t v) {
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    kiss_send(cmd, b, 4);
  };
  switch (command) {
    case 0x08:  // CMD_DETECT with DETECT_REQ (0x73)
      if (len >= 1 && payload[0] == 0x73) { uint8_t resp = 0x46; kiss_send(0x08, &resp, 1); }
      break;
    case 0x50: {  // CMD_FW_VERSION -> (major, minor) payload
      uint8_t ver[2] = {2, 0};   // v2: WiFi transport; python gate >= 1.52
      kiss_send(0x50, ver, 2);
      break;
    }
    case 0x48: {  // CMD_PLATFORM -> PLATFORM_ESP32 (0x80)
      uint8_t p = 0x80;
      kiss_send(0x48, &p, 1);
      break;
    }
    case 0x49: {  // CMD_MCU -> ESP32 family
      uint8_t m = 0x81;  // MCU_ESP32 (S3 in the ESP32 family bucket)
      kiss_send(0x49, &m, 1);
      break;
    }
    case 0x01: {  // CMD_FREQUENCY, 4 bytes BE
      if (len >= 4) {
        freq_hz = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16) |
                  (uint32_t(payload[2]) << 8) | payload[3];
        freq_mhz = freq_hz / 1e6;
        echo_u32(0x01, freq_hz);   // echo as stock firmware does
      }
      break;
    }
    case 0x02: {  // CMD_BANDWIDTH, 4 bytes BE
      if (len >= 4) {
        bw_hz = (uint32_t(payload[0]) << 24) | (uint32_t(payload[1]) << 16) |
                (uint32_t(payload[2]) << 8) | payload[3];
        bw_khz = bw_hz / 1000.0f;
        echo_u32(0x02, bw_hz);
      }
      break;
    }
    case 0x03:  // CMD_TXPOWER
      if (len >= 1) { txp = payload[0]; kiss_send(0x03, payload, 1); }
      break;
    case 0x04:  // CMD_SF
      if (len >= 1) { sf = payload[0]; kiss_send(0x04, &sf, 1); }
      break;
    case 0x05:  // CMD_CR
      if (len >= 1) { cr = payload[0]; kiss_send(0x05, &cr, 1); }
      break;
    case 0x06: {  // CMD_RADIO_STATE (payload = 0x01 on, 0x00 off, empty = on)
      // echo state even if radio ops take a while — python's
      // validateRadioState() needs the reported value
      if (len == 0 || (len >= 1 && payload[0] == 0x01)) {
        radio_state_on();
        r_state = 1;
      } else {
        radio_state_off();
        r_state = 0;
      }
      kiss_send(0x06, &r_state, 1);
      break;
    }
    case 0x0F: {  // CMD_READY poll
      uint8_t one = 1;
      kiss_send(0x0F, &one, 1);
      break;
    }
    case 0x27: {  // CMD_STAT_BAT -> [state, percent] (2 bytes per python)
      analogReadResolution(12);
      uint32_t mv = (unsigned long)(analogRead(BAT_ADC_PIN)) * 3000UL / 4096UL * 2UL;
      uint8_t pct = mv > 4200 ? 100 : (mv < 3300 ? 0 : (uint8_t)((mv - 3300) * 100 / 900));
      uint8_t stp[2] = {0x00, pct};  // 0x00 = battery state ok/discharge
      kiss_send(0x27, stp, 2);
      break;
    }
    case 0x0B: {  // CMD_BOARD / identity: reply "MICR" style name (python records only CMD_PLATFORM/MCU; harmless)
      break;
    }
    case 0x00:  // CMD_DATA: host -> radio; payload = the RNS packet, unescaped
      if (radio_on && len > 0) tx_rns_packet(crns::ByteView{payload, len});
      break;
    default:
      break;  // promisc/random/stats: drained silently in v1
  }
}

// ---- KISS bytes from whichever host transport -> frames ------------------
static void feed_kiss(uint8_t byte) {
  size_t n = cmd_decoder.feed(byte, crns::MutableByteView{cmd_buf, sizeof cmd_buf}, &cmd_byte);
  if (n > 0) handle_host_frame(cmd_byte, cmd_buf, n);
}

static void poll_tcp_host() {
  if (!tcp_mode) return;
  // reconnect with 1..30 s backoff once WiFi is up
  if (WiFi.status() != WL_CONNECTED) {
    if (wifi_seen_up) { Serial.println("[wifi] lost association"); wifi_seen_up = false; }
    host_client.stop();
    return;
  }
  if (!wifi_seen_up) {
    wifi_seen_up = true;
    Serial.printf("[wifi] associated, ip=%s\n", WiFi.localIP().toString().c_str());
    reconnect_at = 0;  // try immediately
  }
  if (!host_client.connected()) {
    host_client.stop();
    uint32_t now = millis();
    if (reconnect_at == 0 || (int32_t)(now - reconnect_at) >= 0) {
      Serial.printf("[tcp] connecting to %s:%u ... ", target_host.c_str(), (unsigned)target_port);
      host_client.setTimeout(5000);  // cap the blocking connect (default 30 s)
      bool ok = host_client.connect(target_host.c_str(), target_port);
      Serial.println(ok ? "connected" : "failed");
      if (ok) {
        reconnect_backoff_ms = 1000;
        led(true);
      } else {
        host_client.stop();
        reconnect_at = now + reconnect_backoff_ms;
        reconnect_backoff_ms = reconnect_backoff_ms >= 15000 ? 30000 : reconnect_backoff_ms * 2;
      }
    }
    return;
  }
  int avail = host_client.available();
  while (avail-- > 0) {
    int b = host_client.read();
    if (b < 0) break;
    feed_kiss((uint8_t)b);
  }
}

// ---- USB-CDC console (provisioning) + CDC KISS ----------------------------

static char console_line[128];
static size_t console_len = 0;
// "+++" escape (modem-style). A KISS host opens every frame with FEND
// (0xC0), so a '+' run that follows >= 1 s of CDC silence and ends with a
// line break can only be an operator — payload bytes never qualify.
static uint8_t plus_run = 0;
static bool plus_run_quiet = false;
static uint32_t last_cdc_byte_ms = 0;

static void console_help() {
  Serial.println("commands: wifi <ssid> <psk> | target <host> <port> | show | kiss | reboot | help");
  Serial.println("  'wifi' / 'target' with no args clears the value; 'reboot' applies.");
}

static void console_show() {
  String ssid = prefs.getString("ssid", "");
  Serial.printf("mode:    %s\n", tcp_mode ? "TCP (KISS over WiFi -> crnsd)" : "CDC (KISS over USB)");
  Serial.printf("wifi:    %s %s\n", ssid.length() ? ssid.c_str() : "(unset)",
                prefs.getString("psk", "").length() ? "psk=********" : "");
  Serial.printf("target:  %s:%u\n", prefs.getString("host", "").length() ? prefs.getString("host", "").c_str() : "(unset)",
                (unsigned)prefs.getUShort("port", 0));
  Serial.printf("link:    wifi=%s tcp=%s drops=%u radio=%s\n",
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "down",
                host_client.connected() ? "connected" : "down", (unsigned)tcp_drops,
                radio_on ? "on" : "off");
}

static void console_exec(const char* line) {
  String s = line;
  s.trim();
  if (s.isEmpty()) return;
  int sp = s.indexOf(' ');
  String cmd = sp < 0 ? s : s.substring(0, sp);
  String rest = sp < 0 ? "" : s.substring(sp + 1);
  rest.trim();
  if (cmd == "help") {
    console_help();
  } else if (cmd == "show") {
    console_show();
  } else if (cmd == "reboot") {
    Serial.println("rebooting...");
    delay(200);
    ESP.restart();
  } else if (cmd == "kiss") {
    if (tcp_mode) {
      Serial.println("TCP transport is active: CDC stays a console (clear the target + reboot for CDC KISS).");
    } else {
      Serial.println("CDC -> KISS mode. (+++ returns here.)");
      cdc_kiss = true;
    }
  } else if (cmd == "wifi") {
    int sp2 = rest.indexOf(' ');
    if (rest.isEmpty()) {
      prefs.remove("ssid"); prefs.remove("psk");
      Serial.println("wifi credentials cleared.");
    } else if (sp2 < 0) {
      Serial.println("usage: wifi <ssid> <psk>");
    } else {
      prefs.putString("ssid", rest.substring(0, sp2));
      prefs.putString("psk", rest.substring(sp2 + 1));
      Serial.printf("wifi ssid '%s' stored (psk masked). 'reboot' applies.\n",
                    rest.substring(0, sp2).c_str());
    }
  } else if (cmd == "target") {
    int sp2 = rest.indexOf(' ');
    String host = sp2 < 0 ? rest : rest.substring(0, sp2);
    String port = sp2 < 0 ? "" : rest.substring(sp2 + 1);
    if (rest.isEmpty()) {
      prefs.remove("host"); prefs.remove("port");
      Serial.println("target cleared: reboot returns to CDC KISS.");
    } else if (sp2 < 0 || port.isEmpty() || host.length() > 63) {
      Serial.println("usage: target <host> <port>   (host <= 63 chars)");
    } else {
      long p = port.toInt();
      if (p < 1 || p > 65535) { Serial.println("port out of range"); return; }
      prefs.putString("host", host);
      prefs.putUShort("port", (uint16_t)p);
      Serial.printf("target %s:%u stored. 'reboot' applies.\n", host.c_str(), (unsigned)p);
      return;
    }
  } else {
    Serial.printf("unknown command '%s' — 'help'\n", cmd.c_str());
  }
}

static void poll_cdc() {
  while (Serial.available() > 0) {
    int b = Serial.read();
    if (b < 0) break;
    uint8_t c = (uint8_t)b;
    uint32_t now = millis();
    uint32_t gap = now - last_cdc_byte_ms;
    last_cdc_byte_ms = now;
    if (c == '+') {
      if (plus_run == 0) plus_run_quiet = (gap >= 1000);
      if (plus_run < 255) plus_run++;
    } else {
      bool escaped = (plus_run >= 3 && plus_run_quiet && (c == '\r' || c == '\n'));
      plus_run = 0;
      if (escaped && !tcp_mode && cdc_kiss) {
        cdc_kiss = false;
        console_len = 0;
        Serial.println("\r\n[microretcon] console (KISS paused; 'kiss' resumes, 'help' lists commands)");
        continue;
      }
    }
    if (tcp_mode || !cdc_kiss) {  // console line
      if (c == '\r' || c == '\n') {
        if (console_len > 0) { console_line[console_len] = 0; console_exec(console_line); console_len = 0; }
      } else if (console_len < sizeof console_line - 1) {
        console_line[console_len++] = (char)c;
      }
      continue;
    }
    feed_kiss(c);
  }
}

void setup() {
  Serial.begin(115200);
  rgbLedWrite(BOARD_LED, 0, 0, 40);  // blue = booting
  delay(300);

  SPI.begin(RADIO_SCLK_PIN, RADIO_MISO_PIN, RADIO_MOSI_PIN);
  int st = begin_radio();
  radio.standby();  // stay down until the host commands RADIO_STATE_ON
  pinMode(RADIO_DIO1_PIN, INPUT);
  attachInterrupt(digitalPinToInterrupt(RADIO_DIO1_PIN), on_dio1, RISING);

  prefs.begin("microretcon", false);
  target_host = prefs.getString("host", "");
  target_port = prefs.getUShort("port", 0);
  String ssid = prefs.getString("ssid", "");
  String psk = prefs.getString("psk", "");
  tcp_mode = (ssid.length() > 0 && target_host.length() > 0 && target_port > 0);

  Serial.println("\n=== microRETCON T3-S3 rnode fw (crns framer + RadioLib SX1262) ===");
  Serial.printf("chip=%s flash=%u MB psram=%s build=%s %s\n", ESP.getChipModel(),
                ESP.getFlashChipSize() / 1024 / 1024, psramFound() ? "yes" : "no",
                __DATE__, __TIME__);
  if (tcp_mode) {
    cdc_kiss = false;  // CDC is the console while KISS rides TCP
    WiFi.mode(WIFI_STA);
    WiFi.setHostname("t3s3-rnode");
    WiFi.begin(ssid.c_str(), psk.c_str());
    Serial.printf("mode: TCP — joining '%s', KISS -> %s:%u (CDC = console, 'help')\n",
                  ssid.c_str(), target_host.c_str(), (unsigned)target_port);
  } else {
    Serial.println("=== RNode KISS responder live on USB CDC ('+++' for the console) ===");
  }
}

void loop() {
  poll_cdc();
  poll_tcp_host();
  poll_air_rx();
  delay(1);
}
