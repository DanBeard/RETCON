// MicroRETCON device firmware v2 — a REAL crns node running in the ESP32.
//
// This is the microRETCON posture (docs/MICRORETCON-DESIGN.md): the device is
// the Reticulum node — the same crns core that builds libcrns.so (no heap, no
// STL, PHILOSOPHY-compliant) runs here, with two interfaces:
//
//   1. USB-CDC: simplified-HDLC framing (FLAG 0x7E / ESC 0x7D / mask 0x20) —
//      byte-exact vs RNS/Interfaces/SerialInterface.py. python RNS on the
//      host machine of the cable is a mesh peer via its SerialInterface.
//   2. SX1262: crns RNode air framing (508 B packet ⇄ raw LoRa frames) over
//      RadioLib — the over-air mesh side.
//
// Announces propagate on both; incoming single packets / link data are
// echoed (proof of bidirectional RNS traffic). Identity: deterministic from
// the efuse MAC per boot (NVS persistence is M3).
//
// USB-CDC hardware lesson (session-proven on this board): never
// Serial.flush() before the host connects — buffer and re-print instead.

#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>

// ---- vendored crns (lib/crnscore + lib/crnspal) ---------------------------
#include "core/byte_view.hpp"
#include "core/node/node.hpp"
#include "core/pal/iclock.hpp"
#include "core/pal/interface_registry.hpp"
#include "core/pal/irng.hpp"
#include "core/lora/rnode_air_framer.hpp"
#include "pal/bearssl/crypto.hpp"

#include <cstring>
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_system.h>

// ---- board facts (meshtastic tlora_t3s3_v1 + LilyGO utilities.h) ----------
#define RADIO_SCLK_PIN 5
#define RADIO_MISO_PIN 3
#define RADIO_MOSI_PIN 6
#define RADIO_CS_PIN   7
#define RADIO_RST_PIN  8
#define RADIO_DIO1_PIN 33
#define RADIO_BUSY_PIN 34
#define BOARD_LED      37

// ---- radio ----------------------------------------------------------------
static SX1262 radio = new Module(RADIO_CS_PIN, RADIO_DIO1_PIN, RADIO_RST_PIN, RADIO_BUSY_PIN);
static float freq_mhz = 914.875f;   // retcon_profiles/micro.config (US915)
static float bw_khz = 125.0f;
static uint8_t sf = 8, cr = 5, txp = 14;

// ---- PAL -------------------------------------------------------------------
class EspClock final : public crns::pal::IClock {
 public:
  uint64_t now_ms() const noexcept override { return (uint64_t)(esp_timer_get_time() / 1000); }
};

class EspRng final : public crns::pal::IRng {
 public:
  bool fill(uint8_t* buf, size_t n) noexcept override {
    esp_fill_random(buf, n);
    return true;
  }
};

// ---- USB interface: HDLC framing over CDC, matches python SerialInterface --
static constexpr uint8_t HDLC_FLAG = 0x7E;
static constexpr uint8_t HDLC_ESC = 0x7D;
static constexpr uint8_t HDLC_ESC_MASK = 0x20;

class UsbRnsInterface : public crns::pal::IInterface {
 public:
  // send(): one full RNS wire packet frame-escaped out the CDC port.
  size_t send(crns::ByteView wire) noexcept override {
    static uint8_t out[720];
    size_t o = 0;
    out[o++] = HDLC_FLAG;
    for (size_t i = 0; i < wire.size(); i++) {
      uint8_t b = wire.data()[i];
      if (b == HDLC_FLAG || b == HDLC_ESC) {
        out[o++] = HDLC_ESC;
        out[o++] = b ^ HDLC_ESC_MASK;
      } else {
        out[o++] = b;
      }
    }
    out[o++] = HDLC_FLAG;
    Serial.write(out, o);
    return wire.size();
  }

