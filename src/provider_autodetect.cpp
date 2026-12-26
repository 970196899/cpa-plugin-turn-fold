#include "provider_autodetect.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sha256.hpp"
#include "json.hpp"

namespace xctf {

namespace {

// ============================================================================
// Go 1.25 Unicode 15.1.0 IsSpace & ToLower (CaseRange with UpperLower sentinel)
// ============================================================================
constexpr int32_t kUpperLower = 0x110000;

struct CaseRange {
    uint32_t lo;
    uint32_t hi;
    int32_t delta[3]; // [UpperCase, LowerCase, TitleCase]
};

constexpr CaseRange kLowerCaseRanges[] = {
    {0x0041u, 0x005Au, {0, 32, 0}},
    {0x00C0u, 0x00D6u, {0, 32, 0}},
    {0x00D8u, 0x00DEu, {0, 32, 0}},
    {0x0100u, 0x012Fu, {0, kUpperLower, 0}},
    {0x0130u, 0x0130u, {0, -199, 0}},
    {0x0132u, 0x0137u, {0, kUpperLower, 0}},
    {0x0139u, 0x0148u, {0, kUpperLower, 0}},
    {0x014Au, 0x0177u, {0, kUpperLower, 0}},
    {0x0178u, 0x0178u, {0, -121, 0}},
    {0x0179u, 0x017Eu, {0, kUpperLower, 0}},
    {0x0181u, 0x0181u, {0, 210, 0}},
    {0x0182u, 0x0185u, {0, kUpperLower, 0}},
    {0x0186u, 0x0186u, {0, 206, 0}},
    {0x0187u, 0x0187u, {0, 1, 0}},
    {0x0189u, 0x018Au, {0, 205, 0}},
    {0x018Bu, 0x018Bu, {0, 1, 0}},
    {0x018Eu, 0x018Eu, {0, 79, 0}},
    {0x018Fu, 0x018Fu, {0, 202, 0}},
    {0x0190u, 0x0190u, {0, 203, 0}},
    {0x0191u, 0x0191u, {0, 1, 0}},
    {0x0193u, 0x0193u, {0, 205, 0}},
    {0x0194u, 0x0194u, {0, 207, 0}},
    {0x0196u, 0x0196u, {0, 211, 0}},
    {0x0197u, 0x0197u, {0, 209, 0}},
    {0x0198u, 0x0198u, {0, 1, 0}},
    {0x019Cu, 0x019Cu, {0, 211, 0}},
    {0x019Du, 0x019Du, {0, 213, 0}},
    {0x019Fu, 0x019Fu, {0, 214, 0}},
    {0x01A0u, 0x01A5u, {0, kUpperLower, 0}},
    {0x01A6u, 0x01A6u, {0, 218, 0}},
    {0x01A7u, 0x01A7u, {0, 1, 0}},
    {0x01A9u, 0x01A9u, {0, 218, 0}},
    {0x01ACu, 0x01ACu, {0, 1, 0}},
    {0x01AEu, 0x01AEu, {0, 218, 0}},
    {0x01AFu, 0x01AFu, {0, 1, 0}},
    {0x01B1u, 0x01B2u, {0, 217, 0}},
    {0x01B3u, 0x01B6u, {0, kUpperLower, 0}},
    {0x01B7u, 0x01B7u, {0, 219, 0}},
    {0x01B8u, 0x01B8u, {0, 1, 0}},
    {0x01BCu, 0x01BCu, {0, 1, 0}},
    {0x01C4u, 0x01C4u, {0, 2, 0}},
    {0x01C5u, 0x01C5u, {0, 1, 0}},
    {0x01C7u, 0x01C7u, {0, 2, 0}},
    {0x01C8u, 0x01C8u, {0, 1, 0}},
    {0x01CAu, 0x01CAu, {0, 2, 0}},
    {0x01CBu, 0x01DCu, {0, kUpperLower, 0}},
    {0x01DEu, 0x01EFu, {0, kUpperLower, 0}},
    {0x01F1u, 0x01F1u, {0, 2, 0}},
    {0x01F2u, 0x01F5u, {0, kUpperLower, 0}},
    {0x01F6u, 0x01F6u, {0, -97, 0}},
    {0x01F7u, 0x01F7u, {0, -56, 0}},
    {0x01F8u, 0x021Fu, {0, kUpperLower, 0}},
    {0x0220u, 0x0220u, {0, -130, 0}},
    {0x0222u, 0x0233u, {0, kUpperLower, 0}},
    {0x023Au, 0x023Au, {0, 10795, 0}},
    {0x023Bu, 0x023Bu, {0, 1, 0}},
    {0x023Du, 0x023Du, {0, -163, 0}},
    {0x023Eu, 0x023Eu, {0, 10792, 0}},
    {0x0241u, 0x0241u, {0, 1, 0}},
    {0x0243u, 0x0243u, {0, -195, 0}},
    {0x0244u, 0x0244u, {0, 69, 0}},
    {0x0245u, 0x0245u, {0, 71, 0}},
    {0x0246u, 0x024Fu, {0, kUpperLower, 0}},
    {0x0370u, 0x0373u, {0, kUpperLower, 0}},
    {0x0376u, 0x0376u, {0, 1, 0}},
    {0x037Fu, 0x037Fu, {0, 116, 0}},
    {0x0386u, 0x0386u, {0, 38, 0}},
    {0x0388u, 0x038Au, {0, 37, 0}},
    {0x038Cu, 0x038Cu, {0, 64, 0}},
    {0x038Eu, 0x038Fu, {0, 63, 0}},
    {0x0391u, 0x03A1u, {0, 32, 0}},
    {0x03A3u, 0x03ABu, {0, 32, 0}},
    {0x03CFu, 0x03CFu, {0, 8, 0}},
    {0x03D8u, 0x03EFu, {0, kUpperLower, 0}},
    {0x03F4u, 0x03F4u, {0, -60, 0}},
    {0x03F7u, 0x03F7u, {0, 1, 0}},
    {0x03F9u, 0x03F9u, {0, -7, 0}},
    {0x03FAu, 0x03FAu, {0, 1, 0}},
    {0x03FDu, 0x03FFu, {0, -130, 0}},
    {0x0400u, 0x040Fu, {0, 80, 0}},
    {0x0410u, 0x042Fu, {0, 32, 0}},
    {0x0460u, 0x0481u, {0, kUpperLower, 0}},
    {0x048Au, 0x04BFu, {0, kUpperLower, 0}},
    {0x04C0u, 0x04C0u, {0, 15, 0}},
    {0x04C1u, 0x04CEu, {0, kUpperLower, 0}},
    {0x04D0u, 0x052Fu, {0, kUpperLower, 0}},
    {0x0531u, 0x0556u, {0, 48, 0}},
    {0x10A0u, 0x10C5u, {0, 7264, 0}},
    {0x10C7u, 0x10C7u, {0, 7264, 0}},
    {0x10CDu, 0x10CDu, {0, 7264, 0}},
    {0x13A0u, 0x13EFu, {0, 38864, 0}},
    {0x13F0u, 0x13F5u, {0, 8, 0}},
    {0x1C90u, 0x1CBAu, {0, -3008, 0}},
    {0x1CBDu, 0x1CBFu, {0, -3008, 0}},
    {0x1E00u, 0x1E95u, {0, kUpperLower, 0}},
    {0x1E9Eu, 0x1E9Eu, {0, -7615, 0}},
    {0x1EA0u, 0x1EFFu, {0, kUpperLower, 0}},
    {0x1F08u, 0x1F0Fu, {0, -8, 0}},
    {0x1F18u, 0x1F1Du, {0, -8, 0}},
    {0x1F28u, 0x1F2Fu, {0, -8, 0}},
    {0x1F38u, 0x1F3Fu, {0, -8, 0}},
    {0x1F48u, 0x1F4Du, {0, -8, 0}},
    {0x1F59u, 0x1F59u, {0, -8, 0}},
    {0x1F5Bu, 0x1F5Bu, {0, -8, 0}},
    {0x1F5Du, 0x1F5Du, {0, -8, 0}},
    {0x1F5Fu, 0x1F5Fu, {0, -8, 0}},
    {0x1F68u, 0x1F6Fu, {0, -8, 0}},
    {0x1F88u, 0x1F8Fu, {0, -8, 0}},
    {0x1F98u, 0x1F9Fu, {0, -8, 0}},
    {0x1FA8u, 0x1FAFu, {0, -8, 0}},
    {0x1FB8u, 0x1FB9u, {0, -8, 0}},
    {0x1FBAu, 0x1FBBu, {0, -74, 0}},
    {0x1FBCu, 0x1FBCu, {0, -9, 0}},
    {0x1FC8u, 0x1FCBu, {0, -86, 0}},
    {0x1FCCu, 0x1FCCu, {0, -9, 0}},
    {0x1FD8u, 0x1FD9u, {0, -8, 0}},
    {0x1FDAu, 0x1FDBu, {0, -100, 0}},
    {0x1FE8u, 0x1FE9u, {0, -8, 0}},
    {0x1FEAu, 0x1FEBu, {0, -112, 0}},
    {0x1FECu, 0x1FECu, {0, -7, 0}},
    {0x1FF8u, 0x1FF9u, {0, -128, 0}},
    {0x1FFAu, 0x1FFBu, {0, -126, 0}},
    {0x1FFCu, 0x1FFCu, {0, -9, 0}},
    {0x2126u, 0x2126u, {0, -7517, 0}},
    {0x212Au, 0x212Au, {0, -8383, 0}},
    {0x212Bu, 0x212Bu, {0, -8262, 0}},
    {0x2132u, 0x2132u, {0, 28, 0}},
    {0x2160u, 0x216Fu, {0, 16, 0}},
    {0x2183u, 0x2183u, {0, 1, 0}},
    {0x24B6u, 0x24CFu, {0, 26, 0}},
    {0x2C00u, 0x2C2Fu, {0, 48, 0}},
    {0x2C60u, 0x2C60u, {0, 1, 0}},
    {0x2C62u, 0x2C62u, {0, -10743, 0}},
    {0x2C63u, 0x2C63u, {0, -3814, 0}},
    {0x2C64u, 0x2C64u, {0, -10727, 0}},
    {0x2C67u, 0x2C6Cu, {0, kUpperLower, 0}},
    {0x2C6Du, 0x2C6Du, {0, -10780, 0}},
    {0x2C6Eu, 0x2C6Eu, {0, -10749, 0}},
    {0x2C6Fu, 0x2C6Fu, {0, -10783, 0}},
    {0x2C70u, 0x2C70u, {0, -10782, 0}},
    {0x2C72u, 0x2C72u, {0, 1, 0}},
    {0x2C75u, 0x2C75u, {0, 1, 0}},
    {0x2C7Eu, 0x2C7Fu, {0, -10815, 0}},
    {0x2C80u, 0x2CE3u, {0, kUpperLower, 0}},
    {0x2CEBu, 0x2CEEu, {0, kUpperLower, 0}},
    {0x2CF2u, 0x2CF2u, {0, 1, 0}},
    {0xA640u, 0xA66Du, {0, kUpperLower, 0}},
    {0xA680u, 0xA69Bu, {0, kUpperLower, 0}},
    {0xA722u, 0xA72Fu, {0, kUpperLower, 0}},
    {0xA732u, 0xA76Fu, {0, kUpperLower, 0}},
    {0xA779u, 0xA77Cu, {0, kUpperLower, 0}},
    {0xA77Du, 0xA77Du, {0, -35332, 0}},
    {0xA77Eu, 0xA787u, {0, kUpperLower, 0}},
    {0xA78Bu, 0xA78Bu, {0, 1, 0}},
    {0xA78Du, 0xA78Du, {0, -42280, 0}},
    {0xA790u, 0xA793u, {0, kUpperLower, 0}},
    {0xA796u, 0xA7A9u, {0, kUpperLower, 0}},
    {0xA7AAu, 0xA7AAu, {0, -42308, 0}},
    {0xA7ABu, 0xA7ABu, {0, -42319, 0}},
    {0xA7ACu, 0xA7ACu, {0, -42315, 0}},
    {0xA7ADu, 0xA7ADu, {0, -42305, 0}},
    {0xA7AEu, 0xA7AEu, {0, -42308, 0}},
    {0xA7B0u, 0xA7B0u, {0, -42258, 0}},
    {0xA7B1u, 0xA7B1u, {0, -42282, 0}},
    {0xA7B2u, 0xA7B2u, {0, -42261, 0}},
    {0xA7B3u, 0xA7B3u, {0, 928, 0}},
    {0xA7B4u, 0xA7C3u, {0, kUpperLower, 0}},
    {0xA7C4u, 0xA7C4u, {0, -48, 0}},
    {0xA7C5u, 0xA7C5u, {0, -42307, 0}},
    {0xA7C6u, 0xA7C6u, {0, -35384, 0}},
    {0xA7C7u, 0xA7CAu, {0, kUpperLower, 0}},
    {0xA7D0u, 0xA7D0u, {0, 1, 0}},
    {0xA7D6u, 0xA7D9u, {0, kUpperLower, 0}},
    {0xA7F5u, 0xA7F5u, {0, 1, 0}},
    {0xFF21u, 0xFF3Au, {0, 32, 0}},
    {0x10400u, 0x10427u, {0, 40, 0}},
    {0x104B0u, 0x104D3u, {0, 40, 0}},
    {0x10570u, 0x1057Au, {0, 39, 0}},
    {0x1057Cu, 0x1058Au, {0, 39, 0}},
    {0x1058Cu, 0x10592u, {0, 39, 0}},
    {0x10594u, 0x10595u, {0, 39, 0}},
    {0x10C80u, 0x10CB2u, {0, 64, 0}},
    {0x118A0u, 0x118BFu, {0, 32, 0}},
    {0x16E40u, 0x16E5Fu, {0, 32, 0}},
    {0x1E900u, 0x1E921u, {0, 34, 0}},
};

bool go_is_space(uint32_t r) noexcept {
    if (r <= 0xFFu) {
        return r == ' ' || r == '\t' || r == '\n' || r == '\v' || r == '\f' || r == '\r' ||
               r == 0x85u || r == 0xA0u;
    }
    if (r == 0x1680u || (r >= 0x2000u && r <= 0x200Au) || r == 0x2028u || r == 0x2029u ||
        r == 0x202Fu || r == 0x205Fu || r == 0x3000u) {
        return true;
    }
    return false;
}

uint32_t go_to_lower_rune(uint32_t r) noexcept {
    size_t lo = 0;
    size_t hi = sizeof(kLowerCaseRanges) / sizeof(kLowerCaseRanges[0]);
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const CaseRange& cr = kLowerCaseRanges[mid];
        if (r < cr.lo) {
            hi = mid;
        } else if (r > cr.hi) {
            lo = mid + 1;
        } else {
            int32_t d = cr.delta[1];
            if (d == kUpperLower) {
                return ((r - cr.lo) % 2u == 0u) ? (r + 1u) : r;
            }
            return static_cast<uint32_t>(static_cast<int64_t>(r) + d);
        }
    }
    return r;
}

// Decode one UTF-8 rune; returns bytes consumed (1..4). Invalid bytes yield U+FFFD with 1 byte.
size_t decode_utf8(std::string_view s, size_t pos, uint32_t& out_cp) noexcept {
    unsigned char b0 = static_cast<unsigned char>(s[pos]);
    if (b0 < 0x80u) {
        out_cp = b0;
        return 1;
    }
    if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
            uint32_t cp = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
            if (cp >= 0x80u) {
                out_cp = cp;
                return 2;
            }
        }
    } else if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            uint32_t cp = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                out_cp = cp;
                return 3;
            }
        }
    } else if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        unsigned char b1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char b2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char b3 = static_cast<unsigned char>(s[pos + 3]);
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            uint32_t cp = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) | ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                out_cp = cp;
                return 4;
            }
        }
    }
    out_cp = 0xFFFDu;
    return 1;
}

