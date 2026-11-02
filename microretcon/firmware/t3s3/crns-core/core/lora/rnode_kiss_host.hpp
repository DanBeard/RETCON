#pragma once
// Requirements: docs/plan/rnode-framer-requirements.md §R4
//
// L2 — RNode KISS control layer, the command-set slice beyond CMD_DATA
// (data path) and beyond the one-shot radio-init writes already covered
// by pal/rnode/rnode_interface.hpp (CMD_FREQUENCY..CMD_RADIO_STATE).
// Pure logic — no I/O, no virtual, no heap, no STL, no threads
// (PHILOSOPHY.md constraints), the same shape as core/kiss/kiss_framer.hpp
// and core/lora/rnode_air_framer.hpp: a platform adapter feeds bytes in
// and gets typed events out, or hands a request struct in and gets
// framed bytes out.
//
// Scope, byte-exact vs RNode_Firmware master d39339f and RNS 1.3.8's
// RNodeInterface.py (both vendored locally, cited by line below):
//
//   CMD_DETECT (0x08)      host->fw DETECT_REQ (0x73), fw->host DETECT_RESP
//                          (0x46) or any other byte = not detected.
//                          (RNode_Firmware.ino:991-996, Utilities.h:1183-1186;
//                          RNodeInterface.py:1128-1132)
//   CMD_FW_VERSION (0x50)  host->fw query byte 0x00; fw->host 2 raw bytes
//                          (major, minor), used for the version gate
//                          below. (RNodeInterface.py:487 combined detect
//                          probe, :834-847)
//   CMD_READY (0x0F)       both directions: host sends a poll byte, fw
//                          replies with kiss_indicate_ready() (payload
//                          0x01) iff !queue_full(), else
//                          kiss_indicate_not_ready() (payload 0x00).
//                          (RNode_Firmware.ino:1003-1007, Utilities.h
//                          :1157-1167) RNS's own host never polls this
//                          (it only reacts to the async push,
//                          RNodeInterface.py:1096) — the framer exposes
//                          the poll so an adapter *can* ask.
//   CMD_PROMISC (0x0E)     host->fw enable/disable byte; exposed for
//                          completeness (RNode_Firmware.ino:997-1002) but
//                          NOT wired into any default init path — §R7
//                          non-goal: promiscuous truncates at SINGLE_MTU
//                          on the firmware side and is not the interop
//                          mode this codec reassembles.
//
// Version gate: REQUIRED_FW_VER_MAJ=1 / REQUIRED_FW_VER_MIN=52
// (RNodeInterface.py:119-120), gate logic verbatim from
// validate_firmware() (RNodeInterface.py:647-651): a newer major is
// always accepted; the same major additionally needs minor >= required;
// anything older is rejected.
//
// Escape-order open question (requirements doc, resolved): CMD_DATA's
// KISS envelope for these command frames reuses
// crns::kiss::encode_frame, already checking FEND before FESC — pinned
// by reuse, not by inventing a second encoder.
//
// DECODE MECHANISM: core/kiss/kiss_framer.hpp's Decoder normally drains
// every non-CMD_DATA command frame silently (by design — RNS does the
// same for frames it doesn't care about). To observe CMD_DETECT /
// CMD_FW_VERSION / CMD_READY responses at all, ControlDecoder below
// runs a second Decoder instance, in `CaptureAllCommands` mode, over
// the SAME raw byte stream a KissInterface is already decoding for
// CMD_DATA. This is safe: KISS framing carries no cross-frame state a
// second independent parser could desync from — each decoder is a
// pure function of the bytes seen so far, so two decoders can each
// track their own frame boundaries over one shared byte stream.

#include "core/byte_view.hpp"
#include "core/kiss/kiss_framer.hpp"

#include <cstddef>
#include <cstdint>

