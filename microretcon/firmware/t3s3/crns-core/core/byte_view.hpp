#pragma once

#include "core/assert.hpp"

#include <cstddef>
#include <cstdint>

namespace crns {

class ByteView {
public:
    constexpr ByteView() noexcept = default;
    constexpr ByteView(const uint8_t* data, size_t size) noexcept : data_{data}, size_{size} {}

    template <size_t N>
    constexpr ByteView(const uint8_t (&array)[N]) noexcept : data_{array}, size_{N} {}

    constexpr const uint8_t* data() const noexcept {
        return data_;
    }
    constexpr size_t size() const noexcept {
        return size_;
    }
    constexpr bool empty() const noexcept {
        return size_ == 0;
    }

    constexpr uint8_t operator[](size_t i) const noexcept {
        CRNS_ASSERT(i < size_);
        return data_[i];
    }

    constexpr ByteView subview(size_t offset, size_t count) const noexcept {
        if (offset >= size_)
            return ByteView{};
        const size_t available = size_ - offset;
        const size_t limit = (count < available) ? count : available;
        return ByteView{data_ + offset, limit};
    }

    constexpr ByteView prefix(size_t count) const noexcept {
        const size_t limit = (count < size_) ? count : size_;
        return ByteView{data_, limit};
    }

    constexpr ByteView suffix_from(size_t offset) const noexcept {
        if (offset >= size_)
            return ByteView{};
        return ByteView{data_ + offset, size_ - offset};
    }

    constexpr bool equals(ByteView other) const noexcept {
        if (size_ != other.size_)
            return false;
        for (size_t i = 0; i < size_; ++i) {
            if (data_[i] != other.data_[i])
                return false;
        }
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

class MutableByteView {
public:
    constexpr MutableByteView() noexcept = default;
    constexpr MutableByteView(uint8_t* data, size_t size) noexcept : data_{data}, size_{size} {}

    template <size_t N>
    constexpr MutableByteView(uint8_t (&array)[N]) noexcept : data_{array}, size_{N} {}

    constexpr uint8_t* data() noexcept {
        return data_;
    }
    constexpr const uint8_t* data() const noexcept {
        return data_;
    }
    constexpr size_t size() const noexcept {
        return size_;
    }
    constexpr bool empty() const noexcept {
        return size_ == 0;
    }

    constexpr uint8_t operator[](size_t i) const noexcept {
        CRNS_ASSERT(i < size_);
        return data_[i];
    }
    constexpr uint8_t& operator[](size_t i) noexcept {
        CRNS_ASSERT(i < size_);
        return data_[i];
    }

    constexpr MutableByteView subview(size_t offset, size_t count) noexcept {
        if (offset >= size_)
            return MutableByteView{};
        const size_t available = size_ - offset;
        const size_t limit = (count < available) ? count : available;
        return MutableByteView{data_ + offset, limit};
    }

    constexpr MutableByteView prefix(size_t count) noexcept {
        const size_t limit = (count < size_) ? count : size_;
        return MutableByteView{data_, limit};
    }

    constexpr MutableByteView suffix_from(size_t offset) noexcept {
        if (offset >= size_)
            return MutableByteView{};
        return MutableByteView{data_ + offset, size_ - offset};
    }

private:
    uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

}  // namespace crns