void encode_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// ============================================================================
// Iterative YAML DOM with zero-allocation intrusive iterative zero+destroy
// ============================================================================
struct YamlNode {
    enum class Kind { Null, Scalar, Seq, Map };

    struct SeqData {
        SeqData* next_free = nullptr;
        std::vector<YamlNode> items;
    };
    struct MapData {
        MapData* next_free = nullptr;
        std::vector<std::pair<std::string, YamlNode>> items;
    };

    Kind kind = Kind::Null;
    bool quoted = false;
    std::string scalar;
    SeqData* seq = nullptr;
    MapData* map = nullptr;

    YamlNode() = default;
    ~YamlNode() { zero_and_clear_iterative(); }

    YamlNode(YamlNode&& o) noexcept
        : kind(o.kind), quoted(o.quoted), scalar(std::move(o.scalar)), seq(o.seq), map(o.map) {
        o.kind = Kind::Null;
        o.quoted = false;
        o.seq = nullptr;
        o.map = nullptr;
    }

    YamlNode& operator=(YamlNode&& o) noexcept {
        if (this == &o) return *this;
        zero_and_clear_iterative();
        kind = o.kind;
        quoted = o.quoted;
        scalar = std::move(o.scalar);
        seq = o.seq;
        map = o.map;
        o.kind = Kind::Null;
        o.quoted = false;
        o.seq = nullptr;
        o.map = nullptr;
        return *this;
    }

    YamlNode(const YamlNode& o) {
        try {
            struct CopyTask {
                const YamlNode* src;
                YamlNode* dst;
            };
            std::vector<CopyTask> st;
            st.push_back({&o, this});
            while (!st.empty()) {
                CopyTask t = st.back();
                st.pop_back();
                t.dst->kind = t.src->kind;
                t.dst->quoted = t.src->quoted;
                t.dst->scalar = t.src->scalar;
                if (t.src->kind == Kind::Seq && t.src->seq) {
                    t.dst->seq = new SeqData();
                    t.dst->seq->items.resize(t.src->seq->items.size());
                    for (size_t i = 0; i < t.src->seq->items.size(); ++i) {
                        st.push_back({&t.src->seq->items[i], &t.dst->seq->items[i]});
                    }
                } else if (t.src->kind == Kind::Map && t.src->map) {
                    t.dst->map = new MapData();
                    t.dst->map->items.resize(t.src->map->items.size());
                    for (size_t i = 0; i < t.src->map->items.size(); ++i) {
                        t.dst->map->items[i].first = t.src->map->items[i].first;
                        st.push_back({&t.src->map->items[i].second, &t.dst->map->items[i].second});
                    }
                }
            }
        } catch (...) {
            zero_and_clear_iterative();
            throw;
        }
    }

    YamlNode& operator=(const YamlNode& o) {
        if (this == &o) return *this;
        YamlNode tmp(o);
        *this = std::move(tmp);
        return *this;
    }

    void zero_and_clear_iterative() noexcept {
        SeqData* seq_head = nullptr;
        MapData* map_head = nullptr;
        auto detach = [&](YamlNode& n) noexcept {
            if (!n.scalar.empty()) {
                secure_zero(&n.scalar[0], n.scalar.size());
                n.scalar.clear();
            }
            if (n.seq) {
                n.seq->next_free = seq_head;
                seq_head = n.seq;
                n.seq = nullptr;
            }
            if (n.map) {
                n.map->next_free = map_head;
                map_head = n.map;
                n.map = nullptr;
            }
            n.kind = Kind::Null;
            n.quoted = false;
        };
        detach(*this);
        while (seq_head || map_head) {
            if (seq_head) {
                SeqData* s = seq_head;
                seq_head = s->next_free;
                s->next_free = nullptr;
                for (auto& elem : s->items) detach(elem);
                delete s;
            } else {
                MapData* m = map_head;
                map_head = m->next_free;
                m->next_free = nullptr;
                for (auto& kv : m->items) {
                    if (!kv.first.empty()) {
                        secure_zero(&kv.first[0], kv.first.size());
                    }
                    detach(kv.second);
                }
                delete m;
            }
        }
    }

    static YamlNode make_null() { return YamlNode(); }
    static YamlNode make_scalar(std::string s, bool is_quoted) {
        YamlNode n;
        if (!is_quoted && (s.empty() || s == "~" || s == "null" || s == "Null" || s == "NULL")) {
            secure_zero(s.data(), s.size());
            return n;
        }
        n.kind = Kind::Scalar;
        n.quoted = is_quoted;
        n.scalar = std::move(s);
        return n;
    }
    static YamlNode make_seq() {
        YamlNode n;
        n.kind = Kind::Seq;
        n.seq = new SeqData();
        return n;
    }
    static YamlNode make_map() {
        YamlNode n;
        n.kind = Kind::Map;
        n.map = new MapData();
        return n;
    }

    const YamlNode* find(std::string_view k) const {
        if (kind != Kind::Map || !map) return nullptr;
        for (const auto& kv : map->items) {
            if (kv.first == k) return &kv.second;
        }
        return nullptr;
    }

    void map_set(std::string k, YamlNode v) {
        if (kind != Kind::Map) {
            zero_and_clear_iterative();
            kind = Kind::Map;
            map = new MapData();
        } else if (!map) {
            map = new MapData();
        }
        for (auto& kv : map->items) {
            if (kv.first == k) {
                kv.second = std::move(v);
                return;
            }
        }
        map->items.emplace_back(std::move(k), std::move(v));
    }
};

// ============================================================================
// Iterative Lightweight YAML Parser (Block + Flow + Block Scalars + Anchors/Aliases/<<)
// Strict Fail-Closed on tabs, custom tags (!), complex keys (?), undefined/cyclic aliases.
// ============================================================================
int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_hex_n(std::string_view s, size_t& pos, int n, uint32_t& out) {
    if (pos + static_cast<size_t>(n) > s.size()) return false;
    uint32_t v = 0;
    for (int i = 0; i < n; ++i) {
        int h = hex_digit(s[pos + static_cast<size_t>(i)]);
        if (h < 0) return false;
        v = (v << 4) | static_cast<uint32_t>(h);
    }
    pos += static_cast<size_t>(n);
    out = v;
    return true;
}

bool parse_double_quoted(std::string_view s, size_t& pos, std::string& out, std::string& err) {
    if (pos >= s.size() || s[pos] != '"') {
        err = "expected '\"'";
        return false;
    }
    ++pos;
    out.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '"') return true;
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= s.size()) {
            err = "unterminated escape in double-quoted string";
            return false;
        }
        char esc = s[pos++];
        switch (esc) {
            case '0': out.push_back('\0'); break;
            case 'a': out.push_back('\a'); break;
            case 'b': out.push_back('\b'); break;
            case 't': out.push_back('\t'); break;
            case 'n': out.push_back('\n'); break;
            case 'v': out.push_back('\v'); break;
            case 'f': out.push_back('\f'); break;
            case 'r': out.push_back('\r'); break;
            case 'e': out.push_back('\x1B'); break;
            case ' ': out.push_back(' '); break;
            case '"': out.push_back('"'); break;
            case '/': out.push_back('/'); break;
            case '\\': out.push_back('\\'); break;
            case 'x': {
                uint32_t cp = 0;
                if (!parse_hex_n(s, pos, 2, cp)) { err = "invalid \\xXX escape"; return false; }
                encode_utf8(out, cp);
                break;
            }
            case 'u': {
                uint32_t u1 = 0;
                if (!parse_hex_n(s, pos, 4, u1)) { err = "invalid \\uXXXX escape"; return false; }
                if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                    if (pos + 2 > s.size() || s[pos] != '\\' || s[pos + 1] != 'u') {
                        err = "lone high surrogate";
                        return false;
                    }
                    pos += 2;
                    uint32_t u2 = 0;
                    if (!parse_hex_n(s, pos, 4, u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
                        err = "invalid low surrogate";
                        return false;
                    }
                    uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                    encode_utf8(out, cp);
                } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                    err = "lone low surrogate";
                    return false;
                } else {
                    encode_utf8(out, u1);
                }
                break;
            }
            case 'U': {
                uint32_t cp = 0;
                if (!parse_hex_n(s, pos, 8, cp) || cp > 0x10FFFFu) { err = "invalid \\U escape"; return false; }
                encode_utf8(out, cp);
                break;
            }
            default:
                err = "unsupported escape in double-quoted string";
                return false;
        }
    }
    err = "unterminated double-quoted string";
    return false;
}

