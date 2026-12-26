#pragma once
// §61: KISS frame codec. Pure logic — no I/O, no virtual, no state
// outside the caller-supplied Decoder instance.
//
// KISS is a byte-oriented frame protocol that wraps an arbitrary
// payload between two FEND (0xC0) delimiters. Bytes inside the
// payload that collide with FEND or FESC (0xDB) are escaped as
// FESC TFEND (0xDB 0xDC) and FESC TFESC (0xDB 0xDD) respectively.
//
// Frame layout on the wire:
//   FEND | (port << 4) | command | escape(payload) | FEND
//
// crns only emits data frames (command nibble = CMD_DATA = 0x00,
// port nibble = 0), and the decoder drains non-data command frames
// silently. This matches RNS/Interfaces/TCPInterface.py's
// kiss_framing=True path verbatim — see KISS.escape and the inline
// state machine around the "Read loop for KISS framing" comment.
//
// §R6 (cideband): the RNode interface (RNS/Interfaces/RNodeInterface.py)
// reuses KISS framing but places the FULL command byte after FEND
// (not the TNC port-nibble packing), and its command set extends past
// 0x0F (CMD_STAT_RX=0x21, CMD_ERROR=0x90, ...). `encode_frame` emits a
// frame with an arbitrary full command byte, and `Decoder<...,true>`
// (FullCommandByte) reads the command as the full byte so a non-data
// command whose low nibble is 0 (e.g. CMD_ERROR 0x90) is drained
// rather than emitted as a data frame. The data path (command 0x00)
// is identical in both modes, so RNode data frames round-trip through
// either decoder.
//
// Wire-compat tier: byte-equal (pure function of inputs). The same
// encode produces the same bytes that python's KISS.escape would.

#include "core/byte_view.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace crns::kiss {

inline constexpr uint8_t FEND = 0xC0;
inline constexpr uint8_t FESC = 0xDB;
inline constexpr uint8_t TFEND = 0xDC;
inline constexpr uint8_t TFESC = 0xDD;

inline constexpr uint8_t CMD_DATA = 0x00;
inline constexpr uint8_t CMD_UNKNOWN = 0xFF;

// Worst-case encoded size: every payload byte escapes to two on the
// wire, plus the leading FEND + command + trailing FEND.
inline constexpr size_t worst_case_encoded_size(size_t payload_len) noexcept {
    return 3 + payload_len * 2;
}

// Encode `payload` as a KISS frame with an arbitrary full command byte
// (RNode-style: FEND | command | escape(payload) | FEND). Used by the
// RNode radio-init path; data frames go through `encode` (command 0x00).
// Writes at most `out.size()` bytes; returns the number written, or 0 on
// overflow. `command` is written verbatim (NOT escaped — it is a single
// in-band byte that never collides with FEND/FESC in the valid range).
inline size_t
encode_frame(uint8_t command, crns::ByteView payload, crns::MutableByteView out) noexcept {
    size_t needed = 3;
    for (size_t i = 0; i < payload.size(); ++i) {
        const uint8_t b = payload.data()[i];
        needed += (b == FEND || b == FESC) ? 2 : 1;
    }
    if (out.size() < needed) {
        return 0;
    }
    uint8_t* o = out.data();
    *o++ = FEND;
    *o++ = command;
    for (size_t i = 0; i < payload.size(); ++i) {
        const uint8_t b = payload.data()[i];
        if (b == FEND) {
            *o++ = FESC;
            *o++ = TFEND;
        } else if (b == FESC) {
            *o++ = FESC;
            *o++ = TFESC;
        } else {
            *o++ = b;
        }
    }
    *o++ = FEND;
    return needed;
}

// Encode `payload` as a KISS data frame (port 0, command 0). Writes
// at most `out.size()` bytes; returns the number actually written,
// or 0 on overflow.
inline size_t encode(crns::ByteView payload, crns::MutableByteView out) noexcept {
    return encode_frame(CMD_DATA, payload, out);
}

// Stateful decoder. Feed it bytes (one at a time); it emits a frame
// when a complete data frame has been received. Bounded by
// MaxFrameSize — a frame larger than that is poisoned and dropped at
// its closing FEND (never delivered truncated); the next FEND restarts.
//
// `FullCommandByte` (default false) selects the command-byte
// interpretation. false = TNC nibble mode (TCPInterface.py: command =
// byte & 0x0F). true = RNode mode (RNodeInterface.py: command = byte,
// full byte). In both modes only CMD_DATA frames are emitted by default;
// every other command is drained.
//
// `CaptureAllCommands` (default false) is the one exception: when true,
// `feed`'s 3-arg overload emits ANY command's frame (not just CMD_DATA),
// reporting which command via `out_command`. This is what a host-side
// control-channel decoder needs (e.g. core/lora/rnode_kiss_host.hpp
// classifying CMD_READY/CMD_DETECT/CMD_FW_VERSION responses) without
// duplicating the FEND/FESC state machine. Existing callers are
// unaffected: the default is false and the 2-arg `feed` overload keeps
// the CMD_DATA-only behaviour verbatim.
template <size_t MaxFrameSize, bool FullCommandByte = false, bool CaptureAllCommands = false>
class Decoder {
public:
    static_assert(MaxFrameSize > 0);
    constexpr Decoder() noexcept = default;

