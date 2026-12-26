#pragma once
// §61: byte-oriented transport at the PAL boundary.
//
// Sits below IInterface in the layering. Whereas IInterface delivers
// whole wire packets, IByteStream delivers an arbitrary byte stream:
// the host is responsible for any framing (KISS, HDLC, etc.) on top.
//
// crns::pal::posix offers concrete backends — TCP socket, UNIX
// termios serial — that satisfy this contract; embedded ports can
// add SPI-LoRa, UART-DMA, or whatever else makes sense without
// touching the framing layer.
//
// Per PHILOSOPHY.md §3, virtual functions are tolerated at the PAL
// boundary; nobody calls into IByteStream from a hot path inside
// `core/` (the framer is host-driven).

#include "core/byte_view.hpp"

#include <cstddef>

namespace crns::pal {

class IByteStream {
public:
    // Try to read up to out_buf.size() bytes. Returns the count
    // actually read (0 = would-block, no error). Concrete impls
    // expose a last_error() if disambiguation is required.
    // Non-blocking by contract.
    virtual size_t read_some(crns::MutableByteView out_buf) noexcept = 0;

    // Try to write up to bytes.size() bytes. Returns the count
    // actually written (0 = would-block or transport error).
    // Non-blocking by contract.
    virtual size_t write_some(crns::ByteView bytes) noexcept = 0;

    // True when the stream is usable end-to-end. A return of false
    // mid-session means the underlying I/O has gone away; subsequent
    // read_some / write_some calls will return 0 until the host
    // re-opens.
    virtual bool is_open() const noexcept = 0;

protected:
    // Protected + non-virtual (like IClock): implementations are never deleted through
    // the base, so no deleting destructor (operator delete) is emitted -- PHILOSOPHY §3.
    ~IByteStream() noexcept = default;
};

}  // namespace crns::pal