bool parse_single_quoted(std::string_view s, size_t& pos, std::string& out, std::string& err) {
    if (pos >= s.size() || s[pos] != '\'') {
        err = "expected '\''";
        return false;
    }
    ++pos;
    out.clear();
    while (pos < s.size()) {
        char c = s[pos++];
        if (c == '\'') {
            if (pos < s.size() && s[pos] == '\'') {
                out.push_back('\'');
                ++pos;
                continue;
            }
            return true;
        }
        out.push_back(c);
    }
    err = "unterminated single-quoted string";
    return false;
}

std::string_view strip_inline_comment(std::string_view s) {
    bool in_sq = false;
    bool in_dq = false;
    bool esc = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (in_dq) {
            if (esc) { esc = false; continue; }
            if (c == '\\') { esc = true; continue; }
            if (c == '"') in_dq = false;
            continue;
        }
        if (in_sq) {
            if (c == '\'') {
                if (i + 1 < s.size() && s[i + 1] == '\'') { ++i; continue; }
                in_sq = false;
            }
            continue;
        }
        bool at_token_start = (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t' ||
                               s[i - 1] == ':' || s[i - 1] == ',' || s[i - 1] == '[' ||
                               s[i - 1] == '{');
        if (at_token_start && c == '"') { in_dq = true; continue; }
        if (at_token_start && c == '\'') { in_sq = true; continue; }
        if (c == '#' && (i == 0 || s[i - 1] == ' ' || s[i - 1] == '\t')) {
            return s.substr(0, i);
        }
    }
    return s;
}

std::string_view trim_ascii_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

// Parse a flow collection ({...} or [...]) iteratively using an explicit heap stack (no depth cap).
bool parse_flow_value(std::string_view src,
                      size_t& pos,
                      const std::unordered_map<std::string, YamlNode>& anchors,
                      std::unordered_map<std::string, YamlNode>& out_anchors,
                      YamlNode& out,
                      std::string& err) {
    auto skip_ws_and_comments = [&]() {
        while (pos < src.size()) {
            char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos;
                continue;
            }
            if (c == '#') {
                while (pos < src.size() && src[pos] != '\n') ++pos;
                continue;
            }
            break;
        }
    };

    auto resolve_alias = [&](std::string_view name, YamlNode& dst) -> bool {
        std::string key(name);
        auto it = out_anchors.find(key);
        if (it != out_anchors.end()) {
            dst = it->second;
            return true;
        }
        auto it2 = anchors.find(key);
        if (it2 != anchors.end()) {
            dst = it2->second;
            return true;
        }
        err = "undefined YAML alias: *" + key;
        return false;
    };

    auto apply_merge = [&](YamlNode& map_node, const YamlNode& merge_val) -> bool {
        auto merge_one = [&](const YamlNode& m) -> bool {
            if (m.kind != YamlNode::Kind::Map || !m.map) {
                err = "YAML merge key << expects mapping or sequence of mappings";
                return false;
            }
            for (const auto& kv : m.map->items) {
                if (!map_node.find(kv.first)) {
                    map_node.map_set(kv.first, kv.second);
                }
            }
            return true;
        };
        if (merge_val.kind == YamlNode::Kind::Map) {
            return merge_one(merge_val);
        }
        if (merge_val.kind == YamlNode::Kind::Seq && merge_val.seq) {
            for (const auto& item : merge_val.seq->items) {
                if (!merge_one(item)) return false;
            }
            return true;
        }
        err = "YAML merge key << expects mapping or sequence of mappings";
        return false;
    };

    enum class FrameKind { Seq, Map };
    struct Frame {
        FrameKind kind;
        YamlNode node;
        std::string pending_key;
        std::string anchor;
    };

    std::vector<Frame> stack;
    bool expecting_value = true;
    YamlNode root;
    bool has_root = false;

    auto attach = [&](YamlNode val, const std::string& anchor) -> bool {
        if (!anchor.empty()) {
            out_anchors[anchor] = val;
        }
        if (stack.empty()) {
            root = std::move(val);
            has_root = true;
            return true;
        }
        Frame& top = stack.back();
        if (top.kind == FrameKind::Seq) {
            top.node.seq->items.push_back(std::move(val));
        } else {
            if (top.pending_key == "<<") {
                if (!apply_merge(top.node, val)) return false;
            } else {
                top.node.map_set(std::move(top.pending_key), std::move(val));
            }
            top.pending_key.clear();
        }
        return true;
    };

    auto parse_flow_key = [&](std::string& key_out) -> bool {
        skip_ws_and_comments();
        if (pos >= src.size()) {
            err = "unexpected end in flow mapping key";
            return false;
        }
        if (src[pos] == '"') {
            return parse_double_quoted(src, pos, key_out, err);
        }
        if (src[pos] == '\'') {
            return parse_single_quoted(src, pos, key_out, err);
        }
        if (src[pos] == '?' || src[pos] == '!') {
            err = "unsupported YAML construct in flow mapping key";
            return false;
        }
        size_t start = pos;
        while (pos < src.size()) {
            char c = src[pos];
            if (c == ':' || c == ',' || c == '}' || c == ']' || c == '\n' || c == '\r') break;
            ++pos;
        }
        key_out = std::string(trim_ascii_ws(src.substr(start, pos - start)));
        if (key_out.empty()) {
            err = "empty flow mapping key";
            return false;
        }
        return true;
    };

    while (true) {
        skip_ws_and_comments();
        if (expecting_value) {
            if (pos >= src.size()) {
                err = "unexpected end in flow value";
                return false;
            }
            std::string cur_anchor;
            if (src[pos] == '&') {
                ++pos;
                size_t astart = pos;
                while (pos < src.size() && src[pos] != ' ' && src[pos] != '\t' &&
                       src[pos] != '\r' && src[pos] != '\n' && src[pos] != ',' &&
                       src[pos] != ']' && src[pos] != '}') {
                    ++pos;
                }
                cur_anchor = std::string(src.substr(astart, pos - astart));
                if (cur_anchor.empty()) {
                    err = "empty YAML anchor";
                    return false;
                }
                skip_ws_and_comments();
                if (pos >= src.size()) {
                    err = "unexpected end after YAML anchor";
                    return false;
                }
            }
            char c = src[pos];
            if (c == '!') {
                err = "unsupported YAML custom tag";
                return false;
            }
            if (c == '*') {
                ++pos;
                size_t astart = pos;
                while (pos < src.size() && src[pos] != ' ' && src[pos] != '\t' &&
                       src[pos] != '\r' && src[pos] != '\n' && src[pos] != ',' &&
                       src[pos] != ']' && src[pos] != '}') {
                    ++pos;
                }
                YamlNode resolved;
                if (!resolve_alias(src.substr(astart, pos - astart), resolved)) return false;
                if (!attach(std::move(resolved), cur_anchor)) return false;
                expecting_value = false;
                continue;
            }
            if (c == '{') {
                ++pos;
                skip_ws_and_comments();
                if (pos < src.size() && src[pos] == '}') {
                    ++pos;
                    if (!attach(YamlNode::make_map(), cur_anchor)) return false;
                    expecting_value = false;
                    continue;
                }
                Frame f;
                f.kind = FrameKind::Map;
                f.node = YamlNode::make_map();
                f.anchor = std::move(cur_anchor);
                if (!parse_flow_key(f.pending_key)) return false;
                skip_ws_and_comments();
                if (pos >= src.size() || src[pos] != ':') {
                    err = "expected ':' in flow mapping";
                    return false;
                }
                ++pos;
                stack.push_back(std::move(f));
                expecting_value = true;
                continue;
            }
            if (c == '[') {
                ++pos;
                skip_ws_and_comments();
                if (pos < src.size() && src[pos] == ']') {
                    ++pos;
                    if (!attach(YamlNode::make_seq(), cur_anchor)) return false;
                    expecting_value = false;
                    continue;
                }
                Frame f;
                f.kind = FrameKind::Seq;
                f.node = YamlNode::make_seq();
                f.anchor = std::move(cur_anchor);
                stack.push_back(std::move(f));
                expecting_value = true;
                continue;
            }
            if (c == '"') {
                std::string sv;
                if (!parse_double_quoted(src, pos, sv, err)) return false;
                if (!attach(YamlNode::make_scalar(std::move(sv), true), cur_anchor)) return false;
                expecting_value = false;
                continue;
            }
            if (c == '\'') {
                std::string sv;
                if (!parse_single_quoted(src, pos, sv, err)) return false;
                if (!attach(YamlNode::make_scalar(std::move(sv), true), cur_anchor)) return false;
                expecting_value = false;
                continue;
            }
            // Plain flow scalar
            size_t start = pos;
            while (pos < src.size()) {
                char ch = src[pos];
                if (ch == ',' || ch == ']' || ch == '}' || ch == '\n' || ch == '\r') break;
                if (ch == '#' && pos > start && (src[pos - 1] == ' ' || src[pos - 1] == '\t')) break;
                ++pos;
            }
            std::string sv(trim_ascii_ws(src.substr(start, pos - start)));
            if (!attach(YamlNode::make_scalar(std::move(sv), false), cur_anchor)) return false;
            expecting_value = false;
            continue;
        } else {
            if (stack.empty()) {
                if (!has_root) {
                    err = "empty flow value";
                    return false;
                }
                out = std::move(root);
                return true;
            }
            if (pos >= src.size()) {
                err = "unclosed flow collection";
                return false;
            }
            char c = src[pos];
            Frame& top = stack.back();
            if (top.kind == FrameKind::Seq) {
                if (c == ',') {
                    ++pos;
                    skip_ws_and_comments();
                    if (pos < src.size() && src[pos] == ']') {
                        ++pos;
                        YamlNode fin = std::move(top.node);
                        std::string anc = std::move(top.anchor);
                        stack.pop_back();
                        if (!attach(std::move(fin), anc)) return false;
                        expecting_value = false;
                        continue;
                    }
                    expecting_value = true;
                    continue;
                }
                if (c == ']') {
                    ++pos;
                    YamlNode fin = std::move(top.node);
                    std::string anc = std::move(top.anchor);
                    stack.pop_back();
                    if (!attach(std::move(fin), anc)) return false;
                    expecting_value = false;
                    continue;
                }
                err = "expected ',' or ']' in flow sequence";
                return false;
            } else {
                if (c == ',') {
                    ++pos;
                    skip_ws_and_comments();
                    if (pos < src.size() && src[pos] == '}') {
                        ++pos;
                        YamlNode fin = std::move(top.node);
                        std::string anc = std::move(top.anchor);
                        stack.pop_back();
                        if (!attach(std::move(fin), anc)) return false;
                        expecting_value = false;
                        continue;
                    }
                    if (!parse_flow_key(top.pending_key)) return false;
                    skip_ws_and_comments();
                    if (pos >= src.size() || src[pos] != ':') {
                        err = "expected ':' in flow mapping";
                        return false;
                    }
                    ++pos;
                    expecting_value = true;
                    continue;
                }
                if (c == '}') {
                    ++pos;
                    YamlNode fin = std::move(top.node);
                    std::string anc = std::move(top.anchor);
                    stack.pop_back();
                    if (!attach(std::move(fin), anc)) return false;
                    expecting_value = false;
                    continue;
                }
                err = "expected ',' or '}' in flow mapping";
                return false;
            }
        }
    }
}

struct YamlLine {
    int indent = 0;
    std::string_view raw;
    std::string_view content; // raw after indent
};

bool find_mapping_colon(std::string_view content, size_t& out_colon) {
    bool in_sq = false;
    bool in_dq = false;
    bool esc = false;
    int brace_depth = 0;
    int bracket_depth = 0;
    for (size_t i = 0; i < content.size(); ++i) {
        char c = content[i];
        if (in_dq) {
            if (esc) { esc = false; continue; }
            if (c == '\\') { esc = true; continue; }
            if (c == '"') in_dq = false;
            continue;
        }
        if (in_sq) {
            if (c == '\'') {
                if (i + 1 < content.size() && content[i + 1] == '\'') { ++i; continue; }
                in_sq = false;
            }
            continue;
        }
        if (i == 0 && c == '"') { in_dq = true; continue; }
        if (i == 0 && c == '\'') { in_sq = true; continue; }
        if (c == '{') { ++brace_depth; continue; }
        if (c == '}' && brace_depth > 0) { --brace_depth; continue; }
        if (c == '[') { ++bracket_depth; continue; }
        if (c == ']' && bracket_depth > 0) { --bracket_depth; continue; }
        if (brace_depth == 0 && bracket_depth == 0 && c == ':') {
            if (i + 1 == content.size() || content[i + 1] == ' ' || content[i + 1] == '\t') {
                out_colon = i;
                return true;
            }
        }
    }
    return false;
}