    // Feed one byte. Returns the size of a freshly-completed frame
    // written into `out_buf`, or 0 if more bytes are needed (or this
    // byte was metadata, non-data, or noise outside a frame). When
    // `CaptureAllCommands` is true and a frame closes, `*out_command`
    // (if non-null) receives the command byte of that frame.
    //
    // Mirrors RNS's state machine:
    //   FEND while in_frame and command==CMD_DATA  → emit frame
    //     (CaptureAllCommands: FEND while in_frame and command set at all → emit)
    //   FEND otherwise                              → (re)start frame
    //   first content byte                          → command = byte (& 0x0F in TNC mode)
    //   subsequent bytes when command==CMD_DATA     → unescape + append
    //     (CaptureAllCommands: subsequent bytes for any command → unescape + append)
    size_t feed(uint8_t byte, crns::MutableByteView out_buf, uint8_t* out_command = nullptr) noexcept {
        // §148 S2-07: "command seen" is its own flag. In FullCommandByte mode the command byte
        // 0xFF equals the CMD_UNKNOWN sentinel, so testing `cmd_ != CMD_UNKNOWN` mistook a real
        // 0xFF command for "none yet" and read the NEXT byte as the command.
        const bool closing = in_frame_ && byte == FEND
                              && (CaptureAllCommands ? have_cmd_ : (have_cmd_ && cmd_ == CMD_DATA));
        if (closing) {
            // Frame close.
            size_t n = pos_;
            uint8_t closed_cmd = cmd_;
            const bool poisoned = overflowed_;
            reset();
            if (poisoned) {
                // §144 M5: the frame outgrew MaxFrameSize; the tail was
                // discarded, so the bytes held are a truncated prefix.
                // Drop it rather than deliver a corrupt frame.
                ++oversize_drops_;
                return 0;
            }
            if (n == 0 || n > out_buf.size()) {
                // Empty frame (back-to-back FENDs) or caller's buffer
                // too small — drop and stay quiet.
                return 0;
            }
            if constexpr (CaptureAllCommands) {
                if (out_command != nullptr) {
                    *out_command = closed_cmd;
                }
            }
            std::memcpy(out_buf.data(), buf_, n);
            return n;
        }
        if (byte == FEND) {
            // Entering a frame, or restarting after lead-in / noise.
            in_frame_ = true;
            have_cmd_ = false;
            cmd_ = CMD_UNKNOWN;
            pos_ = 0;
            escape_ = false;
            overflowed_ = false;
            return 0;
        }
        if (!in_frame_) {
            return 0;  // noise outside a frame
        }
        if (!have_cmd_) {
            have_cmd_ = true;
            // First byte after FEND is the command byte. TNC mode packs
            // a port nibble + command nibble and we keep the command
            // nibble; RNode mode uses the full byte. RNodeInterface.py
            // assigns `command = byte`; TCPInterface.py uses the nibble.
            if constexpr (FullCommandByte) {
                cmd_ = byte;
            } else {
                cmd_ = static_cast<uint8_t>(byte & 0x0F);
            }
            return 0;
        }
        if constexpr (!CaptureAllCommands) {
            if (cmd_ != CMD_DATA) {
                // Non-data command frame (TXDELAY, P, RNode status, ...).
                // RNS reads and discards these; we do the same.
                return 0;
            }
        }
        if (escape_) {
            escape_ = false;
            if (byte == TFEND) {
                byte = FEND;
            } else if (byte == TFESC) {
                byte = FESC;
            }
            // Per RNS's tolerant decode, any other byte after FESC
            // is kept verbatim — don't error the frame.
        } else if (byte == FESC) {
            escape_ = true;
            return 0;
        }
        if (pos_ < MaxFrameSize) {
            buf_[pos_++] = byte;
        } else {
            // §144 M5: oversized frame — poison it; it is dropped at its
            // closing FEND. (rns bounds the buffer at HW_MTU the same way,
            // RNS/Interfaces/TCPInterface.py:362 `len(data_buffer) <
            // self.HW_MTU`, but then hands the truncated prefix on; we drop.)
            overflowed_ = true;
        }
        return 0;
    }

    // Drive a whole byte slice through `feed`, invoking `on_frame`
    // for each complete frame the decoder emits. `scratch` is the
    // staging buffer for `feed`. Returns the count of frames emitted.
    template <class Fn>
    size_t feed_bytes(crns::ByteView bytes, crns::MutableByteView scratch, Fn&& on_frame) noexcept {
        size_t n = 0;
        for (size_t i = 0; i < bytes.size(); ++i) {
            size_t f = feed(bytes.data()[i], scratch);
            if (f > 0) {
                on_frame(crns::ByteView{scratch.data(), f});
                ++n;
            }
        }
        return n;
    }

    void reset() noexcept {
        in_frame_ = false;
        have_cmd_ = false;
        cmd_ = CMD_UNKNOWN;
        pos_ = 0;
        escape_ = false;
        overflowed_ = false;
    }

    // Count of oversized frames dropped at their closing FEND (§144 M5).
    uint32_t oversize_drops() const noexcept {
        return oversize_drops_;
    }

    bool in_frame() const noexcept {
        return in_frame_;
    }

private:
    uint8_t buf_[MaxFrameSize]{};
    size_t pos_ = 0;
    uint8_t cmd_ = CMD_UNKNOWN;
    // One-bit fields keep the flag byte count unchanged: §132 P1 pins sizeof(Decoder) via
    // TcpClientInterface, and a fifth bool would push the u32 counter into new padding.
    bool in_frame_ : 1 = false;
    bool have_cmd_ : 1 = false;  // §148 S2-07: command byte read for this frame
    bool escape_ : 1 = false;
    bool overflowed_ : 1 = false;
    // u32 (not size_t) so the counter fits the tail padding: TcpClientInterface
    // embeds a Decoder and §132 P1 pins its sizeof to HEAD.
    uint32_t oversize_drops_ = 0;
};

}  // namespace crns::kiss
