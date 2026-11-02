#pragma once

#include "core/assert.hpp"

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace crns {

template <typename T, typename E>
class [[nodiscard]] Result {
    static_assert(std::is_trivially_copyable_v<T>, "Result<T,E>: T must be trivially copyable");
    static_assert(std::is_trivially_copyable_v<E>, "Result<T,E>: E must be trivially copyable");
    static_assert(
        std::is_trivially_destructible_v<T>, "Result<T,E>: T must be trivially destructible"
    );
    static_assert(
        std::is_trivially_destructible_v<E>, "Result<T,E>: E must be trivially destructible"
    );

public:
    static constexpr Result ok(T value) noexcept {
        Result r;
        r.tag_ = Tag::Ok;
        r.storage_.value = value;
        return r;
    }
    static constexpr Result err(E error) noexcept {
        Result r;
        r.tag_ = Tag::Err;
        r.storage_.error = error;
        return r;
    }

    constexpr bool is_ok() const noexcept {
        return tag_ == Tag::Ok;
    }
    constexpr bool is_err() const noexcept {
        return tag_ == Tag::Err;
    }

    constexpr const T& value() const noexcept {
        CRNS_ASSERT(is_ok());
        return storage_.value;
    }
    constexpr const E& error() const noexcept {
        CRNS_ASSERT(is_err());
        return storage_.error;
    }

    constexpr const T* try_value() const noexcept {
        return is_ok() ? &storage_.value : nullptr;
    }
    constexpr const E* try_error() const noexcept {
        return is_err() ? &storage_.error : nullptr;
    }

private:
    enum class Tag : uint8_t { Ok, Err };

    union Storage {
        constexpr Storage() noexcept : value{} {}  // initialize Ok arm
        T value;
        E error;
    };

    Tag tag_ = Tag::Ok;
    Storage storage_{};
};

// Void specialization for validate-only operations.
template <typename E>
class [[nodiscard]] Result<void, E> {
    static_assert(std::is_trivially_copyable_v<E>);
    static_assert(std::is_trivially_destructible_v<E>);

public:
    static constexpr Result ok() noexcept {
        return Result{true, E{}};
    }
    static constexpr Result err(E e) noexcept {
        return Result{false, e};
    }

    constexpr bool is_ok() const noexcept {
        return ok_;
    }
    constexpr bool is_err() const noexcept {
        return !ok_;
    }

    constexpr const E& error() const noexcept {
        CRNS_ASSERT(is_err());
        return error_;
    }
    constexpr const E* try_error() const noexcept {
        return is_err() ? &error_ : nullptr;
    }

private:
    constexpr Result(bool ok, E e) noexcept : ok_{ok}, error_{e} {}
    bool ok_;
    E error_;
};

}  // namespace crns