bool parse_yaml_document(std::string_view text, YamlNode& out_root, std::string& err) {
    out_root.zero_and_clear_iterative();
    err.clear();

    // Strip UTF-8 BOM if present
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    // Check if document starts with a flow mapping '{' (valid YAML!)
    {
        size_t p = 0;
        while (p < text.size()) {
            if (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n') {
                ++p;
                continue;
            }
            if (text[p] == '#') {
                while (p < text.size() && text[p] != '\n') ++p;
                continue;
            }
            break;
        }
        if (p < text.size() && text[p] == '{') {
            std::unordered_map<std::string, YamlNode> empty_anc, out_anc;
            if (!parse_flow_value(text, p, empty_anc, out_anc, out_root, err)) {
                return false;
            }
            while (p < text.size()) {
                if (text[p] == ' ' || text[p] == '\t' || text[p] == '\r' || text[p] == '\n') { ++p; continue; }
                if (text[p] == '#') { while (p < text.size() && text[p] != '\n') ++p; continue; }
                err = "trailing content after flow root mapping";
                return false;
            }
            return out_root.kind == YamlNode::Kind::Map;
        }
        if (p < text.size() && text[p] == '[') {
            err = "YAML root must be a mapping, not a sequence";
            return false;
        }
        if (p < text.size() && text[p] == '<') {
            err = "unexpected HTML/XML response instead of YAML";
            return false;
        }
    }

    // Split into lines and validate indentation (reject tab indentation)
    std::vector<YamlLine> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string_view raw = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : nl + 1;
        if (!raw.empty() && raw.back() == '\r') {
            raw.remove_suffix(1);
        }
        int indent = 0;
        size_t i = 0;
        while (i < raw.size() && raw[i] == ' ') {
            ++indent;
            ++i;
        }
        if (i < raw.size() && raw[i] == '\t') {
            // Only fail if line has non-whitespace content
            std::string_view rest = trim_ascii_ws(raw.substr(i));
            if (!rest.empty() && rest.front() != '#') {
                err = "tab indentation is invalid in YAML";
                return false;
            }
        }
        lines.push_back(YamlLine{indent, raw, raw.substr(i)});
    }

    auto is_blank_or_comment = [](const YamlLine& l) {
        std::string_view c = trim_ascii_ws(l.content);
        return c.empty() || c.front() == '#' || c == "---" || c == "...";
    };

    auto parse_block_scalar = [&](size_t& line_idx, int parent_indent, std::string_view header,
                                  std::string& out_val) -> bool {
        bool folded = (header.front() == '>');
        char chomp = 'c'; // 'c'=clip, 's'=strip (-), 'k'=keep (+)
        int explicit_indent = 0;
        for (size_t i = 1; i < header.size(); ++i) {
            char c = header[i];
            if (c == '-') chomp = 's';
            else if (c == '+') chomp = 'k';
            else if (c >= '1' && c <= '9') explicit_indent = c - '0';
            else if (c == ' ' || c == '\t') break;
            else if (c == '#') break;
            else {
                err = "invalid block scalar header";
                return false;
            }
        }
        std::vector<std::string_view> content_lines;
        int block_indent = (explicit_indent > 0) ? (parent_indent + explicit_indent) : -1;
        while (line_idx < lines.size()) {
            const auto& l = lines[line_idx];
            if (trim_ascii_ws(l.raw).empty()) {
                content_lines.push_back("");
                ++line_idx;
                continue;
            }
            if (block_indent < 0) {
                if (l.indent <= parent_indent) break;
                block_indent = l.indent;
            }
            if (l.indent < block_indent) break;
            content_lines.push_back(l.raw.substr(static_cast<size_t>(block_indent)));
            ++line_idx;
        }
        size_t trailing_blanks = 0;
        while (!content_lines.empty() && content_lines.back().empty()) {
            content_lines.pop_back();
            ++trailing_blanks;
        }
        out_val.clear();
        if (!folded) {
            for (size_t i = 0; i < content_lines.size(); ++i) {
                if (i > 0) out_val.push_back('\n');
                out_val.append(content_lines[i].data(), content_lines[i].size());
            }
        } else {
            for (size_t i = 0; i < content_lines.size(); ++i) {
                if (i > 0) {
                    if (content_lines[i].empty() || content_lines[i - 1].empty()) {
                        out_val.push_back('\n');
                    } else {
                        out_val.push_back(' ');
                    }
                }
                out_val.append(content_lines[i].data(), content_lines[i].size());
            }
        }
        if (chomp == 'c') {
            if (!out_val.empty()) out_val.push_back('\n');
        } else if (chomp == 'k') {
            if (!out_val.empty() || trailing_blanks > 0) out_val.push_back('\n');
            for (size_t i = 0; i < trailing_blanks; ++i) out_val.push_back('\n');
        }
        return true;
    };

    // Iterative block container stack (no recursion!)
    struct BlockFrame {
        enum class Kind { Map, Seq };
        Kind kind;
        int indent;
        YamlNode node;
        std::string pending_key; // for parent Map receiving child
        std::string anchor;      // anchor attached to this container
        bool is_merge_target = false;
    };

    std::unordered_map<std::string, YamlNode> anchors;
    std::unordered_set<std::string> active_anchors; // cycle detection for anchors still on stack
    std::vector<BlockFrame> stack;

    auto apply_merge_block = [&](YamlNode& map_node, const YamlNode& merge_val) -> bool {
        auto merge_one = [&](const YamlNode& m) -> bool {
            if (m.kind != YamlNode::Kind::Map || !m.map) {
                err = "YAML merge key << expects mapping or sequence of mappings";
                return false;
            }
            for (const auto& kv : m.map->items) {
                if (!map_node.find(kv.first)) {
                    map_node.map_set(kv.first, kv.second);
                }
            }
            return true;
        };
        if (merge_val.kind == YamlNode::Kind::Map) return merge_one(merge_val);
        if (merge_val.kind == YamlNode::Kind::Seq && merge_val.seq) {
            for (const auto& it : merge_val.seq->items) {
                if (!merge_one(it)) return false;
            }
            return true;
        }
        err = "YAML merge key << expects mapping or sequence of mappings";
        return false;
    };

    auto pop_frame = [&]() -> bool {
        BlockFrame finished = std::move(stack.back());
        stack.pop_back();
        if (!finished.anchor.empty()) {
            active_anchors.erase(finished.anchor);
            anchors[finished.anchor] = finished.node;
        }
        if (stack.empty()) {
            out_root = std::move(finished.node);
            return true;
        }
        BlockFrame& parent = stack.back();
        if (parent.kind == BlockFrame::Kind::Seq) {
            parent.node.seq->items.push_back(std::move(finished.node));
        } else {
            if (parent.is_merge_target) {
                parent.is_merge_target = false;
                parent.pending_key.clear();
                if (!apply_merge_block(parent.node, finished.node)) return false;
            } else {
                parent.node.map_set(std::move(parent.pending_key), std::move(finished.node));
                parent.pending_key.clear();
            }
        }
        return true;
    };

    auto parse_key_token = [&](std::string_view raw_key, std::string& out_key) -> bool {
        raw_key = trim_ascii_ws(raw_key);
        if (raw_key.empty()) {
            err = "empty mapping key";
            return false;
        }
        if (raw_key.front() == '?' || raw_key.front() == '!') {
            err = "unsupported YAML construct in mapping key";
            return false;
        }
        if (raw_key.front() == '"') {
            size_t p = 0;
            if (!parse_double_quoted(raw_key, p, out_key, err)) return false;
            if (!trim_ascii_ws(raw_key.substr(p)).empty()) {
                err = "trailing chars after quoted key";
                return false;
            }
            return true;
        }
        if (raw_key.front() == '\'') {
            size_t p = 0;
            if (!parse_single_quoted(raw_key, p, out_key, err)) return false;
            if (!trim_ascii_ws(raw_key.substr(p)).empty()) {
                err = "trailing chars after quoted key";
                return false;
            }
            return true;
        }
        out_key = std::string(raw_key);
        return true;
    };

    auto parse_inline_value = [&](std::string_view raw_val,
                                  int parent_indent,
                                  size_t& line_idx,
                                  YamlNode& out_val,
                                  std::string& out_anchor,
                                  bool& needs_nested_block) -> bool {
        needs_nested_block = false;
        out_anchor.clear();
        std::string_view v = trim_ascii_ws(strip_inline_comment(raw_val));
        if (v.empty()) {
            needs_nested_block = true;
            return true;
        }
        if (v.front() == '&') {
            size_t sp = 1;
            while (sp < v.size() && v[sp] != ' ' && v[sp] != '\t') ++sp;
            out_anchor = std::string(v.substr(1, sp - 1));
            if (out_anchor.empty()) {
                err = "empty YAML anchor";
                return false;
            }
            v = trim_ascii_ws(v.substr(sp));
            if (v.empty()) {
                needs_nested_block = true;
                return true;
            }
        }
        if (v.front() == '!') {
            err = "unsupported YAML custom tag";
            return false;
        }
        if (v.front() == '*') {
            std::string aname(trim_ascii_ws(v.substr(1)));
            if (active_anchors.count(aname)) {
                err = "cyclic YAML alias: *" + aname;
                return false;
            }
            auto it = anchors.find(aname);
            if (it == anchors.end()) {
                err = "undefined YAML alias: *" + aname;
                return false;
            }
            out_val = it->second;
            if (!out_anchor.empty()) anchors[out_anchor] = out_val;
            return true;
        }
        if (v.front() == '|' || v.front() == '>') {
            std::string bval;
            if (!parse_block_scalar(line_idx, parent_indent, v, bval)) return false;
            out_val = YamlNode::make_scalar(std::move(bval), true);
            if (!out_anchor.empty()) anchors[out_anchor] = out_val;
            return true;
        }
        if (v.front() == '{' || v.front() == '[') {
            size_t fp = 0;
            std::unordered_map<std::string, YamlNode> new_anc;
            if (!parse_flow_value(v, fp, anchors, new_anc, out_val, err)) return false;
            if (!trim_ascii_ws(v.substr(fp)).empty()) {
                err = "trailing chars after flow value";
                return false;
            }
            for (auto& kv : new_anc) anchors[kv.first] = std::move(kv.second);
            if (!out_anchor.empty()) anchors[out_anchor] = out_val;
            return true;
        }
        if (v.front() == '"') {
            size_t qp = 0;
            std::string sv;
            if (!parse_double_quoted(v, qp, sv, err)) return false;
            if (!trim_ascii_ws(v.substr(qp)).empty()) {
                err = "trailing chars after double-quoted scalar";
                return false;
            }
            out_val = YamlNode::make_scalar(std::move(sv), true);
            if (!out_anchor.empty()) anchors[out_anchor] = out_val;
            return true;
        }
        if (v.front() == '\'') {
            size_t qp = 0;
            std::string sv;
            if (!parse_single_quoted(v, qp, sv, err)) return false;
            if (!trim_ascii_ws(v.substr(qp)).empty()) {
                err = "trailing chars after single-quoted scalar";
                return false;
            }
            out_val = YamlNode::make_scalar(std::move(sv), true);
            if (!out_anchor.empty()) anchors[out_anchor] = out_val;
            return true;
        }
        out_val = YamlNode::make_scalar(std::string(v), false);
        if (!out_anchor.empty()) anchors[out_anchor] = out_val;
        return true;
    };

    // Start root mapping frame
    size_t li = 0;
    while (li < lines.size() && is_blank_or_comment(lines[li])) ++li;
    if (li >= lines.size()) {
        out_root = YamlNode::make_map();
        return true;
    }
    if (lines[li].content.front() == '-') {
        if (lines[li].content.size() == 1 || lines[li].content[1] == ' ' || lines[li].content[1] == '\t') {
            err = "YAML root must be a mapping, not a sequence";
            return false;
        }
    }
    if (lines[li].content.front() == '?' &&
        (lines[li].content.size() == 1 || lines[li].content[1] == ' ')) {
        err = "unsupported YAML explicit complex key '?'";
        return false;
    }

    stack.push_back(BlockFrame{BlockFrame::Kind::Map, lines[li].indent, YamlNode::make_map(), "", "", false});

    std::string pending_anchor_for_next_block;
    while (li < lines.size()) {
        if (is_blank_or_comment(lines[li])) {
            ++li;
            continue;
        }
        int ind = lines[li].indent;
        std::string_view content = lines[li].content;

        if (content.front() == '?' && (content.size() == 1 || content[1] == ' ')) {
            err = "unsupported YAML explicit complex key '?'";
            return false;
        }

        // Unwind stack frames deeper than current indent.
        // Note: a sequence directly under a mapping key can share the mapping's indent in YAML!
        while (stack.size() > 1) {
            const BlockFrame& top = stack.back();
            if (ind < top.indent) {
                if (!pop_frame()) return false;
                continue;
            }
            if (ind == top.indent) {
                bool is_seq_item = (content.front() == '-' &&
                                    (content.size() == 1 || content[1] == ' ' || content[1] == '\t'));
                if (top.kind == BlockFrame::Kind::Seq && !is_seq_item) {
                    if (!pop_frame()) return false;
                    continue;
                }
                if (top.kind == BlockFrame::Kind::Map && is_seq_item && top.pending_key.empty()) {
                    if (!pop_frame()) return false;
                    continue;
                }
            }
            break;
        }

        BlockFrame& top = stack.back();

        // If parent Map has a pending_key waiting for a nested block:
        if (top.kind == BlockFrame::Kind::Map && !top.pending_key.empty()) {
            bool is_seq_item = (content.front() == '-' &&
                                (content.size() == 1 || content[1] == ' ' || content[1] == '\t'));
            if (ind > top.indent && (content.front() == '[' || content.front() == '{')) {
                YamlNode value;
                std::string inline_anchor;
                bool nested = false;
                size_t next = li + 1;
                if (!parse_inline_value(content, top.indent, next, value, inline_anchor, nested) || nested) return false;
                if (!pending_anchor_for_next_block.empty()) {
                    anchors[pending_anchor_for_next_block] = value;
                    pending_anchor_for_next_block.clear();
                }
                if (top.is_merge_target) {
                    if (!apply_merge_block(top.node, value)) return false;
                    top.is_merge_target = false;
                } else top.node.map_set(std::move(top.pending_key), std::move(value));
                top.pending_key.clear();
                li = next;
                continue;
            }
            if (ind > top.indent || (ind == top.indent && is_seq_item)) {
                BlockFrame child;
                child.kind = is_seq_item ? BlockFrame::Kind::Seq : BlockFrame::Kind::Map;
                child.indent = ind;
                child.node = is_seq_item ? YamlNode::make_seq() : YamlNode::make_map();
                child.anchor = std::move(pending_anchor_for_next_block);
                pending_anchor_for_next_block.clear();
                if (!child.anchor.empty()) {
                    active_anchors.insert(child.anchor);
                }
                stack.push_back(std::move(child));
                // Fall through to process current line against the newly pushed child frame
            } else {
                // Empty value for pending_key -> Null
                if (!pending_anchor_for_next_block.empty()) {
                    anchors[pending_anchor_for_next_block] = YamlNode::make_null();
                    pending_anchor_for_next_block.clear();
                }
                if (top.is_merge_target) {
                    err = "YAML merge key << cannot be null";
                    return false;
                }
                top.node.map_set(std::move(top.pending_key), YamlNode::make_null());
                top.pending_key.clear();
                continue;
            }
        }

        BlockFrame& cur = stack.back();
        if (cur.kind == BlockFrame::Kind::Seq) {
            bool is_seq_item = (content.front() == '-' &&
                                (content.size() == 1 || content[1] == ' ' || content[1] == '\t'));
            if (!is_seq_item || ind != cur.indent) {
                err = "invalid sequence item indentation";
                return false;
            }
            std::string_view after_dash = (content.size() > 1) ? content.substr(1) : std::string_view();
            size_t spaces = 0;
            while (spaces < after_dash.size() && after_dash[spaces] == ' ') ++spaces;
            int item_indent = ind + 1 + static_cast<int>(spaces);
            std::string_view item_rest = after_dash.substr(spaces);
            ++li;

            std::string_view item_clean = trim_ascii_ws(strip_inline_comment(item_rest));
            if (item_clean.empty()) {
                // Peek next non-blank line to decide if nested map or seq or null
                size_t peek = li;
                while (peek < lines.size() && is_blank_or_comment(lines[peek])) ++peek;
                if (peek < lines.size() && lines[peek].indent > cur.indent) {
                    bool next_is_seq = (lines[peek].content.front() == '-' &&
                                        (lines[peek].content.size() == 1 || lines[peek].content[1] == ' '));
                    stack.push_back(BlockFrame{
                        next_is_seq ? BlockFrame::Kind::Seq : BlockFrame::Kind::Map,
                        lines[peek].indent,
                        next_is_seq ? YamlNode::make_seq() : YamlNode::make_map(),
                        "", "", false});
                } else {
                    cur.node.seq->items.push_back(YamlNode::make_null());
                }
                continue;
            }

            // Check for compact inline mapping after '-': "- key: val"
            size_t colon_pos = 0;
            if (item_rest.front() != '{' && item_rest.front() != '[' && item_rest.front() != '*' &&
                item_rest.front() != '&' && item_rest.front() != '!' && item_rest.front() != '|' &&
                item_rest.front() != '>' && find_mapping_colon(item_rest, colon_pos)) {
                std::string k;
                if (!parse_key_token(item_rest.substr(0, colon_pos), k)) return false;
                std::string_view val_part = item_rest.substr(colon_pos + 1);
                BlockFrame map_f{BlockFrame::Kind::Map, item_indent, YamlNode::make_map(), "", "", false};
                YamlNode vnode;
                std::string vanc;
                bool needs_block = false;
                if (!parse_inline_value(val_part, item_indent, li, vnode, vanc, needs_block)) return false;
                if (needs_block) {
                    map_f.pending_key = std::move(k);
                    map_f.is_merge_target = (map_f.pending_key == "<<");
                    pending_anchor_for_next_block = std::move(vanc);
                } else {
                    if (k == "<<") {
                        if (!apply_merge_block(map_f.node, vnode)) return false;
                    } else {
                        map_f.node.map_set(std::move(k), std::move(vnode));
                    }
                }
                stack.push_back(std::move(map_f));
                continue;
            }

            // Otherwise inline scalar / flow / block scalar / alias as sequence item
            YamlNode item_val;
            std::string item_anc;
            bool needs_block = false;
            if (!parse_inline_value(item_rest, cur.indent, li, item_val, item_anc, needs_block)) return false;
            if (needs_block) {
                // Anchor alone on "- &anc" followed by nested block
                size_t peek = li;
                while (peek < lines.size() && is_blank_or_comment(lines[peek])) ++peek;
                if (peek < lines.size() && lines[peek].indent > cur.indent) {
                    bool next_is_seq = (lines[peek].content.front() == '-' &&
                                        (lines[peek].content.size() == 1 || lines[peek].content[1] == ' '));
                    if (!item_anc.empty()) active_anchors.insert(item_anc);
                    stack.push_back(BlockFrame{
                        next_is_seq ? BlockFrame::Kind::Seq : BlockFrame::Kind::Map,
                        lines[peek].indent,
                        next_is_seq ? YamlNode::make_seq() : YamlNode::make_map(),
                        "", std::move(item_anc), false});
                } else {
                    if (!item_anc.empty()) anchors[item_anc] = YamlNode::make_null();
                    cur.node.seq->items.push_back(YamlNode::make_null());
                }
            } else {
                cur.node.seq->items.push_back(std::move(item_val));
            }
            continue;
        } else {
            // Map frame
            if (ind != cur.indent) {
                err = "invalid mapping key indentation";
                return false;
            }
            size_t colon_pos = 0;
            if (!find_mapping_colon(content, colon_pos)) {
                err = "expected ':' in YAML mapping entry";
                return false;
            }
            std::string k;
            if (!parse_key_token(content.substr(0, colon_pos), k)) return false;
            std::string_view val_part = content.substr(colon_pos + 1);
            ++li;

            YamlNode vnode;
            std::string vanc;
            bool needs_block = false;
            if (!parse_inline_value(val_part, cur.indent, li, vnode, vanc, needs_block)) return false;
            if (needs_block) {
                cur.pending_key = std::move(k);
                cur.is_merge_target = (cur.pending_key == "<<");
                pending_anchor_for_next_block = std::move(vanc);
            } else {
                if (k == "<<") {
                    if (!apply_merge_block(cur.node, vnode)) return false;
                } else {
                    cur.node.map_set(std::move(k), std::move(vnode));
                }
            }
        }
    }

    // Flush any dangling pending_key at EOF
    while (!stack.empty()) {
        BlockFrame& top = stack.back();
        if (top.kind == BlockFrame::Kind::Map && !top.pending_key.empty()) {
            if (!pending_anchor_for_next_block.empty()) {
                anchors[pending_anchor_for_next_block] = YamlNode::make_null();
                pending_anchor_for_next_block.clear();
            }
            if (top.is_merge_target) {
                err = "YAML merge key << cannot be null";
                return false;
            }
            top.node.map_set(std::move(top.pending_key), YamlNode::make_null());
            top.pending_key.clear();
        }
        if (!pop_frame()) return false;
    }

    // Erase all anchor copies securely
    for (auto& kv : anchors) {
        kv.second.zero_and_clear_iterative();
    }
    return out_root.kind == YamlNode::Kind::Map;
}

