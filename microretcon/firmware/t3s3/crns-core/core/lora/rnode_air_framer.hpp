#pragma once
// Requirements: docs/plan/rnode-framer-requirements.md
//
// L1 — RNode air framing. Pure logic — no I/O, no virtual dispatch, no
// heap, no STL containers, no threads (PHILOSOPHY.md constraints), exactly
// like core/kiss/kiss_framer.hpp. This is the *other* half of "RNode" —
// kiss_framer.hpp + pal/rnode/rnode_interface.hpp already cover L2 (the
// KISS-flavoured host<->device command/data framing over a serial byte
// stream); this file covers L1, the raw-LoRa-frame split/reassembly
// scheme stock RNode firmware uses to carry one RNS packet (up to 508 B)
// over one or two raw LoRa frames (each capped at 255 B by the PHY).
//
// L1 is needed by transports L2 is not: a direct-attach radio (e.g. an
// SX1262 driven over SPI, no serial KISS link between framer and chip)
// still needs the split/reassembly state machine, just not the KISS
// envelope. A classic USB/serial RNode needs both layers stacked: L2
// unwraps KISS CMD_DATA frames into raw LoRa frames, then L1 reassembles
// those into RNS packets (and vice versa on TX).
//
// THE ADAPTER'S JOB — this codec deliberately owns everything except two
// primitive operations, so a new hardware platform's LoRa support is
// "two callbacks + chip config", not a hand-rolled protocol:
//
//   on_air_send(frame)  — hand one encoded frame's header+payload bytes
//                          (<= SINGLE_MTU total) to the radio chip's TX
//                          path and start transmission. `encode()` below
//                          calls this once (no split) or twice (split);
//                          when twice, the two calls MUST reach the air
//                          back-to-back with no other traffic between —
//                          stock firmware does this by holding the radio
//                          IRQ/queue for the pair (RNode_Firmware.ino
//                          transmit(), :716-748), and receivers rely on
//                          that ordering (see Decoder below).
//   on_air_recv(frame)  — hand each received raw frame's header+payload
//                          bytes to Decoder::feed_frame() in arrival
//                          order. The decoder does the reassembly; the
//                          adapter just needs to notice "I got a
//                          packet" (poll for a modem RX-done IRQ) and
//                          relay bytes.
//
// Everything else — split/no-split decision, the 4-bit seq nibble, the
// partial-stash flush rules, the 508 B window bound, escaping (that's
// L2's job) — lives here, tested once against firmware-derived fixtures,
// so every platform adapter is thin.
//
// WIRE FORMAT (verified against RNode_Firmware master d39339f,
// 2026-04-24 — the header byte precedes every raw frame's payload):
//
//   bit:  7 6 5 4 | 3 2 1 0
//         seq[3:0]| FLAGS
//         seq = 4-bit split-pair id, header >> 4 (Utilities.h:1222)
//         FLAGS bit0 = FLAG_SPLIT — this frame is one half of a pair;
//                      BOTH frames of a split pair carry the same
//                      header byte verbatim (transmit() reuses one
//                      local `header`, RNode_Firmware.ino:716-736).
//
// - Frame capacity: SINGLE_MTU (255) total on the air per frame = 1
//   header byte + up to FRAME_PAYLOAD_MAX (254) payload bytes. Split
//   decision: `size > SINGLE_MTU - HEADER_L` (Config.h:59-61,
//   RNode_Firmware.ino:718), i.e. a 254-byte payload goes unsplit,
//   255+ goes as two frames.
// - Window: MTU (508) = 2 x FRAME_PAYLOAD_MAX. This is the RX stash
//   ceiling (Config.h:165, `pbuf[MTU]`) and the number a framer-backed
//   IInterface::mtu() must report — not 255 (one raw frame) and not
//   500 (RNS's own default MTU). A packet over 508 B cannot be carried
//   by this scheme at all; encode() rejects it (PacketTooLarge).
// - The seq nibble is a fresh random value per packet, NOT a counter
//   (`header = random(256) & 0xF0`, RNode_Firmware.ino:717) — encode()
//   takes an injected crns::pal::IRng& so callers get the same
//   deterministic-seed testability as core's other codecs
//   (tests/fakes/deterministic_rng.hpp). A random collision between two
//   concurrent split pairs on a shared channel IS possible; the RX
//   flush rules below are the only disambiguation, by design (stock
//   firmware behaves the same way — this is not a bug to fix).
//
// RX STATE MACHINE (Decoder, below) — one partial-packet stash, keyed
// by seq nibble, exact flush rules from RNode_Firmware.ino:364-445
// (receive_callback):
//
//   1. split frame, no stash              -> stash it, keep waiting.
//   2. split frame, seq matches stash     -> append, deliver, clear stash.
//   3. split frame, seq differs from stash-> DISCARD stashed half, take
//      the new frame as the new first half (two nodes splitting
//      concurrently flush each other — under load, a lost part 2 is
//      the common case, not an edge case).
//   4. unsplit frame arrives with a stash pending -> DISCARD the stash,
//      deliver the unsplit frame normally (:425-434). This looks
//      wasteful but is required for wire-identical behaviour vs stock
//      firmware.
//   5. part 1 delivered, part 2 never arrives -> the packet is
//      atomically lost. No ACK/retransmit below RNS; that is the
//      Link/Resource layer's job, not this codec's (loud non-goal,
//      see docs/plan/rnode-framer-requirements.md §R7).
//
// NON-GOALS (see requirements doc §R7 for the full list): no
// ACK/retransmit, no reordering, no flow control beyond what the
// adapter chooses to build on `EncodeError`/stash state, no promiscuous
// mode (stock firmware truncates at SINGLE_MTU in promiscuous mode and
// does not reassemble — that mode is not wire-compatible with this
// codec and is out of scope), no flash bootstrap / ROM provisioning.
//
// Wire-compat tier: behaviour-exact (a pure function of its inputs,
// including the injected rng — same shape as core/kiss/kiss_framer.hpp
// and the PoW stamp determinism work, §120).