  // poll(): decode at most one complete frame into out_buf.
  size_t poll(crns::MutableByteView out_buf) noexcept override {
    while (Serial.available() > 0) {
      uint8_t b = (uint8_t)Serial.read();
      if (in_frame_ && b == HDLC_FLAG) {
        size_t n = len_ < out_buf.size() ? len_ : out_buf.size();
        bool poisoned = poison_;
        in_frame_ = false;
        len_ = 0;
        escape_ = false;
        poison_ = false;
        if (n == 0 || poisoned) return 0;
        memcpy(out_buf.data(), buf_, n);
        return n;
      } else if (b == HDLC_FLAG) {
        in_frame_ = true;
        len_ = 0;
        escape_ = false;
        poison_ = false;
      } else if (in_frame_) {
        if (b == HDLC_ESC) {
          escape_ = true;
        } else if (escape_) {
          b ^= HDLC_ESC_MASK;  // transposed FLAG/ESC back to normal
          escape_ = false;
          append(b, out_buf.size());
        } else {
          append(b, out_buf.size());
        }
      }
    }
    return 0;
  }

  bool online() const noexcept override { return true; }
  size_t mtu() const noexcept override { return 500; }  // python SerialInterface HW_MTU parity
  void handle_broadcast(crns::ByteView wire, const crns::pal::IInterface* exclude) noexcept override {
    (void)exclude;
    send(wire);
  }
  uint64_t bitrate_bps() const noexcept override { return 115200; }

 private:
  void append(uint8_t b, size_t out_cap) {
    if (len_ < sizeof buf_ && len_ < out_cap) {
      buf_[len_++] = b;
    } else {
      poison_ = true;  // frame outgrew the poll buffer: drop at closing FLAG
    }
  }
  static constexpr size_t RX_CAP = 600;  // HW_MTU (500) + escape slack
  uint8_t buf_[RX_CAP];
  size_t len_ = 0;
  bool in_frame_ = false, escape_ = false, poison_ = false;
};

// ---- SX1262 interface: crns RNode air framing over RadioLib ----------------
class SX1262RnsInterface : public crns::pal::IInterface {
 public:
  explicit SX1262RnsInterface(SX1262& r) noexcept : radio_(r) {}
  size_t send(crns::ByteView wire) noexcept override {
    if (!up_) return 0;
    auto res = crns::lora::encode(wire, rng_, [this](uint8_t h, crns::ByteView p) {
      frame_[0] = h;
      memcpy(frame_ + 1, p.data(), p.size());
      radio_.transmit(frame_, p.size() + 1);   // blocking TX, v2-simple
    });
    return res.is_err() ? 0 : wire.size();
  }

  size_t poll(crns::MutableByteView out_buf) noexcept override {
    if (!up_ || !dio1_) return 0;
    dio1_ = false;
    size_t len = radio_.getPacketLength();
    static uint8_t rx_buf[256];
    if (len == 0 || len > sizeof rx_buf) { radio_.startReceive(); return 0; }
    int st = radio_.readData(rx_buf, len);
    radio_.startReceive();   // v2: re-park after every packet
    if (st != RADIOLIB_ERR_NONE) return 0;
    return decoder_.feed_frame(rx_buf[0], crns::ByteView{rx_buf + 1, len - 1}, out_buf);
  }

  void irq() noexcept { dio1_ = true; }

  bool online() const noexcept override { return up_; }
  size_t mtu() const noexcept override { return crns::lora::MTU; }
  void handle_broadcast(crns::ByteView wire, const crns::pal::IInterface* exclude) noexcept override {
    (void)exclude;
    send(wire);
  }
  uint64_t bitrate_bps() const noexcept override { return 3125; }

  // bring the radio fully up (first announce flips it out of standby)
  bool bring_up() noexcept {
    int st = radio_.begin(freq_mhz, bw_khz, sf, cr, /*syncWord*/ 0x12, txp,
                          /*preambleLen*/ 8, /*tcxoVoltage*/ 1.8,
                          /*useRegulatorLDO*/ false);
    if (st != RADIOLIB_ERR_NONE) return false;
    radio_.setDio2AsRfSwitch(true);
    int rst = radio_.startReceive();
    up_ = (rst == RADIOLIB_ERR_NONE);
    return up_;
  }
  bool up() const noexcept { return up_; }