// ============================================================================
// CPA StableIDGenerator + Config Normalization & Dual-Track Pool Merging
// ============================================================================
struct PoolConfig {
    bool present = false;
    bool has_enabled = false;
    bool enabled = false;
    bool has_idle_timeout = false;
    std::string idle_conn_timeout;
    bool has_max_idle = false;
    int64_t max_idle_conns_per_host = 0;
};

bool parse_bool_scalar(const YamlNode* n, bool& out) {
    if (!n || n->kind != YamlNode::Kind::Scalar) return false;
    std::string s = go_to_lower_utf8(go_trim_space(n->scalar));
    if (s == "true" || s == "yes" || s == "on") { out = true; return true; }
    if (s == "false" || s == "no" || s == "off") { out = false; return true; }
    return false;
}

bool parse_int64_scalar(const YamlNode* n, int64_t& out) {
    if (!n || n->kind != YamlNode::Kind::Scalar) return false;
    std::string s = go_trim_space(n->scalar);
    if (s.empty()) return false;
    int64_t v = 0;
    auto res = std::from_chars(s.data(), s.data() + s.size(), v);
    if (res.ec != std::errc() || res.ptr != s.data() + s.size()) return false;
    out = v;
    return true;
}

// Zero-copy view into AST scalar; fails closed if field is present and neither Null nor Scalar.
bool get_scalar_view(const YamlNode& map, std::string_view key, std::string_view& out_view,
                     std::string& err) {
    out_view = {};
    const YamlNode* n = map.find(key);
    if (!n || n->kind == YamlNode::Kind::Null) {
        return true;
    }
    if (n->kind != YamlNode::Kind::Scalar) {
        err = "field '" + std::string(key) + "' must be a YAML scalar";
        return false;
    }
    out_view = n->scalar;
    return true;
}

