// Minimal ISO/IEC 18004 QR Code encoder (Byte mode, ECC Level M, Versions 1..10).
#include "qrcodegen.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace flo_phone {

namespace {

// Per-version ECC-M tables for Versions 1..10 (ISO/IEC 18004 Table 9).
struct VersionSpec {
    int version;
    int total_codewords;
    int ecc_per_block;
    int group1_blocks;
    int group1_data_cw;
    int group2_blocks;
    int group2_data_cw;
};

constexpr VersionSpec kSpecs[10] = {
    // ver, total, ecc/blk, g1_blk, g1_dcw, g2_blk, g2_dcw
    {1, 26, 10, 1, 16, 0, 0},
    {2, 44, 16, 1, 28, 0, 0},
    {3, 70, 26, 1, 44, 0, 0},
    {4, 100, 18, 2, 32, 0, 0},
    {5, 134, 24, 2, 43, 0, 0},
    {6, 172, 16, 4, 27, 0, 0},
    {7, 196, 18, 4, 31, 0, 0},
    {8, 242, 22, 2, 38, 2, 39},
    {9, 292, 22, 3, 36, 2, 37},
    {10, 346, 26, 4, 43, 1, 44},
};

// Alignment pattern center coordinates for Versions 1..10.
std::vector<int> alignment_positions(int version) {
    static const int kPos[10][3] = {
        {0, 0, 0},    // v1: none
        {6, 18, 0},   // v2
        {6, 22, 0},   // v3
        {6, 26, 0},   // v4
        {6, 30, 0},   // v5
        {6, 34, 0},   // v6
        {6, 22, 38},  // v7
        {6, 24, 42},  // v8
        {6, 26, 46},  // v9
        {6, 28, 50},  // v10
    };
    std::vector<int> out;
    for (int i = 0; i < 3; ++i) {
        if (kPos[version - 1][i] != 0)
            out.push_back(kPos[version - 1][i]);
    }
    return out;
}

uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t r = 0;
    for (int i = 7; i >= 0; --i) {
        r = uint8_t((r << 1) ^ ((r >> 7) * 0x11D));
        if ((b >> i) & 1)
            r ^= a;
    }
    return r;
}

std::vector<uint8_t> rs_divisor(int degree) {
    std::vector<uint8_t> result(size_t(degree), 0);
    result.back() = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            result[size_t(j)] = gf_mul(result[size_t(j)], root);
            if (j + 1 < degree)
                result[size_t(j)] ^= result[size_t(j + 1)];
        }
        root = gf_mul(root, 0x02);
    }
    return result;
}

std::vector<uint8_t> rs_remainder(const uint8_t *data, size_t len, const std::vector<uint8_t> &divisor) {
    std::vector<uint8_t> rem(divisor.size(), 0);
    for (size_t i = 0; i < len; ++i) {
        uint8_t factor = data[i] ^ rem[0];
        std::memmove(rem.data(), rem.data() + 1, rem.size() - 1);
        rem.back() = 0;
        for (size_t j = 0; j < divisor.size(); ++j)
            rem[j] ^= gf_mul(divisor[j], factor);
    }
    return rem;
}

class BitBuf {
public:
    void append(uint32_t val, int len) {
        for (int i = len - 1; i >= 0; --i) {
            if (bit_len_ % 8 == 0)
                bytes_.push_back(0);
            if ((val >> i) & 1U)
                bytes_.back() |= uint8_t(1U << (7 - (bit_len_ % 8)));
            ++bit_len_;
        }
    }
    int bit_len() const { return bit_len_; }
    std::vector<uint8_t> &bytes() { return bytes_; }

private:
    std::vector<uint8_t> bytes_;
    int bit_len_ = 0;
};

struct Grid {
    int n = 0;
    std::vector<uint8_t> mod;  // 0 or 1
    std::vector<uint8_t> func; // 1 if function module

    explicit Grid(int size) : n(size), mod(size_t(size * size), 0), func(size_t(size * size), 0) {}

