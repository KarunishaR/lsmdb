// wal.h - write-ahead log. Record: crc32 | len | type | varint klen | varint vlen | key | value.
// The CRC covers len and the payload. Replay stops at the first torn/corrupt record.
#pragma once
#include <fstream>
#include <functional>
#include <sstream>
#include "util.h"

namespace lsm {
class Wal {
public:
    Wal(const std::string& path, bool sync) : sync_(sync) {
        fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd_ < 0) fail("open wal " + path + ": " + strerror(errno));
    }
    ~Wal() { if (fd_ >= 0) ::close(fd_); }
    Wal(const Wal&) = delete;
    Wal& operator=(const Wal&) = delete;

    // One write() call per record. A process crash (kill -9) can never tear a record that
    // write() already returned from; torn records only come from OS crash / power loss.
    uint64_t append(bool del, Bytes k, Bytes v) {
        std::string rec;
        put32(rec, 0);  // crc placeholder
        put32(rec, 0);  // len placeholder
        rec.push_back(del ? 0 : 1);
        put_varint(rec, k.size());
        put_varint(rec, v.size());
        rec.append(k.data(), k.size());
        rec.append(v.data(), v.size());
        uint32_t len = uint32_t(rec.size() - 8);
        std::memcpy(&rec[4], &len, 4);
        uint32_t c = crc32(rec.data() + 4, rec.size() - 4);
        std::memcpy(&rec[0], &c, 4);
        write_full(fd_, rec.data(), rec.size());
        if (sync_ && ::fdatasync(fd_) != 0) fail("fdatasync failed");
        return rec.size();
    }

    static size_t replay(const std::string& path, const std::function<void(bool, Bytes, Bytes)>& fn) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return 0;
        std::ostringstream ss; ss << f.rdbuf();
        std::string d = ss.str();
        size_t pos = 0, n = 0;
        while (pos + 8 <= d.size()) {
            uint32_t crc = get32(d.data() + pos), len = get32(d.data() + pos + 4);
            if (len < 3 || len > d.size() - pos - 8) break;
            if (crc32(d.data() + pos + 4, 4 + len) != crc) break;
            const char* p = d.data() + pos + 8; const char* end = p + len;
            uint8_t type = uint8_t(*p++);
            uint64_t kl, vl;
            if (type > 1 || !get_varint(p, end, kl) || !get_varint(p, end, vl)) break;
            if (kl > uint64_t(end - p) || vl > uint64_t(end - p) - kl) break;
            fn(type == 0, Bytes(p, kl), Bytes(p + kl, vl));
            pos += 8 + len; n++;
        }
        return n;
    }
private:
    int fd_ = -1; bool sync_;
};
}  // namespace lsm