bool parse_pool_node(const YamlNode* n, PoolConfig& out_pool, std::string& err) {
    out_pool = {};
    if (!n || n->kind == YamlNode::Kind::Null) {
        return true;
    }
    if (n->kind != YamlNode::Kind::Map) {
        err = "connection-pool must be a YAML mapping";
        return false;
    }
    out_pool.present = true;
    if (const YamlNode* en = n->find("enabled"); en && en->kind != YamlNode::Kind::Null) {
        bool b = false;
        if (!parse_bool_scalar(en, b)) {
            err = "connection-pool.enabled must be a boolean";
            return false;
        }
        out_pool.has_enabled = true;
        out_pool.enabled = b;
    }
    if (const YamlNode* it = n->find("idle-conn-timeout"); it && it->kind != YamlNode::Kind::Null) {
        if (it->kind != YamlNode::Kind::Scalar) {
            err = "connection-pool.idle-conn-timeout must be a scalar";
            return false;
        }
        out_pool.has_idle_timeout = true;
        out_pool.idle_conn_timeout = it->scalar;
    }
    if (const YamlNode* mi_node = n->find("max-idle-conns-per-host");
        mi_node && mi_node->kind != YamlNode::Kind::Null) {
        int64_t mi = 0;
        if (!parse_int64_scalar(mi_node, mi)) {
            err = "connection-pool.max-idle-conns-per-host must be an integer";
            return false;
        }
        out_pool.has_max_idle = true;
        out_pool.max_idle_conns_per_host = mi;
    }
    return true;
}

// Claude/Codex v8 YAML merge (config_v8.go:486-498): key non-null overrides group even if ""/whitespace.
PoolConfig merge_pool_claude_codex(const PoolConfig& grp, const PoolConfig& key_p) {
    if (!grp.present && !key_p.present) return {};
    if (!grp.present) return key_p;
    if (!key_p.present) return grp;
    PoolConfig out = grp;
    out.present = true;
    if (key_p.has_enabled) {
        out.has_enabled = true;
        out.enabled = key_p.enabled;
    }
    if (key_p.has_idle_timeout) {
        out.has_idle_timeout = true;
        out.idle_conn_timeout = key_p.idle_conn_timeout;
    }
    if (key_p.has_max_idle) {
        out.has_max_idle = true;
        out.max_idle_conns_per_host = key_p.max_idle_conns_per_host;
    }
    return out;
}

// OpenAI-Compatibility runtime merge (synthesizer/config.go:54-75):
// key idle-conn-timeout when omitted, null, "", or whitespace-only inherits group value.
PoolConfig merge_pool_compat(const PoolConfig& grp, const PoolConfig& key_p) {
    if (!grp.present && !key_p.present) return {};
    if (!grp.present) return key_p;
    if (!key_p.present) return grp;
    PoolConfig out = grp;
    out.present = true;
    if (key_p.has_enabled) {
        out.has_enabled = true;
        out.enabled = key_p.enabled;
    }
    if (key_p.has_idle_timeout && !go_trim_space(key_p.idle_conn_timeout).empty()) {
        out.has_idle_timeout = true;
        out.idle_conn_timeout = key_p.idle_conn_timeout;
    }
    if (key_p.has_max_idle) {
        out.has_max_idle = true;
        out.max_idle_conns_per_host = key_p.max_idle_conns_per_host;
    }
    return out;
}

std::string format_pool_dedup_id(const PoolConfig& p) {
    if (!p.present) return {};
    std::string out = "pool:";
    if (p.has_enabled) {
        out += p.enabled ? "true" : "false";
    }
    out.push_back('\0');
    if (p.has_idle_timeout) {
        out += go_trim_space(p.idle_conn_timeout);
    }
    out.push_back('\0');
    if (p.has_max_idle) {
        out += std::to_string(p.max_idle_conns_per_host);
    }
    return out;
}

std::string normalize_model_prefix(std::string_view raw) {
    std::string s = go_trim_space(raw);
    size_t start = 0;
    while (start < s.size() && s[start] == '/') ++start;
    size_t end = s.size();
    while (end > start && s[end - 1] == '/') --end;
    std::string trimmed = s.substr(start, end - start);
    if (trimmed.empty() || trimmed.find('/') != std::string::npos) {
        return {};
    }
    return trimmed;
}

bool format_sorted_headers(const YamlNode* hdr_node, std::string& out_sorted, std::string& err) {
    out_sorted.clear();
    if (!hdr_node || hdr_node->kind == YamlNode::Kind::Null) return true;
    if (hdr_node->kind != YamlNode::Kind::Map || !hdr_node->map) {
        err = "headers must be a YAML mapping";
        return false;
    }
    std::map<std::string, std::string> norm;
    for (const auto& kv : hdr_node->map->items) {
        if (kv.second.kind == YamlNode::Kind::Null) continue;
        if (kv.second.kind != YamlNode::Kind::Scalar) {
            err = "header value must be a YAML scalar";
            return false;
        }
        std::string k = go_trim_space(kv.first);
        if (k.empty()) continue;
        std::string v = go_trim_space(kv.second.scalar);
        if (v.empty()) continue;
        norm[std::move(k)] = std::move(v);
    }
    if (norm.empty()) return true;
    for (const auto& kv : norm) {
        out_sorted += kv.first;
        out_sorted.push_back('\0');
        out_sorted += kv.second;
        out_sorted.push_back('\0');
    }
    return true;
}

class StableIDGenerator {
public:
    std::string next(std::string_view kind, const std::vector<std::string_view>& parts) {
        Sha256 h;
        h.update(kind);
        for (std::string_view p : parts) {
            h.update_byte(0);
            std::string trimmed = go_trim_space(p);
            ScopedStringZero tg(trimmed);
            h.update(trimmed);
        }
        std::string hex = h.final_hex();
        std::string short_id = hex.substr(0, 12);
        std::string key = std::string(kind) + ":" + short_id;
        int idx = counters_[key]++;
        if (idx > 0) {
            return key + "-" + std::to_string(idx);
        }
        return key;
    }

private:
    std::unordered_map<std::string, int> counters_;
};

bool has_prefix(std::string_view s, std::string_view prefix) {
    return !prefix.empty() && s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool process_claude_or_codex_seq(const YamlNode* seq_node,
                                 bool is_codex,
                                 std::string_view target_prefix,
                                 StableIDGenerator& id_gen,
                                 std::vector<std::string>& out_ids,
                                 std::string& err) {
    if (!seq_node || seq_node->kind == YamlNode::Kind::Null) return true;
    if (seq_node->kind != YamlNode::Kind::Seq || !seq_node->seq) {
        err = is_codex ? "codex provider section must be a YAML sequence"
                       : "claude provider section must be a YAML sequence";
        return false;
    }
    const std::string kind = is_codex ? "codex:apikey" : "claude:apikey";

    for (const auto& entry : seq_node->seq->items) {
        if (entry.kind != YamlNode::Kind::Map) {
            err = "provider entry must be a YAML mapping";
            return false;
        }
        std::string_view raw_name_v, raw_base_v, raw_proxy_v, raw_prefix_v;
        if (!get_scalar_view(entry, "name", raw_name_v, err) ||
            !get_scalar_view(entry, "base-url", raw_base_v, err) ||
            !get_scalar_view(entry, "proxy-url", raw_proxy_v, err) ||
            !get_scalar_view(entry, "prefix", raw_prefix_v, err)) {
            return false;
        }
        std::string grp_name = go_trim_space(raw_name_v);
        std::string grp_base = go_trim_space(raw_base_v);
        std::string grp_proxy = go_trim_space(raw_proxy_v);
        std::string grp_prefix = normalize_model_prefix(raw_prefix_v);
        const YamlNode* grp_hdrs = entry.find("headers");
        std::string grp_sorted_hdrs;
        if (!format_sorted_headers(grp_hdrs, grp_sorted_hdrs, err)) {
            return false;
        }
        PoolConfig grp_pool;
        if (!parse_pool_node(entry.find("connection-pool"), grp_pool, err)) {
            return false;
        }

        const YamlNode* keys_node = entry.find("keys");
        if (keys_node && keys_node->kind != YamlNode::Kind::Null) {
            if (keys_node->kind != YamlNode::Kind::Seq || !keys_node->seq) {
                err = "provider keys must be a YAML sequence";
                return false;
            }
            for (const auto& kentry : keys_node->seq->items) {
                if (kentry.kind != YamlNode::Kind::Map) {
                    err = "provider key entry must be a YAML mapping";
                    return false;
                }
                std::string_view key_raw_v, kbase_v, kproxy_v, kprefix_v;
                if (!get_scalar_view(kentry, "api-key", key_raw_v, err) ||
                    !get_scalar_view(kentry, "base-url", kbase_v, err) ||
                    !get_scalar_view(kentry, "proxy-url", kproxy_v, err) ||
                    !get_scalar_view(kentry, "prefix", kprefix_v, err)) {
                    return false;
                }
                std::string key = go_trim_space(key_raw_v);
                ScopedStringZero key_guard(key);
                std::string base = go_trim_space(kbase_v);
                if (base.empty()) base = grp_base;
                std::string proxy = go_trim_space(kproxy_v);
                if (proxy.empty()) proxy = grp_proxy;
                std::string pref = normalize_model_prefix(kprefix_v);
                if (pref.empty()) pref = grp_prefix;
                const YamlNode* khdrs = kentry.find("headers");
                std::string eff_sorted_hdrs;
                if (khdrs && khdrs->kind != YamlNode::Kind::Null) {
                    if (!format_sorted_headers(khdrs, eff_sorted_hdrs, err)) {
                        return false;
                    }
                } else {
                    eff_sorted_hdrs = grp_sorted_hdrs;
                }
                PoolConfig kpool;
                if (!parse_pool_node(kentry.find("connection-pool"), kpool, err)) {
                    return false;
                }
                PoolConfig eff_pool = merge_pool_claude_codex(grp_pool, kpool);

                if (is_codex) {
                    if (base.empty()) continue;
                } else {
                    if (key.empty() && base.empty()) continue;
                }

                std::string pool_id = format_pool_dedup_id(eff_pool);
                std::vector<std::string_view> parts;
                parts.push_back(key);
                parts.push_back(base);
                parts.push_back(proxy);
                parts.push_back(pref);
                parts.push_back(eff_sorted_hdrs);
                if (!pool_id.empty()) {
                    parts.push_back(pool_id);
                }
                std::string auth_id = id_gen.next(kind, parts);
                if (has_prefix(grp_name, target_prefix)) {
                    out_ids.push_back(std::move(auth_id));
                }
            }
        } else {
            // Legacy flat entry (api-key directly on entry)
            std::string_view key_raw_v;
            if (!get_scalar_view(entry, "api-key", key_raw_v, err)) {
                return false;
            }
            std::string key = go_trim_space(key_raw_v);
            ScopedStringZero key_guard(key);
            if (is_codex) {
                if (grp_base.empty()) continue;
            } else {
                if (key.empty() && grp_base.empty()) continue;
            }
            std::string pool_id = format_pool_dedup_id(grp_pool);
            std::vector<std::string_view> parts;
            parts.push_back(key);
            parts.push_back(grp_base);
            parts.push_back(grp_proxy);
            parts.push_back(grp_prefix);
            parts.push_back(grp_sorted_hdrs);
            if (!pool_id.empty()) {
                parts.push_back(pool_id);
            }
            std::string auth_id = id_gen.next(kind, parts);
            if (has_prefix(grp_name, target_prefix)) {
                out_ids.push_back(std::move(auth_id));
            }
        }
    }
    return true;
}

bool process_compat_seq(const YamlNode* seq_node,
                        std::string_view target_prefix,
                        StableIDGenerator& id_gen,
                        std::vector<std::string>& out_ids,
                        std::string& err) {
    if (!seq_node || seq_node->kind == YamlNode::Kind::Null) return true;
    if (seq_node->kind != YamlNode::Kind::Seq || !seq_node->seq) {
        err = "openai-compatibility section must be a YAML sequence";
        return false;
    }

    for (const auto& entry : seq_node->seq->items) {
        if (entry.kind != YamlNode::Kind::Map) {
            err = "openai-compatibility entry must be a YAML mapping";
            return false;
        }
        if (const YamlNode* dis = entry.find("disabled"); dis && dis->kind != YamlNode::Kind::Null) {
            bool disabled = false;
            if (!parse_bool_scalar(dis, disabled)) {
                err = "openai-compatibility.disabled must be a boolean";
                return false;
            }
            if (disabled) continue;
        }
        std::string_view raw_name_v, raw_base_v;
        if (!get_scalar_view(entry, "name", raw_name_v, err) ||
            !get_scalar_view(entry, "base-url", raw_base_v, err)) {
            return false;
        }
        std::string raw_name = go_trim_space(raw_name_v);
        std::string base = go_trim_space(raw_base_v);
        if (base.empty()) continue;

        std::string lower_name = go_to_lower_utf8(raw_name);
        std::string kind = lower_name.empty()
                               ? std::string("openai-compatibility")
                               : (std::string("openai-compatibility:") + lower_name);
        PoolConfig grp_pool;
        if (!parse_pool_node(entry.find("connection-pool"), grp_pool, err)) {
            return false;
        }

        const YamlNode* keys_node = entry.find("keys");
        if (!keys_node) keys_node = entry.find("api-key-entries");

        if (keys_node && keys_node->kind != YamlNode::Kind::Null) {
            if (keys_node->kind != YamlNode::Kind::Seq || !keys_node->seq) {
                err = "openai-compatibility keys must be a YAML sequence";
                return false;
            }
            if (!keys_node->seq->items.empty()) {
                for (const auto& kentry : keys_node->seq->items) {
                    if (kentry.kind != YamlNode::Kind::Map) {
                        err = "openai-compatibility key entry must be a YAML mapping";
                        return false;
                    }
                    std::string_view key_raw_v, kproxy_v;
                    if (!get_scalar_view(kentry, "api-key", key_raw_v, err) ||
                        !get_scalar_view(kentry, "proxy-url", kproxy_v, err)) {
                        return false;
                    }
                    std::string key = go_trim_space(key_raw_v);
                    ScopedStringZero key_guard(key);
                    std::string kproxy = go_trim_space(kproxy_v);
                    PoolConfig kpool;
                    if (!parse_pool_node(kentry.find("connection-pool"), kpool, err)) {
                        return false;
                    }
                    PoolConfig eff_pool = merge_pool_compat(grp_pool, kpool);

                    std::string pool_id = format_pool_dedup_id(eff_pool);
                    std::vector<std::string_view> parts;
                    parts.push_back(key);
                    parts.push_back(base);
                    parts.push_back(kproxy);
                    if (!pool_id.empty()) {
                        parts.push_back(pool_id);
                    }
                    std::string auth_id = id_gen.next(kind, parts);
                    if (has_prefix(raw_name, target_prefix)) {
                        out_ids.push_back(std::move(auth_id));
                    }
                }
                continue;
            }
        }

        // No keys/api-key-entries: fallback to {base} + optional poolID
        std::string pool_id = format_pool_dedup_id(grp_pool);
        std::vector<std::string_view> parts;
        parts.push_back(base);
        if (!pool_id.empty()) {
            parts.push_back(pool_id);
        }
        std::string auth_id = id_gen.next(kind, parts);
        if (has_prefix(raw_name, target_prefix)) {
            out_ids.push_back(std::move(auth_id));
        }
    }
    return true;
}

} // namespace