    bool get(int r, int c) const { return mod[size_t(r * n + c)] != 0; }
    bool is_func(int r, int c) const { return func[size_t(r * n + c)] != 0; }
    void set_func(int r, int c, bool dark) {
        if (r < 0 || r >= n || c < 0 || c >= n)
            return;
        mod[size_t(r * n + c)] = dark ? 1 : 0;
        func[size_t(r * n + c)] = 1;
    }
    void set_data(int r, int c, bool dark) { mod[size_t(r * n + c)] = dark ? 1 : 0; }
};

void draw_finder(Grid &g, int cr, int cc) {
    for (int dr = -4; dr <= 4; ++dr) {
        for (int dc = -4; dc <= 4; ++dc) {
            int d = std::max(std::abs(dr), std::abs(dc));
            bool dark = (d != 2 && d != 4);
            g.set_func(cr + dr, cc + dc, dark);
        }
    }
}

void draw_alignment(Grid &g, int cr, int cc) {
    for (int dr = -2; dr <= 2; ++dr) {
        for (int dc = -2; dc <= 2; ++dc) {
            int d = std::max(std::abs(dr), std::abs(dc));
            g.set_func(cr + dr, cc + dc, d != 1);
        }
    }
}

void draw_format(Grid &g, int mask) {
    // ECC Level M format indicator bits = 00 (binary).
    int data = (0 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; ++i)
        rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412;

    // First copy (around top-left finder)
    for (int i = 0; i <= 5; ++i)
        g.set_func(8, i, ((bits >> (14 - i)) & 1) != 0);
    g.set_func(8, 7, ((bits >> 8) & 1) != 0);
    g.set_func(8, 8, ((bits >> 7) & 1) != 0);
    g.set_func(7, 8, ((bits >> 6) & 1) != 0);
    for (int i = 9; i < 15; ++i)
        g.set_func(14 - i, 8, ((bits >> (14 - i)) & 1) != 0);

    // Second copy (bottom-left and top-right)
    for (int i = 0; i < 7; ++i)
        g.set_func(g.n - 1 - i, 8, ((bits >> (14 - i)) & 1) != 0);
    for (int i = 7; i < 15; ++i)
        g.set_func(8, g.n - 15 + i, ((bits >> (14 - i)) & 1) != 0);

    // Dark module always at (4*version + 9, 8) = (n - 8, 8)
    g.set_func(g.n - 8, 8, true);
}

void draw_version(Grid &g, int version) {
    if (version < 7)
        return;
    int rem = version;
    for (int i = 0; i < 12; ++i)
        rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    int bits = (version << 12) | rem;
    for (int i = 0; i < 18; ++i) {
        bool dark = ((bits >> i) & 1) != 0;
        int a = g.n - 11 + (i % 3);
        int b = i / 3;
        g.set_func(a, b, dark);
        g.set_func(b, a, dark);
    }
}

void draw_function_patterns(Grid &g, int version) {
    // Timing patterns
    for (int i = 0; i < g.n; ++i) {
        g.set_func(6, i, (i % 2) == 0);
        g.set_func(i, 6, (i % 2) == 0);
    }
    // Finder patterns + separators
    draw_finder(g, 3, 3);
    draw_finder(g, 3, g.n - 4);
    draw_finder(g, g.n - 4, 3);

    // Alignment patterns
    auto pos = alignment_positions(version);
    for (size_t i = 0; i < pos.size(); ++i) {
        for (size_t j = 0; j < pos.size(); ++j) {
            if ((i == 0 && j == 0) || (i == 0 && j + 1 == pos.size()) || (i + 1 == pos.size() && j == 0))
                continue;
            draw_alignment(g, pos[i], pos[j]);
        }
    }

    // Reserve format & version modules (mask 0 placeholder)
    draw_format(g, 0);
    draw_version(g, version);
}

