// util.h - checksums, varints, hashing, file helpers, stats.
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace lsm {
using Bytes = std::string_view;

[[noreturn]] inline void fail(const std::string& m) { throw std::runtime_error(m); }

// CRC-32 (IEEE 802.3), table driven.
inline uint32_t crc32(const void* data, size_t n) {
    static const std::array<uint32_t, 256> T = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    auto p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; i++) c = T[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

// Fixed-width little-endian helpers (host assumed little-endian, true for x86/ARM Linux/macOS).
inline void put32(std::string& s, uint32_t v) { s.append(reinterpret_cast<const char*>(&v), 4); }
inline void put64(std::string& s, uint64_t v) { s.append(reinterpret_cast<const char*>(&v), 8); }
inline uint32_t get32(const char* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint64_t get64(const char* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }

inline void put_varint(std::string& s, uint64_t v) {
    while (v >= 128) { s.push_back(char(v | 128)); v >>= 7; }
    s.push_back(char(v));
}
inline bool get_varint(const char*& p, const char* end, uint64_t& v) {
    v = 0;
    for (int shift = 0; shift <= 63 && p < end; shift += 7) {
        uint64_t b = (uint8_t)*p++;
        v |= (b & 127) << shift;
        if (!(b & 128)) return true;
    }
    return false;
}

inline uint64_t hash64(Bytes s) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ (s.size() * 0xff51afd7ed558ccdULL);
    for (unsigned char c : s) { h ^= c; h *= 0x100000001b3ULL; }
    h ^= h >> 33; h *= 0xff51afd7ed558ccdULL; h ^= h >> 33; h *= 0xc4ceb9fe1a85ec53ULL; h ^= h >> 33;
    return h;
}

inline void write_full(int fd, const char* p, size_t n) {
    while (n) {
        ssize_t w = ::write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; fail(std::string("write failed: ") + strerror(errno)); }
        p += w; n -= size_t(w);
    }
}
inline void pread_full(int fd, char* p, size_t n, uint64_t off) {
    while (n) {
        ssize_t r = ::pread(fd, p, n, off_t(off));
        if (r < 0) { if (errno == EINTR) continue; fail(std::string("pread failed: ") + strerror(errno)); }
        if (r == 0) fail("unexpected EOF");
        p += r; n -= size_t(r); off += uint64_t(r);
    }
}
inline void fsync_dir(const std::string& dir) {
    int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
}

// Buffered sequential writer used for SSTables.
class FileWriter {
public:
    explicit FileWriter(const std::string& path) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd_ < 0) fail("open " + path + ": " + strerror(errno));
    }
    ~FileWriter() { if (fd_ >= 0) ::close(fd_); }
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;
    void append(const void* p, size_t n) {
        buf_.append(static_cast<const char*>(p), n); off_ += n;
        if (buf_.size() >= (1u << 16)) flush();
    }
    void flush() { write_full(fd_, buf_.data(), buf_.size()); buf_.clear(); }
    void sync() { flush(); if (::fsync(fd_) != 0) fail("fsync failed"); }
    void close() { flush(); ::close(fd_); fd_ = -1; }
    uint64_t offset() const { return off_; }
private:
    int fd_ = -1; std::string buf_; uint64_t off_ = 0;
};

struct Stats {
    std::atomic<uint64_t> user_bytes{0}, wal_bytes{0}, flush_bytes{0}, compact_write_bytes{0};
    std::atomic<uint64_t> puts{0}, gets{0}, bloom_checks{0}, bloom_negatives{0}, block_reads{0};
};
}  // namespace lsm