std::string go_trim_space(std::string_view utf8) {
    size_t start = 0;
    while (start < utf8.size()) {
        uint32_t cp = 0;
        size_t step = decode_utf8(utf8, start, cp);
        if (!go_is_space(cp)) break;
        start += step;
    }
    // Find last non-space rune boundary by forward scan
    size_t end = start;
    size_t pos = start;
    while (pos < utf8.size()) {
        uint32_t cp = 0;
        size_t step = decode_utf8(utf8, pos, cp);
        pos += step;
        if (!go_is_space(cp)) {
            end = pos;
        }
    }
    return std::string(utf8.substr(start, end - start));
}

std::string go_to_lower_utf8(std::string_view utf8) {
    std::string out;
    out.reserve(utf8.size());
    size_t pos = 0;
    while (pos < utf8.size()) {
        uint32_t cp = 0;
        size_t step = decode_utf8(utf8, pos, cp);
        // Matches Go strings.ToLower: invalid UTF-8 bytes are decoded as U+FFFD and encoded as EF BF BD
        encode_utf8(out, go_to_lower_rune(cp));
        pos += step;
    }
    return out;
}

bool extract_matching_auth_ids(std::string_view config_yaml,
                               std::string_view target_name_prefix,
                               std::vector<std::string>& out_auth_ids,
                               std::string* err) {
    out_auth_ids.clear();
    if (err) err->clear();

    YamlNode root;
    std::string parse_err;
    if (!parse_yaml_document(config_yaml, root, parse_err)) {
        if (err) *err = parse_err;
        return false;
    }

    std::string prefix = go_trim_space(target_name_prefix);
    if (prefix.empty()) {
        return true;
    }

    // Check v8 mapping api-keys: (ignore legacy sequence api-keys:; reject scalar api-keys)
    const YamlNode* api_keys = root.find("api-keys");
    if (api_keys && api_keys->kind != YamlNode::Kind::Null &&
        api_keys->kind != YamlNode::Kind::Map && api_keys->kind != YamlNode::Kind::Seq) {
        if (err) *err = "api-keys must be a mapping or sequence";
        root.zero_and_clear_iterative();
        return false;
    }
    const YamlNode* v8_map = (api_keys && api_keys->kind == YamlNode::Kind::Map) ? api_keys : nullptr;

    const YamlNode* codex_seq = v8_map ? v8_map->find("codex") : nullptr;
    if (!codex_seq) codex_seq = root.find("codex-api-key");

    const YamlNode* claude_seq = v8_map ? v8_map->find("claude") : nullptr;
    if (!claude_seq) claude_seq = root.find("claude-api-key");

    const YamlNode* compat_seq = v8_map ? v8_map->find("openai-compatibility") : nullptr;
    if (!compat_seq) compat_seq = root.find("openai-compatibility");

    StableIDGenerator id_gen;
    std::string schema_err;
    if (!process_claude_or_codex_seq(claude_seq, false, prefix, id_gen, out_auth_ids, schema_err) ||
        !process_claude_or_codex_seq(codex_seq, true, prefix, id_gen, out_auth_ids, schema_err) ||
        !process_compat_seq(compat_seq, prefix, id_gen, out_auth_ids, schema_err)) {
        out_auth_ids.clear();
        if (err) *err = schema_err;
        root.zero_and_clear_iterative();
        return false;
    }

    // Explicitly zero & destroy AST before returning
    root.zero_and_clear_iterative();
    return true;
}

namespace {

bool catalog_scalar(const YamlNode& node, std::string_view field, std::string& out,
                    std::string& err) {
    std::string_view raw;
    if (!get_scalar_view(node, field, raw, err)) return false;
    out = go_trim_space(raw);
    return true;
}

const YamlNode* catalog_inherited(const YamlNode& group, const YamlNode& key,
                                  std::string_view field) {
    const auto* value = key.find(field);
    return value && value->kind != YamlNode::Kind::Null ? value : group.find(field);
}

bool catalog_models(const YamlNode* node, std::vector<OrderedModel>& out, std::string& err) {
    out.clear();
    if (!node || node->kind == YamlNode::Kind::Null) return true;
    if (node->kind != YamlNode::Kind::Seq || !node->seq) {
        err = "models must be a YAML sequence";
        return false;
    }
    for (const auto& item : node->seq->items) {
        if (item.kind != YamlNode::Kind::Map) {
            err = "model entry must be a YAML mapping";
            return false;
        }
        OrderedModel model;
        if (!catalog_scalar(item, "name", model.name, err) ||
            !catalog_scalar(item, "alias", model.alias, err)) return false;
        if (!model.name.empty()) out.push_back(std::move(model));
    }
    return true;
}

void catalog_display_models(ProviderEntry& provider, const std::vector<OrderedModel>& models) {
    for (const auto& model : models) {
        auto found = std::find_if(provider.models.begin(), provider.models.end(),
            [&](const ProviderModelEntry& item) { return item.name == model.name; });
        if (found == provider.models.end()) {
            provider.models.push_back({model.name, {}});
            found = provider.models.end() - 1;
        }
        if (!model.alias.empty() &&
            std::find(found->aliases.begin(), found->aliases.end(), model.alias) == found->aliases.end()) {
            found->aliases.push_back(model.alias);
        }
    }
}

std::string catalog_provider_key(const ProviderEntry& provider) {
    JsonValue key = JsonValue::make_array();
    for (const auto* field : {&provider.provider_type, &provider.provider_name,
                              &provider.base_url, &provider.prefix}) {
        key.as_array().push_back(JsonValue::make_string(*field));
    }
    return json_stringify(key);
}

std::string catalog_identity(std::string_view kind, const std::vector<std::string_view>& parts) {
    Sha256 hash;
    hash.update(kind);
    for (const auto part : parts) {
        hash.update_byte(0);
        std::string trimmed = go_trim_space(part);
        ScopedStringZero guard(trimmed);
        hash.update(trimmed);
    }
    return hash.final_hex();
}

bool catalog_v8_group(const YamlNode& group, std::string_view family, std::string& err) {
    if (!group.map) return false;
    // 与目标宿主 expandV8Groups 一致；其余家族不接受 Compat 的 disabled。
    if (family != "openai-compatibility") {
        for (const auto& field : group.map->items) {
            const auto& name = field.first;
            if (name == "name" || name == "base-url" || name == "keys" ||
                name == "auth_index" || name == "auth-index" || name == "priority" ||
                name == "prefix" || name == "proxy-url" || name == "headers" ||
                name == "models" || name == "excluded-models" || name == "disable-cooling" ||
                name == "request-retry" || name == "request-scoped-errors" || name == "connection-pool" ||
                ((family == "gemini" || family == "interactions") && name == "allow-vertex-signatures")) continue;
            err = "unsupported provider group field";
            return false;
        }
    }
    const auto* keys = group.find("keys");
    if (!keys || keys->kind != YamlNode::Kind::Seq || !keys->seq) {
        err = "provider keys must be a YAML sequence";
        return false;
    }
    return true;
}

bool catalog_process_family(const YamlNode* seq, std::string_view family, bool v8,
                            ProviderCatalog& result, StableIDGenerator& ids, std::string& err) {
    if (!seq || seq->kind == YamlNode::Kind::Null) return true;
    if (seq->kind != YamlNode::Kind::Seq || !seq->seq) {
        err = "provider section must be a YAML sequence";
        return false;
    }
    const bool compat = family == "openai-compatibility";
    const bool vertex = family == "vertex";
    const bool gemini = family == "gemini" || family == "interactions";
    std::unordered_map<std::string, size_t> deduplicated;
    for (const auto& group : seq->seq->items) {
        if (group.kind != YamlNode::Kind::Map) {
            err = "provider entry must be a YAML mapping";
            return false;
        }
        if (v8 && !catalog_v8_group(group, family, err)) return false;
        if (compat) {
            const auto* dis = group.find("disabled");
            if (dis && dis->kind != YamlNode::Kind::Null) {
                bool disabled = false;
                if (!parse_bool_scalar(dis, disabled)) {
                    err = "disabled must be a boolean";
                    return false;
                }
                if (disabled) continue;
            }
        }
        ProviderEntry provider;
        provider.provider_type = std::string(family);
        provider.from_api_keys_codex = family == "codex" && v8;
        if (!catalog_scalar(group, "name", provider.provider_name, err) ||
            !catalog_scalar(group, "base-url", provider.base_url, err) ||
            !catalog_scalar(group, "prefix", provider.prefix, err)) return false;
        provider.prefix = normalize_model_prefix(provider.prefix);
        std::vector<OrderedModel> group_models;
        if (!catalog_models(group.find("models"), group_models, err)) return false;
        catalog_display_models(provider, group_models);
        PoolConfig group_pool;
        if (!parse_pool_node(group.find("connection-pool"), group_pool, err)) return false;
        if (family == "meta" && provider.base_url.empty()) provider.base_url = "https://api.meta.ai/v1";
        // 先校验凭据结构，再过滤宿主会移除的空地址组；不得掩盖非法类型。
        const bool removed = (compat || family == "codex" || family == "xai") && provider.base_url.empty();
        provider.provider_key = catalog_provider_key(provider);
        const auto* keys = group.find("keys");
        if (!v8 && compat && !keys) keys = group.find("api-key-entries");
        std::vector<const YamlNode*> entries;
        if (keys && keys->kind != YamlNode::Kind::Null) {
            if (keys->kind != YamlNode::Kind::Seq || !keys->seq) {
                err = "provider keys must be a YAML sequence";
                return false;
            }
            for (const auto& key : keys->seq->items) entries.push_back(&key);
        } else if (!v8 && !compat) {
            entries.push_back(&group);
        }
        const bool keyless = compat && entries.empty();
        if (keyless) entries.push_back(&group);
        for (const auto* entry : entries) {
            if (entry->kind != YamlNode::Kind::Map) {
                err = "provider key entry must be a YAML mapping";
                return false;
            }
            if (v8 && !compat && entry->find("base-url")) {
                err = "base-url belongs to the provider group";
                return false;
            }
            std::string secret;
            ScopedStringZero secret_guard(secret);
            if (!keyless && !catalog_scalar(*entry, "api-key", secret, err)) return false;
            const std::string& base = provider.base_url;
            if (!compat && (vertex ? secret.empty() : secret.empty() && base.empty())) continue;
            if (family == "meta" && (secret.empty() || secret.rfind("dca:", 0) == 0)) continue;
            ProviderCredential credential;
            std::string proxy;
            const auto* effective_prefix = compat ? group.find("prefix") : catalog_inherited(group, *entry, "prefix");
            if (effective_prefix && effective_prefix->kind != YamlNode::Kind::Null) {
                if (effective_prefix->kind != YamlNode::Kind::Scalar) {
                    err = "prefix must be a scalar";
                    return false;
                }
                credential.prefix = normalize_model_prefix(effective_prefix->scalar);
            }
            // Compat 不继承组 proxy-url，其余家族按非 null 的 key 覆盖。
            const auto* effective_proxy = compat ? (keyless ? nullptr : entry->find("proxy-url"))
                                                 : catalog_inherited(group, *entry, "proxy-url");
            if (effective_proxy && effective_proxy->kind != YamlNode::Kind::Null) {
                if (effective_proxy->kind != YamlNode::Kind::Scalar) {
                    err = "proxy-url must be a scalar";
                    return false;
                }
                proxy = go_trim_space(effective_proxy->scalar);
            }
            std::string headers;
            ScopedStringZero headers_guard(headers);
            if (!format_sorted_headers(compat ? group.find("headers") : catalog_inherited(group, *entry, "headers"),
                                        headers, err)) return false;
            PoolConfig key_pool;
            if (!keyless && !parse_pool_node(entry->find("connection-pool"), key_pool, err)) return false;
            const auto pool = compat ? merge_pool_compat(group_pool, key_pool)
                                     : merge_pool_claude_codex(group_pool, key_pool);
            const std::string pool_id = format_pool_dedup_id(pool);
            const auto* model_node = compat ? group.find("models") : catalog_inherited(group, *entry, "models");
            if (!catalog_models(model_node, credential.routing_models, err)) return false;
            const auto* excluded = compat ? nullptr : catalog_inherited(group, *entry, "excluded-models");
            if (excluded && excluded->kind != YamlNode::Kind::Null) {
                if (excluded->kind != YamlNode::Kind::Seq || !excluded->seq) { err = "excluded-models must be a sequence"; return false; }
                for (const auto& pattern : excluded->seq->items) {
                    if (pattern.kind != YamlNode::Kind::Scalar) { err = "excluded model must be a string"; return false; }
                    credential.excluded_models.push_back(go_to_lower_utf8(go_trim_space(pattern.scalar)));
                }
            }
            catalog_display_models(provider, credential.routing_models);
            if (removed) continue;
            std::string kind;
            std::vector<std::string_view> parts;
            if (compat) {
                std::string name = go_to_lower_utf8(provider.provider_name);
                if (name.empty()) name = "openai-compatibility";
                kind = "openai-compatibility:" + name;
                if (keyless) parts = {base};
                else parts = {secret, base, proxy};
            } else {
                kind = family == "interactions" ? "gemini-interactions:apikey" : std::string(family) + ":apikey";
                parts = {secret, base, proxy};
                if (!vertex) {
                    parts.push_back(credential.prefix);
                    parts.push_back(headers);
                }
            }
            if (!pool_id.empty()) parts.push_back(pool_id);
            credential.identity_digest = catalog_identity(kind, parts);
            std::string dedup_key = credential.identity_digest;
            if (vertex) {
                std::string seed = secret + "|" + base;
                ScopedStringZero seed_guard(seed);
                seed.push_back('\0');
                seed += pool_id;
                dedup_key = sha256_hex(seed);
            }
            if (gemini || vertex) {
                const auto inserted = deduplicated.emplace(dedup_key, result.providers.size());
                if (!inserted.second) {
                    if (inserted.first->second != result.providers.size()) {
                        result.providers[inserted.first->second].ambiguous = true;
                        provider.ambiguous = true;
                    }
                    continue;
                }
            }
            credential.auth_id = ids.next(kind, parts);
            credential.from_api_keys_codex = provider.from_api_keys_codex;
            provider.credentials.push_back(std::move(credential));
        }
        if (!removed) result.providers.push_back(std::move(provider));
    }
    return true;
}

} // namespace