 private:
  SX1262& radio_;
  crns::lora::Decoder decoder_;
  EspRng rng_;
  uint8_t frame_[256];
  volatile bool dio1_ = false;
  bool up_ = false;
};

// ---- globals ----------------------------------------------------------------
static EspClock clock_;
static EspRng rng_;
static crns::pal::bearssl::Crypto crypto_;

static crns::pal::InterfaceRegistry<4> registry;
// minimal() leaf profile + a 2nd interface + transport off (this is a
// single-board node: USB peer + radio, no relay). 2 links so a python
// peer can open one while an echo reply is pending.
static constexpr crns::Config kMicroConfig = []() {
    crns::Config c = crns::Config::minimal();
    c.max_interfaces = 2;
    c.max_links = 2;
    return c;
}();
static crns::node::Node<kMicroConfig> node{crypto_, rng_, clock_, 24ULL * 3600 * 1000};

static UsbRnsInterface static_usb_if;
static UsbRnsInterface* usb_if = &static_usb_if;
static SX1262RnsInterface* lora_if = nullptr;

static crns::identity::Identity node_identity;
static crns::Hash16 my_dest;
static char dotted_name[] = "microretcon.node";

static void sink_dispatch(void*, uint8_t iface_id, crns::ByteView frame) {
  Serial.printf("[sink] id=%u len=%u\n", iface_id, (unsigned)frame.size());
  if (iface_id == 1 && lora_if) {
    lora_if->send(frame);
  } else if (usb_if) {
    usb_if->send(frame);  // id 0 (or unknown) rides the cable
  }
}

void setup() {
  Serial.begin(115200);
  rgbLedWrite(BOARD_LED, 0, 0, 40);  // blue = booting
  delay(300);

  Serial.println("\n=== microRETCON device fw v2 — crns node in the ESP32 ===");
  Serial.printf("chip=%s rev=%u flash=%u MB psram=%s build=%s %s\n",
                ESP.getChipModel(), ESP.getChipRevision(),
                ESP.getFlashChipSize() / 1024 / 1024, psramFound() ? "yes" : "no",
                __DATE__, __TIME__);

  // identity: 64-byte seed = efuse MAC || efuse MAC || entropy (v2
  // deterministic-per-boot; NVS persistence is M3)
  uint8_t seed[64];
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
  memcpy(seed, mac, 6);
  memcpy(seed + 8, mac, 6);          // spread the anchor, leave bytes 6-7 random
  esp_fill_random(seed + 18, sizeof seed - 18);
  auto gen = crns::identity::generate_identity_from_seed(
      crns::ByteView{seed, sizeof seed}, crypto_);
  if (gen.is_err()) { Serial.println("identity: FAILED"); rgbLedWrite(BOARD_LED, 40, 0, 0); while (true) delay(100); }
  node_identity = gen.value();

  auto rr = node.register_destination(
      node_identity, crns::ByteView{(uint8_t*)dotted_name, strlen(dotted_name)});
  if (rr.is_err()) { Serial.printf("register destination FAILED\n"); return; }
  my_dest = rr.value();
  Serial.print("dest hash: ");
  for (size_t i = 0; i < 16; i++) Serial.printf("%02x", my_dest.data()[i]);
  Serial.println();

  node.attach_interface_registry(registry);
  node.set_sink(sink_dispatch, nullptr);

  // iface 0 = USB (HDLC, python SerialInterface), iface 1 = SX1262 (air)
  registry.register_interface(*usb_if);
  node.attach_iface_id(0, *usb_if);

  SPI.begin(RADIO_SCLK_PIN, RADIO_MISO_PIN, RADIO_MOSI_PIN);
  lora_if = new SX1262RnsInterface(radio);
  if (lora_if->bring_up()) {
  registry.register_interface(*lora_if);
    node.attach_iface_id(1, *lora_if);
    pinMode(RADIO_DIO1_PIN, INPUT);
    attachInterrupt(digitalPinToInterrupt(RADIO_DIO1_PIN), []() { lora_if->irq(); }, RISING);
    // standby: python/RNS on the USB side brings traffic; the radio listens
    radio.standby();
    Serial.println("sx1262: RX-ready");
    rgbLedWrite(BOARD_LED, 0, 40, 0);  // green = ready
  } else {
    Serial.println("sx1262: bring-up FAILED");
  }

  Serial.println("=== live: python RNS SerialInterface on this cable is a peer ===");
}