#include "core/byte_view.hpp"
#include "core/pal/irng.hpp"
#include "core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace crns::lora {

// One raw LoRa frame's total size ceiling (RNode_Firmware.ino Config.h
// SINGLE_MTU) and the 1-byte header that counts against it.
inline constexpr size_t SINGLE_MTU = 255;
inline constexpr size_t HEADER_L = 1;

// Payload bytes available in one raw frame once the header is
// subtracted. A packet this size or smaller never splits.
inline constexpr size_t FRAME_PAYLOAD_MAX = SINGLE_MTU - HEADER_L;  // 254

// The split window: the most an RNS packet can carry over this scheme
// (two raw frames' worth of payload). This is what a framer-backed
// IInterface::mtu() must report (§R5) — the medium's honest capacity,
// not the raw-frame size and not RNS's own default MTU.
inline constexpr size_t MTU = 2 * FRAME_PAYLOAD_MAX;  // 508

inline constexpr uint8_t FLAG_SPLIT = 0x01;

// §R6 airtime hook: the wire size of one raw frame carrying `payload_size`
// payload bytes (header included) — what a per-frame airtime model prices,
// one call per `on_air_send` invocation. `encode()`'s return value (1 or 2)
// gives the frame count for the whole packet; this gives the byte cost of
// each individual frame, so a caller doesn't have to hand-add HEADER_L.
// The actual airtime formula (SF/BW/CR -> time-on-air) is the host's
// model, not this codec's — this only exposes the two numbers it needs.
constexpr size_t frame_wire_bytes(size_t payload_size) noexcept {
    return HEADER_L + payload_size;
}

// RX state-machine sentinel: "no split pair currently stashed". The
// extracted 4-bit seq nibble can never equal this (Utilities.h /
// Framing.h SEQ_UNSET = 0xFF, compared against the nibble value).
inline constexpr uint8_t SEQ_UNSET = 0xFF;

// header >> 4, per Utilities.h:1222.
constexpr uint8_t seq_of(uint8_t header) noexcept {
    return static_cast<uint8_t>(header >> 4);
}

// header & FLAG_SPLIT != 0, per Framing.h's isSplitPacket().
constexpr bool is_split(uint8_t header) noexcept {
    return (header & FLAG_SPLIT) != 0;
}

enum class EncodeError : uint8_t {
    None,
    PacketTooLarge,  // packet.size() > MTU (508) — this scheme cannot carry it
};