void place_codewords(Grid &g, const std::vector<uint8_t> &cw) {
    size_t bit_idx = 0;
    const size_t total_bits = cw.size() * 8;
    for (int right = g.n - 1; right >= 1; right -= 2) {
        if (right == 6)
            right = 5;
        for (int vert = 0; vert < g.n; ++vert) {
            bool upward = (((right + 1) & 2) == 0);
            int r = upward ? (g.n - 1 - vert) : vert;
            for (int j = 0; j < 2; ++j) {
                int c = right - j;
                if (!g.is_func(r, c)) {
                    bool dark = false;
                    if (bit_idx < total_bits)
                        dark = ((cw[bit_idx >> 3] >> (7 - (bit_idx & 7))) & 1) != 0;
                    g.set_data(r, c, dark);
                    ++bit_idx;
                }
            }
        }
    }
}

void apply_mask(Grid &g, int mask) {
    for (int r = 0; r < g.n; ++r) {
        for (int c = 0; c < g.n; ++c) {
            if (g.is_func(r, c))
                continue;
            bool inv = false;
            switch (mask) {
            case 0: inv = ((r + c) % 2) == 0; break;
            case 1: inv = (r % 2) == 0; break;
            case 2: inv = (c % 3) == 0; break;
            case 3: inv = ((r + c) % 3) == 0; break;
            case 4: inv = ((r / 2 + c / 3) % 2) == 0; break;
            case 5: inv = ((r * c) % 2 + (r * c) % 3) == 0; break;
            case 6: inv = (((r * c) % 2 + (r * c) % 3) % 2) == 0; break;
            case 7: inv = (((r + c) % 2 + (r * c) % 3) % 2) == 0; break;
            }
            if (inv)
                g.mod[size_t(r * g.n + c)] ^= 1;
        }
    }
}

int penalty_score(const Grid &g) {
    int score = 0;
    // Rule 1: runs of 5+ same color in rows and columns
    for (int r = 0; r < g.n; ++r) {
        int run = 1;
        for (int c = 1; c < g.n; ++c) {
            if (g.get(r, c) == g.get(r, c - 1)) {
                ++run;
            } else {
                if (run >= 5)
                    score += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5)
            score += 3 + (run - 5);
    }
    for (int c = 0; c < g.n; ++c) {
        int run = 1;
        for (int r = 1; r < g.n; ++r) {
            if (g.get(r, c) == g.get(r - 1, c)) {
                ++run;
            } else {
                if (run >= 5)
                    score += 3 + (run - 5);
                run = 1;
            }
        }
        if (run >= 5)
            score += 3 + (run - 5);
    }
    // Rule 2: 2x2 blocks of same color
    for (int r = 0; r < g.n - 1; ++r) {
        for (int c = 0; c < g.n - 1; ++c) {
            bool b = g.get(r, c);
            if (b == g.get(r, c + 1) && b == g.get(r + 1, c) && b == g.get(r + 1, c + 1))
                score += 3;
        }
    }
    // Rule 3: finder-like 1:1:3:1:1 patterns (10111010000 or 00001011101)
    auto match_pat = [](uint16_t w) { return (w & 0x7FF) == 0x5D0 || (w & 0x7FF) == 0x05D; };
    for (int r = 0; r < g.n; ++r) {
        uint16_t w = 0;
        for (int c = 0; c < g.n; ++c) {
            w = uint16_t(((w << 1) | (g.get(r, c) ? 1 : 0)) & 0x7FF);
            if (c >= 10 && match_pat(w))
                score += 40;
        }
    }
    for (int c = 0; c < g.n; ++c) {
        uint16_t w = 0;
        for (int r = 0; r < g.n; ++r) {
            w = uint16_t(((w << 1) | (g.get(r, c) ? 1 : 0)) & 0x7FF);
            if (r >= 10 && match_pat(w))
                score += 40;
        }
    }
    // Rule 4: dark ratio balance
    int dark = 0;
    for (uint8_t m : g.mod)
        dark += m;
    int total = g.n * g.n;
    int k = (std::abs(dark * 20 - total * 10) + total - 1) / total - 1;
    if (k > 0)
        score += k * 10;
    return score;
}

} // namespace