bool model_is_excluded(const ProviderCredential& credential, const OrderedModel& model) {
    const auto matches = [](std::string_view pattern, std::string_view text) {
        size_t p = 0, t = 0, star = std::string_view::npos, resume = 0;
        while (t < text.size()) {
            if (p < pattern.size() && pattern[p] != '*' && pattern[p] == text[t]) { ++p; ++t; }
            else if (p < pattern.size() && pattern[p] == '*') { star = p++; resume = t; }
            else if (star != std::string_view::npos) { p = star + 1; t = ++resume; }
            else return false;
        }
        while (p < pattern.size() && pattern[p] == '*') ++p;
        return p == pattern.size();
    };
    const auto name = go_to_lower_utf8(go_trim_space(model.name));
    const auto alias = go_to_lower_utf8(go_trim_space(model.alias.empty() ? model.name : model.alias));
    for (const auto& pattern : credential.excluded_models) {
        if (!pattern.empty() && (matches(pattern, name) || matches(pattern, alias))) return true;
    }
    return false;
}

void clear_sensitive_json(JsonValue& value) noexcept {
    JsonValue::ArrayNode* arrays = nullptr;
    JsonValue::ObjectNode* objects = nullptr;
    const auto detach = [&](JsonValue& node) {
        if (!node.str_val.empty()) secure_zero(node.str_val.data(), node.str_val.size());
        node.str_val.clear();
        if (node.arr_node) {
            node.arr_node->next_free = arrays;
            arrays = node.arr_node;
            node.arr_node = nullptr;
        }
        if (node.obj_node) {
            node.obj_node->next_free = objects;
            objects = node.obj_node;
            node.obj_node = nullptr;
        }
        node.type = JsonValue::Type::Null;
        node.bool_val = false;
    };
    detach(value);
    while (arrays || objects) {
        if (arrays) {
            auto* current = arrays;
            arrays = current->next_free;
            for (auto& item : current->items) detach(item);
            delete current;
        } else {
            auto* current = objects;
            objects = current->next_free;
            for (auto& item : current->items) {
                if (!item.first.empty()) secure_zero(item.first.data(), item.first.size());
                detach(item.second);
            }
            delete current;
        }
    }
}

static void yaml_node_to_json(const YamlNode& root, JsonValue& out) {
    JsonValue candidate;
    ScopedJsonZero guard(candidate);
    struct Copy { const YamlNode* from; JsonValue* to; };
    std::vector<Copy> pending{{&root, &candidate}};
    while (!pending.empty()) {
        const auto item = pending.back();
        pending.pop_back();
        const auto& source = *item.from;
        auto& target = *item.to;
        if (source.kind == YamlNode::Kind::Map && source.map) {
            target = JsonValue::make_object();
            auto& fields = target.as_object();
            fields.resize(source.map->items.size());
            for (size_t i = 0; i < fields.size(); ++i) {
                fields[i].first = source.map->items[i].first;
                pending.push_back({&source.map->items[i].second, &fields[i].second});
            }
        } else if (source.kind == YamlNode::Kind::Seq && source.seq) {
            target = JsonValue::make_array();
            auto& items = target.as_array();
            items.resize(source.seq->items.size());
            for (size_t i = 0; i < items.size(); ++i) pending.push_back({&source.seq->items[i], &items[i]});
        } else if (source.kind == YamlNode::Kind::Scalar) {
            const auto& text = source.scalar;
            int64_t number = 0;
            const auto numeric = std::from_chars(text.data(), text.data() + text.size(), number);
            std::string lowered = go_to_lower_utf8(text);
            ScopedStringZero lowered_guard(lowered);
            if (!source.quoted && (lowered == "true" || lowered == "false")) {
                target = JsonValue::make_bool(lowered == "true");
            } else if (!source.quoted && !text.empty() && numeric.ec == std::errc() &&
                       numeric.ptr == text.data() + text.size()) {
                target = JsonValue::make_number_raw(text);
            } else {
                target = JsonValue::make_string(text);
            }
        }
    }
    out = std::move(candidate);
}

bool parse_yaml_to_json(std::string_view yaml, JsonValue& out, std::string* err) {
    clear_sensitive_json(out);
    if (err) err->clear();
    YamlNode root;
    std::string error;
    if (!parse_yaml_document(yaml, root, error)) {
        if (err) *err = error.empty() ? "invalid YAML mapping" : error;
        return false;
    }
    yaml_node_to_json(root, out);
    return true;
}

static bool catalog_from_yaml_node(const YamlNode& root, ProviderCatalog& out_catalog, std::string* err) {
    std::string error;
    const auto* api_keys = root.find("api-keys");
    if (api_keys && api_keys->kind != YamlNode::Kind::Null &&
        api_keys->kind != YamlNode::Kind::Map && api_keys->kind != YamlNode::Kind::Seq) {
        if (err) *err = "api-keys must be a mapping or sequence";
        return false;
    }
    const auto* v8 = api_keys && api_keys->kind == YamlNode::Kind::Map ? api_keys : nullptr;
    const std::pair<const char*, const char*> families[] = {
        {"gemini", "gemini-api-key"}, {"interactions", "interactions-api-key"},
        {"claude", "claude-api-key"}, {"codex", "codex-api-key"},
        {"xai", "xai-api-key"}, {"meta", "meta-api-key"},
        {"openai-compatibility", "openai-compatibility"}, {"vertex", "vertex-api-key"}
    };
    ProviderCatalog candidate;
    StableIDGenerator ids;
    for (const auto& family : families) {
        const auto* seq = v8 ? v8->find(family.first) : nullptr;
        const bool is_v8 = seq != nullptr;
        if (!seq) seq = root.find(family.second);
        if (!catalog_process_family(seq, family.first, is_v8, candidate, ids, error)) {
            if (err) *err = error.empty() ? "invalid provider configuration" : error;
            return false;
        }
    }
    std::unordered_map<std::string, size_t> identities;
    for (size_t i = 0; i < candidate.providers.size(); ++i) {
        auto& provider = candidate.providers[i];
        const auto key_inserted = candidate.by_key.emplace(provider.provider_key, i);
        if (!key_inserted.second) {
            provider.ambiguous = true;
            candidate.providers[key_inserted.first->second].ambiguous = true;
        }
        for (const auto& credential : provider.credentials) {
            auto& owners = candidate.by_auth_id[credential.auth_id];
            if (std::find(owners.begin(), owners.end(), i) == owners.end()) owners.push_back(i);
            const auto inserted = identities.emplace(credential.identity_digest, i);
            if (!inserted.second && inserted.first->second != i) {
                provider.ambiguous = true;
                candidate.providers[inserted.first->second].ambiguous = true;
            }
        }
    }
    out_catalog = std::move(candidate);
    return true;
}

bool extract_provider_catalog(std::string_view yaml, ProviderCatalog& catalog, std::string* err) {
    catalog = {};
    if (err) err->clear();
    YamlNode root;
    std::string error;
    if (!parse_yaml_document(yaml, root, error)) {
        if (err) *err = error.empty() ? "invalid configuration YAML" : error;
        return false;
    }
    return catalog_from_yaml_node(root, catalog, err);
}

bool parse_catalog_document(std::string_view yaml, JsonValue& doc, ProviderCatalog& catalog, std::string* err) {
    clear_sensitive_json(doc);
    catalog = {};
    if (err) err->clear();
    YamlNode root;
    std::string error;
    if (!parse_yaml_document(yaml, root, error)) {
        if (err) *err = "invalid_yaml";
        return false;
    }
    if (!catalog_from_yaml_node(root, catalog, err)) return false;
    yaml_node_to_json(root, doc);
    return true;
}

} // namespace xctf
