#pragma once

#include <cstddef>
#include <cstdint>

namespace crns::pal {

class IRng {
public:
    // Fill `buf[0..n)` with cryptographically secure random bytes.
    // Returns true on success, false on irrecoverable failure (e.g.
    // hardware RNG fault). The core treats false as a hard error
    // for any operation that requested randomness.
    //
    // Blocking: this hook is allowed to block on a hardware RNG that
    // needs to gather entropy. The core calls it only at well-defined
    // points (announce generation, link setup, ephemeral keys), never
    // in a tight loop. Bounded blocking (sub-millisecond on modern
    // platforms) is acceptable; long-blocking RNGs should buffer
    // entropy in the host between calls.
    //
    // Reentrancy: not required to be reentrant. Core never calls
    // concurrently with itself; host must not call concurrently from
    // multiple threads.
    virtual bool fill(uint8_t* buf, size_t n) noexcept = 0;

protected:
    ~IRng() noexcept = default;
};

}  // namespace crns::pal