std::vector<std::string> encode_qr(const std::string &text) {
    // Pick smallest version (1..10) that fits Byte mode payload with ECC-M.
    const VersionSpec *spec = nullptr;
    int data_cw_total = 0;
    for (const auto &s : kSpecs) {
        int cap = s.group1_blocks * s.group1_data_cw + s.group2_blocks * s.group2_data_cw;
        int count_bits = (s.version <= 9) ? 8 : 16;
        int needed_bits = 4 + count_bits + int(text.size()) * 8;
        if (needed_bits <= cap * 8) {
            spec = &s;
            data_cw_total = cap;
            break;
        }
    }
    if (!spec)
        return {};

    // Build data bit stream: mode 0100 (Byte), count, payload, terminator, pad.
    BitBuf bb;
    bb.append(0x4, 4);
    bb.append(uint32_t(text.size()), spec->version <= 9 ? 8 : 16);
    for (unsigned char ch : text)
        bb.append(ch, 8);

    const int capacity_bits = data_cw_total * 8;
    const int term = std::min(4, capacity_bits - bb.bit_len());
    bb.append(0, term);
    while (bb.bit_len() % 8 != 0)
        bb.append(0, 1);

    uint8_t pad = 0xEC;
    while (int(bb.bytes().size()) < data_cw_total) {
        bb.append(pad, 8);
        pad = (pad == 0xEC) ? 0x11 : 0xEC;
    }

    // Split into RS blocks and compute ECC codewords.
    const auto div = rs_divisor(spec->ecc_per_block);
    std::vector<std::vector<uint8_t>> data_blocks;
    std::vector<std::vector<uint8_t>> ecc_blocks;
    size_t offset = 0;
    for (int i = 0; i < spec->group1_blocks; ++i) {
        const uint8_t *p = bb.bytes().data() + offset;
        data_blocks.emplace_back(p, p + spec->group1_data_cw);
        ecc_blocks.push_back(rs_remainder(p, size_t(spec->group1_data_cw), div));
        offset += size_t(spec->group1_data_cw);
    }
    for (int i = 0; i < spec->group2_blocks; ++i) {
        const uint8_t *p = bb.bytes().data() + offset;
        data_blocks.emplace_back(p, p + spec->group2_data_cw);
        ecc_blocks.push_back(rs_remainder(p, size_t(spec->group2_data_cw), div));
        offset += size_t(spec->group2_data_cw);
    }

    // Interleave data codewords, then ECC codewords.
    std::vector<uint8_t> interleaved;
    interleaved.reserve(size_t(spec->total_codewords));
    const int max_dcw = std::max(spec->group1_data_cw, spec->group2_data_cw);
    for (int i = 0; i < max_dcw; ++i) {
        for (const auto &blk : data_blocks) {
            if (i < int(blk.size()))
                interleaved.push_back(blk[size_t(i)]);
        }
    }
    for (int i = 0; i < spec->ecc_per_block; ++i) {
        for (const auto &blk : ecc_blocks)
            interleaved.push_back(blk[size_t(i)]);
    }

    // Build grid and pick lowest-penalty mask (0..7).
    const int n = 17 + 4 * spec->version;
    Grid base(n);
    draw_function_patterns(base, spec->version);
    place_codewords(base, interleaved);

    int best_mask = 0;
    int best_penalty = 1 << 30;
    Grid best_grid(n);
    for (int mask = 0; mask < 8; ++mask) {
        Grid candidate = base;
        apply_mask(candidate, mask);
        draw_format(candidate, mask);
        int pen = penalty_score(candidate);
        if (pen < best_penalty) {
            best_penalty = pen;
            best_mask = mask;
            best_grid = std::move(candidate);
        }
    }
    (void)best_mask;

    std::vector<std::string> rows(size_t(n), std::string(size_t(n), '0'));
    for (int r = 0; r < n; ++r) {
        for (int c = 0; c < n; ++c) {
            if (best_grid.get(r, c))
                rows[size_t(r)][size_t(c)] = '1';
        }
    }
    return rows;
}

} // namespace flo_phone