namespace crns::lora {

// Command bytes this layer drives or observes. Framing.h is the source;
// only the ones this file touches are named here (radio-init commands
// live in pal/rnode/rnode_interface.hpp; the data path's CMD_DATA=0x00
// lives in core/kiss/kiss_framer.hpp).
inline constexpr uint8_t CMD_DETECT = 0x08;
inline constexpr uint8_t CMD_PROMISC = 0x0E;
inline constexpr uint8_t CMD_READY = 0x0F;
inline constexpr uint8_t CMD_FW_VERSION = 0x50;

inline constexpr uint8_t DETECT_REQ = 0x73;
inline constexpr uint8_t DETECT_RESP = 0x46;

// RNodeInterface.py:119-120.
inline constexpr uint8_t REQUIRED_FW_VER_MAJ = 1;
inline constexpr uint8_t REQUIRED_FW_VER_MIN = 52;

// validate_firmware(), RNodeInterface.py:647-651, verbatim: a strictly
// newer major is always fine; the required major additionally needs at
// least the required minor; anything else fails the gate.
constexpr bool firmware_supported(uint8_t major, uint8_t minor) noexcept {
    if (major > REQUIRED_FW_VER_MAJ) {
        return true;
    }
    if (major == REQUIRED_FW_VER_MAJ) {
        return minor >= REQUIRED_FW_VER_MIN;
    }
    return false;
}

// --- Host -> device encode -------------------------------------------

// FEND | CMD_DETECT | DETECT_REQ | FEND (RNodeInterface.py:487).
inline size_t encode_detect_request(crns::MutableByteView out) noexcept {
    return crns::kiss::encode_frame(CMD_DETECT, crns::ByteView{&DETECT_REQ, 1}, out);
}

// FEND | CMD_FW_VERSION | 0x00 | FEND — the query byte RNS sends
// alongside CMD_DETECT (RNodeInterface.py:487); the reply is the 2-byte
// (major, minor) payload `classify()` below turns into FirmwareVersion.
inline size_t encode_fw_version_query(crns::MutableByteView out) noexcept {
    constexpr uint8_t query = 0x00;
    return crns::kiss::encode_frame(CMD_FW_VERSION, crns::ByteView{&query, 1}, out);
}

// FEND | CMD_READY | 0x00 | FEND — ask the device whether its outgoing
// queue is full. The payload byte's value is irrelevant to the
// firmware (RNode_Firmware.ino:1003-1007 only checks `command`), but a
// KISS frame needs at least one content byte to close.
inline size_t encode_ready_poll(crns::MutableByteView out) noexcept {
    constexpr uint8_t probe = 0x00;
    return crns::kiss::encode_frame(CMD_READY, crns::ByteView{&probe, 1}, out);
}

// FEND | CMD_PROMISC | (0x01|0x00) | FEND. Exposed per §R4's table but
// deliberately not called by any init path in this codebase — see the
// file header's §R7 note. An adapter that has a real use for
// promiscuous capture may call this directly.
inline size_t encode_promisc(bool enable, crns::MutableByteView out) noexcept {
    const uint8_t v = enable ? uint8_t{0x01} : uint8_t{0x00};
    return crns::kiss::encode_frame(CMD_PROMISC, crns::ByteView{&v, 1}, out);
}

// --- Device -> host decode --------------------------------------------

enum class ControlEvent : uint8_t {
    None,             // not one of the events this layer classifies
    Detected,         // CMD_DETECT, payload == DETECT_RESP
    NotDetected,      // CMD_DETECT, payload != DETECT_RESP
    FirmwareVersion,  // CMD_FW_VERSION, 2-byte (major, minor) payload
    Ready,            // CMD_READY, payload == 0x01 (queue not full)
    NotReady,         // CMD_READY, payload == 0x00 (queue full)
};

struct DecodedControl {
    ControlEvent kind = ControlEvent::None;
    uint8_t major = 0;  // valid iff kind == FirmwareVersion
    uint8_t minor = 0;  // valid iff kind == FirmwareVersion
};

// Interpret one already-decoded (command, payload) pair. `payload` is
// the full content of the closed frame (escaping already undone by the
// Decoder that produced it).
inline DecodedControl classify(uint8_t command, crns::ByteView payload) noexcept {
    DecodedControl out{};
    if (command == CMD_DETECT && payload.size() >= 1) {
        out.kind = (payload.data()[0] == DETECT_RESP) ? ControlEvent::Detected
                                                        : ControlEvent::NotDetected;
        return out;
    }
    if (command == CMD_FW_VERSION && payload.size() >= 2) {
        out.kind = ControlEvent::FirmwareVersion;
        out.major = payload.data()[0];
        out.minor = payload.data()[1];
        return out;
    }
    if (command == CMD_READY && payload.size() >= 1) {
        out.kind = (payload.data()[0] != 0) ? ControlEvent::Ready : ControlEvent::NotReady;
        return out;
    }
    return out;  // kind == None: not one of ours (CMD_STAT_*, etc.)
}

// Stateful byte-at-a-time control-frame decoder. One instance per
// receive direction, run over the same raw byte stream a KissInterface
// is decoding for CMD_DATA — see the file header for why that's safe.
// `MaxPayload` only needs to hold the largest payload this layer reads
// (2 bytes, CMD_FW_VERSION); a small default keeps the footprint tiny.
template <size_t MaxPayload = 8>
class ControlDecoder {
public:
    constexpr ControlDecoder() noexcept = default;

    // Feed one raw byte. Returns a DecodedControl with kind != None
    // when a control frame this layer recognizes just closed; kind ==
    // None otherwise (mid-frame, a CMD_DATA frame, or an unrecognized
    // command — all silently absorbed, same as the underlying Decoder).
    DecodedControl feed(uint8_t byte) noexcept {
        uint8_t buf[MaxPayload]{};
        uint8_t command = crns::kiss::CMD_UNKNOWN;
        size_t n = decoder_.feed(byte, crns::MutableByteView{buf, sizeof buf}, &command);
        if (n == 0) {
            return DecodedControl{};
        }
        return classify(command, crns::ByteView{buf, n});
    }

    void reset() noexcept {
        decoder_.reset();
    }

private:
    crns::kiss::Decoder<MaxPayload, /*FullCommandByte=*/true, /*CaptureAllCommands=*/true> decoder_{};
};

}  // namespace crns::lora
