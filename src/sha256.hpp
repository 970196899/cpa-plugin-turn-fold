#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace xctf {

void secure_zero(void* ptr, size_t len) noexcept;

class ScopedStringZero {
public:
    explicit ScopedStringZero(std::string& s) noexcept : s_(&s) {}
    ~ScopedStringZero() noexcept {
        if (s_ && !s_->empty()) {
            secure_zero(&(*s_)[0], s_->size());
        }
        if (s_) {
            s_->clear();
        }
    }
    ScopedStringZero(const ScopedStringZero&) = delete;
    ScopedStringZero& operator=(const ScopedStringZero&) = delete;

private:
    std::string* s_;
};

class ScopedWStringZero {
public:
    explicit ScopedWStringZero(std::wstring& s) noexcept : s_(&s) {}
    ~ScopedWStringZero() noexcept {
        if (s_ && !s_->empty()) {
            secure_zero(&(*s_)[0], s_->size() * sizeof(wchar_t));
        }
        if (s_) {
            s_->clear();
        }
    }
    ScopedWStringZero(const ScopedWStringZero&) = delete;
    ScopedWStringZero& operator=(const ScopedWStringZero&) = delete;

private:
    std::wstring* s_;
};

class Sha256 {
public:
    Sha256() noexcept;
    ~Sha256() noexcept;

    void reset() noexcept;
    void update(const void* data, size_t len) noexcept;
    void update(std::string_view sv) noexcept { update(sv.data(), sv.size()); }
    void update_byte(uint8_t b) noexcept { update(&b, 1); }

    std::array<uint8_t, 32> final_bytes() noexcept;
    std::string final_hex();

private:
    void transform(const uint8_t block[64]) noexcept;

    uint32_t state_[8];
    uint64_t bitlen_;
    uint8_t block_[64];
    size_t block_len_;
};

std::string sha256_hex(std::string_view input);

} // namespace xctf
