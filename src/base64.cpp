#include "base64.hpp"

#include <array>
#include <cstdint>

namespace xctf {

namespace {

constexpr char kEncodeTable[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::array<int8_t, 256> make_decode_table() {
    std::array<int8_t, 256> t{};
    t.fill(-1);
    for (int i = 0; i < 64; ++i) {
        t[static_cast<unsigned char>(kEncodeTable[i])] = static_cast<int8_t>(i);
    }
    return t;
}

const std::array<int8_t, 256>& decode_table() {
    static const auto kTable = make_decode_table();
    return kTable;
}

} // namespace

std::string base64_encode(std::string_view input) {
    std::string out;
    if (input.empty()) {
        return out;
    }
    out.reserve(((input.size() + 2) / 3) * 4);
    const auto* bytes = reinterpret_cast<const unsigned char*>(input.data());
    size_t i = 0;
    while (i + 3 <= input.size()) {
        uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                     (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                     static_cast<uint32_t>(bytes[i + 2]);
        out.push_back(kEncodeTable[(v >> 18) & 0x3F]);
        out.push_back(kEncodeTable[(v >> 12) & 0x3F]);
        out.push_back(kEncodeTable[(v >> 6) & 0x3F]);
        out.push_back(kEncodeTable[v & 0x3F]);
        i += 3;
    }
    size_t rem = input.size() - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(bytes[i]) << 16;
        out.push_back(kEncodeTable[(v >> 18) & 0x3F]);
        out.push_back(kEncodeTable[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                     (static_cast<uint32_t>(bytes[i + 1]) << 8);
        out.push_back(kEncodeTable[(v >> 18) & 0x3F]);
        out.push_back(kEncodeTable[(v >> 12) & 0x3F]);
        out.push_back(kEncodeTable[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

bool base64_decode(std::string_view input, std::string& out) {
    out.clear();
    if (input.empty()) {
        return true;
    }
    if ((input.size() % 4) != 0) {
        return false;
    }
    const auto& table = decode_table();
    out.reserve((input.size() / 4) * 3);

    for (size_t i = 0; i < input.size(); i += 4) {
        const unsigned char c0 = static_cast<unsigned char>(input[i]);
        const unsigned char c1 = static_cast<unsigned char>(input[i + 1]);
        const unsigned char c2 = static_cast<unsigned char>(input[i + 2]);
        const unsigned char c3 = static_cast<unsigned char>(input[i + 3]);

        const int8_t v0 = table[c0];
        const int8_t v1 = table[c1];
        if (v0 < 0 || v1 < 0) {
            out.clear();
            return false;
        }

        const bool is_last_block = (i + 4 == input.size());
        if (c2 == '=') {
            if (!is_last_block || c3 != '=') {
                out.clear();
                return false;
            }
            if ((v1 & 0x0F) != 0) {
                out.clear();
                return false;
            }
            out.push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
            break;
        }

        const int8_t v2 = table[c2];
        if (v2 < 0) {
            out.clear();
            return false;
        }

        if (c3 == '=') {
            if (!is_last_block) {
                out.clear();
                return false;
            }
            if ((v2 & 0x03) != 0) {
                out.clear();
                return false;
            }
            out.push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
            out.push_back(static_cast<char>(((v1 & 0x0F) << 4) | (v2 >> 2)));
            break;
        }

        const int8_t v3 = table[c3];
        if (v3 < 0) {
            out.clear();
            return false;
        }

        out.push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
        out.push_back(static_cast<char>(((v1 & 0x0F) << 4) | (v2 >> 2)));
        out.push_back(static_cast<char>(((v2 & 0x03) << 6) | v3));
    }
    return true;
}

} // namespace xctf
