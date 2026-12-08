// bloom.h - Bloom filter with double hashing (as in LevelDB). Last byte stores k.
#pragma once
#include <algorithm>
#include <vector>
#include "util.h"

namespace lsm {
struct Bloom {
    static std::string build(const std::vector<uint64_t>& hs, int bits_per_key) {
        if (bits_per_key <= 0 || hs.empty()) return {};
        size_t nbits = std::max<size_t>(64, hs.size() * size_t(bits_per_key));
        size_t bytes = (nbits + 7) / 8;
        nbits = bytes * 8;
        int k = std::clamp(int(bits_per_key * 0.69), 1, 30);
        std::string f(bytes + 1, '\0');
        f[bytes] = char(k);
        for (uint64_t h : hs) {
            uint64_t d = (h >> 17) | (h << 47);
            for (int i = 0; i < k; i++) {
                size_t b = size_t(h % nbits);
                f[b / 8] = char(uint8_t(f[b / 8]) | (1u << (b % 8)));
                h += d;
            }
        }
        return f;
    }
    static bool may_contain(const std::string& f, uint64_t h) {
        if (f.size() < 2) return true;  // no filter
        size_t bytes = f.size() - 1, nbits = bytes * 8;
        int k = uint8_t(f[bytes]);
        if (k > 30) return true;
        uint64_t d = (h >> 17) | (h << 47);
        for (int i = 0; i < k; i++) {
            size_t b = size_t(h % nbits);
            if (!((uint8_t(f[b / 8]) >> (b % 8)) & 1)) return false;
            h += d;
        }
        return true;
    }
};
}  // namespace lsm