// Encode `packet` (<= MTU bytes) as one or two raw LoRa frames and hand
// each to `on_air_send(header, payload)` in order — the adapter's whole
// TX-side job is to push exactly those bytes (header first, then
// payload) to the radio and key the transmission, back-to-back for a
// split pair (§R6 — no foreign traffic between the two calls).
//
// The seq nibble is drawn fresh from `rng` per call, matching stock
// firmware's `random(256) & 0xF0` (RNode_Firmware.ino:717) — inject a
// deterministic Rng in tests for byte-exact, reproducible fixtures.
//
// Returns err(PacketTooLarge) (and calls on_air_send zero times) if
// packet.size() exceeds MTU; otherwise ok(frame count) — 1 or 2, the
// same count the §R6 airtime hook needs to price the transmission.
template <class OnAirSend>
crns::Result<size_t, EncodeError>
encode(crns::ByteView packet, crns::pal::IRng& rng, OnAirSend&& on_air_send) noexcept {
    if (packet.size() > MTU) {
        return crns::Result<size_t, EncodeError>::err(EncodeError::PacketTooLarge);
    }
    uint8_t rand_byte = 0;
    rng.fill(&rand_byte, 1);
    const uint8_t header_base = static_cast<uint8_t>(rand_byte & 0xF0);

    if (packet.size() <= FRAME_PAYLOAD_MAX) {
        on_air_send(header_base, packet);
        return crns::Result<size_t, EncodeError>::ok(1);
    }

    const uint8_t header = static_cast<uint8_t>(header_base | FLAG_SPLIT);
    on_air_send(header, packet.prefix(FRAME_PAYLOAD_MAX));
    on_air_send(header, packet.suffix_from(FRAME_PAYLOAD_MAX));
    return crns::Result<size_t, EncodeError>::ok(2);
}

// RX reassembly. One instance per receive direction (per radio, not
// per peer — stock firmware has exactly one stash regardless of how
// many peers share the channel, which is exactly what makes rule 3
// above a real, load-bearing tradeoff rather than a corner case).
//
// Feed every received raw frame to `feed_frame`, in arrival order.
// It returns the size of a freshly-reassembled packet copied into
// `out_buf`, or 0 if this frame didn't complete one (more bytes
// needed, or the frame was consumed only to update/clear the stash).
//
// State: one seq nibble + one MTU-byte accumulation buffer + a length
// — fixed size, no heap, matching the requirements doc's pinned
// decision.
class Decoder {
public:
    constexpr Decoder() noexcept = default;

    size_t feed_frame(uint8_t header, crns::ByteView payload, crns::MutableByteView out_buf) noexcept {
        // A raw frame's payload can never legitimately exceed
        // FRAME_PAYLOAD_MAX (the PHY caps the whole frame, header
        // included, at SINGLE_MTU). A larger payload is a malformed
        // or hostile frame from the adapter's read path — reset the
        // stash and drop it rather than overrunning buf_.
        if (payload.size() > FRAME_PAYLOAD_MAX) {
            has_stash_ = false;
            return 0;
        }

        const uint8_t seq = seq_of(header);

        if (!is_split(header)) {
            // Rule 4: an unsplit frame always clears any pending
            // stash, whether or not one was present.
            has_stash_ = false;
            if (payload.size() > out_buf.size()) {
                return 0;  // caller's buffer too small; drop
            }
            std::memcpy(out_buf.data(), payload.data(), payload.size());
            return payload.size();
        }

        if (!has_stash_ || seq != stash_seq_) {
            // Rule 1: first half of a (possibly new) pair, or rule 3:
            // mismatched seq — discard the old half (if any) and take
            // this frame as the new first half. No delivery either way.
            stash(seq, payload);
            return 0;
        }

        // Rule 2: matching seq — this is the second half.
        const size_t total = stash_len_ + payload.size();
        has_stash_ = false;  // clear regardless of delivery outcome
        if (total > out_buf.size()) {
            return 0;  // caller's buffer too small; drop
        }
        std::memcpy(out_buf.data(), stash_, stash_len_);
        std::memcpy(out_buf.data() + stash_len_, payload.data(), payload.size());
        return total;
    }

    // Drop any pending partial packet. Adapters call this when the
    // link resets (e.g. radio re-init) so a stale half from before
    // the reset can't wrongly combine with a frame from after it.
    void reset() noexcept {
        has_stash_ = false;
    }

    bool has_stash() const noexcept {
        return has_stash_;
    }

private:
    void stash(uint8_t seq, crns::ByteView payload) noexcept {
        std::memcpy(stash_, payload.data(), payload.size());
        stash_len_ = payload.size();
        stash_seq_ = seq;
        has_stash_ = true;
    }

    uint8_t stash_[FRAME_PAYLOAD_MAX]{};
    size_t stash_len_ = 0;
    uint8_t stash_seq_ = SEQ_UNSET;
    bool has_stash_ = false;
};

}  // namespace crns::lora