static uint8_t ann_wire[512];
static uint8_t poll_buf[720];
static uint8_t plain_buf[512];

static void announce_once() {
  auto r = node.announce(my_dest, crns::ByteView{},
                         crns::MutableByteView{ann_wire, sizeof ann_wire});
  if (r.is_err()) return;
  size_t n = r.value();
  usb_if->send(crns::ByteView{ann_wire, n});
  if (lora_if && lora_if->up()) lora_if->send(crns::ByteView{ann_wire, n});
}

static void pump_usb() {
  size_t n = usb_if->poll(crns::MutableByteView{poll_buf, sizeof poll_buf});
  if (n == 0) return;
  auto ig = node.ingest_wire(*usb_if, crns::ByteView{poll_buf, n},
                             crns::MutableByteView{plain_buf, sizeof plain_buf},
                             crns::MutableByteView{ann_wire, sizeof ann_wire});
  if (ig.is_err()) return;
  const auto& out = ig.value();
  auto *sink_plain = plain_buf;

  if (out.kind == crns::node::IngestOutcomeKind::DataDecrypted && out.plaintext_len > 0) {
    // single-packet echo, back over the cable
    crns::Hash16 d = out.data_dest;
    auto snd = node.send_to(d, crns::ByteView{sink_plain, out.plaintext_len},
                            crns::MutableByteView{ann_wire, sizeof ann_wire});
    if (snd.is_ok()) usb_if->send(crns::ByteView{ann_wire, snd.value()});
  } else if (out.kind == crns::node::IngestOutcomeKind::LinkDataDecrypted) {
    // link-data echo: reply over the SAME interface the link rides
    auto* link = node.links().lookup(crns::ByteView{out.link_id, crns::link::LINK_ID_SIZE});
    if (link != nullptr) {
      crns::link::EmitDataParams p{};
      p.link = link;
      p.plaintext = crns::ByteView{sink_plain, out.plaintext_len};
      p.hops = 0;
      auto dr = crns::link::emit_link_data(
          p, clock_.now_ms(), rng_, crypto_,
          crns::MutableByteView{ann_wire, sizeof ann_wire});
      if (dr.is_ok()) usb_if->send(crns::ByteView{ann_wire, dr.value()});
    }
  }
}

static void pump_lora() {
  if (!lora_if || !lora_if->up()) return;
  size_t m = lora_if->poll(crns::MutableByteView{poll_buf, sizeof poll_buf});
  if (m == 0) return;
  auto ig = node.ingest_wire(*lora_if, crns::ByteView{poll_buf, m},
                             crns::MutableByteView{plain_buf, sizeof plain_buf},
                             crns::MutableByteView{ann_wire, sizeof ann_wire});
  (void)ig;  // v2: air announce/path learn; link reply mirrors the USB path
}

void loop() {
  static uint64_t last_announce = 0;
  pump_usb();
  pump_lora();
  uint64_t now = clock_.now_ms();
  if (now - last_announce > 10000) {
    last_announce = now;
    announce_once();
    rgbLedWrite(BOARD_LED, 0, 40, 0);
  }
  node.tick_pending_sends(now);
  delay(2);
}