// sstable.h - immutable sorted table.
//
// File layout:
//   [data block]* [filter block] [index block] [footer]
// Every block is followed by a CRC32 of its bytes. Entry: type(1) | varint klen | varint vlen | key | value.
// Footer (52 bytes): index_off, index_size, filter_off, filter_size, num_entries, magic (6 x u64) | crc32.
#pragma once
#include <sys/stat.h>

#include <algorithm>
#include <memory>
#include <vector>

#include "bloom.h"
#include "iter.h"
#include "util.h"

namespace lsm {
constexpr uint64_t kTableMagic = 0x4C534D5441424C45ULL;
constexpr size_t kFooterSize = 52;

struct Entry { std::string key, value; bool del; };
struct BlockIdx { std::string last_key; uint64_t off; uint32_t size; };

class TableBuilder {
public:
    TableBuilder(const std::string& path, size_t block_size, int bloom_bits)
        : w_(path), block_size_(block_size), bits_(bloom_bits) {}

    void add(Bytes key, Bytes value, bool del) {
        if (n_ == 0) smallest_.assign(key);
        blk_.push_back(del ? 0 : 1);
        put_varint(blk_, key.size());
        put_varint(blk_, value.size());
        blk_.append(key.data(), key.size());
        blk_.append(value.data(), value.size());
        last_.assign(key);
        hashes_.push_back(hash64(key));
        n_++;
        if (blk_.size() >= block_size_) flush_block();
    }
    uint64_t estimated_size() const { return w_.offset() + blk_.size(); }
    uint64_t count() const { return n_; }

    uint64_t finish() {
        if (!blk_.empty()) flush_block();
        std::string filter = Bloom::build(hashes_, bits_);
        uint64_t foff = w_.offset();
        w_.append(filter.data(), filter.size());
        uint32_t c = crc32(filter.data(), filter.size());
        w_.append(&c, 4);

        std::string idx;
        for (auto& b : idx_) {
            put_varint(idx, b.last_key.size());
            idx.append(b.last_key);
            put64(idx, b.off);
            put32(idx, b.size);
        }
        uint64_t ioff = w_.offset();
        w_.append(idx.data(), idx.size());
        c = crc32(idx.data(), idx.size());
        w_.append(&c, 4);

        std::string f;
        put64(f, ioff); put64(f, idx.size()); put64(f, foff); put64(f, filter.size());
        put64(f, n_); put64(f, kTableMagic);
        put32(f, crc32(f.data(), f.size()));
        w_.append(f.data(), f.size());
        uint64_t size = w_.offset();
        w_.sync();   // table must be durable before the manifest references it
        w_.close();
        return size;
    }

private:
    void flush_block() {
        uint64_t off = w_.offset();
        w_.append(blk_.data(), blk_.size());
        uint32_t c = crc32(blk_.data(), blk_.size());
        w_.append(&c, 4);
        idx_.push_back({last_, off, uint32_t(blk_.size())});
        blk_.clear();
    }
    FileWriter w_;
    size_t block_size_;
    int bits_;
    std::string blk_, last_, smallest_;
    std::vector<BlockIdx> idx_;
    std::vector<uint64_t> hashes_;
    uint64_t n_ = 0;
};

class Table {
public:
    static std::shared_ptr<Table> open(const std::string& path, uint64_t number, Stats* st) {
        std::shared_ptr<Table> t(new Table());
        t->path_ = path; t->number_ = number; t->st_ = st;
        t->fd_ = ::open(path.c_str(), O_RDONLY);
        if (t->fd_ < 0) fail("open " + path + ": " + strerror(errno));
        struct stat sb;
        if (::fstat(t->fd_, &sb) != 0) fail("fstat " + path);
        t->size_ = uint64_t(sb.st_size);
        if (t->size_ < kFooterSize) fail("sstable too small: " + path);

        char f[kFooterSize];
        pread_full(t->fd_, f, kFooterSize, t->size_ - kFooterSize);
        if (crc32(f, 48) != get32(f + 48) || get64(f + 40) != kTableMagic) fail("bad sstable footer: " + path);
        uint64_t ioff = get64(f), isz = get64(f + 8), foff = get64(f + 16), fsz = get64(f + 24);

        std::string idx = t->read_checked(ioff, isz);
        t->filter_ = t->read_checked(foff, fsz);
        const char* p = idx.data(); const char* end = p + idx.size();
        while (p < end) {
            uint64_t kl;
            if (!get_varint(p, end, kl) || kl + 12 > uint64_t(end - p)) fail("corrupt index: " + path);
            BlockIdx b;
            b.last_key.assign(p, kl); p += kl;
            b.off = get64(p); b.size = get32(p + 8); p += 12;
            t->index_.push_back(std::move(b));
        }
        if (t->index_.empty()) fail("empty sstable: " + path);
        t->largest_ = t->index_.back().last_key;
        t->smallest_ = t->read_block(0).front().key;
        return t;
    }
    ~Table() {
        if (fd_ >= 0) ::close(fd_);
        if (obsolete_.load()) ::unlink(path_.c_str());
    }
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    const std::string& smallest() const { return smallest_; }
    const std::string& largest() const { return largest_; }
    uint64_t size() const { return size_; }
    uint64_t number() const { return number_; }
    size_t num_blocks() const { return index_.size(); }
    void mark_obsolete() { obsolete_.store(true); }

    // Index of the first block whose last key >= key (== num_blocks() if none).
    size_t find_block(Bytes key) const {
        size_t lo = 0, hi = index_.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (Bytes(index_[mid].last_key) < key) lo = mid + 1; else hi = mid;
        }
        return lo;
    }

    bool get(Bytes key, std::string* v, bool* del) const {
        st_->bloom_checks++;
        if (!Bloom::may_contain(filter_, hash64(key))) { st_->bloom_negatives++; return false; }
        size_t b = find_block(key);
        if (b == index_.size()) return false;
        auto es = read_block(b);
        auto it = std::lower_bound(es.begin(), es.end(), key,
                                   [](const Entry& e, Bytes k) { return Bytes(e.key) < k; });
        if (it == es.end() || Bytes(it->key) != key) return false;
        *v = it->value; *del = it->del;
        return true;
    }

    std::vector<Entry> read_block(size_t i) const {
        const BlockIdx& h = index_[i];
        std::string buf = read_checked(h.off, h.size);
        st_->block_reads++;
        std::vector<Entry> out;
        const char* p = buf.data(); const char* end = p + buf.size();
        while (p < end) {
            uint8_t type = uint8_t(*p++);
            uint64_t kl, vl;
            if (type > 1 || !get_varint(p, end, kl) || !get_varint(p, end, vl) ||
                kl > uint64_t(end - p) || vl > uint64_t(end - p) - kl)
                fail("corrupt block in " + path_);
            out.push_back({std::string(p, kl), std::string(p + kl, vl), type == 0});
            p += kl + vl;
        }
        return out;
    }

private:
    Table() = default;
    std::string read_checked(uint64_t off, uint64_t sz) const {
        if (off + sz + 4 > size_) fail("block out of range in " + path_);
        std::string buf(sz + 4, '\0');
        pread_full(fd_, buf.data(), buf.size(), off);
        if (crc32(buf.data(), sz) != get32(buf.data() + sz)) fail("checksum mismatch in " + path_);
        buf.resize(sz);
        return buf;
    }
    int fd_ = -1;
    std::string path_, smallest_, largest_, filter_;
    uint64_t number_ = 0, size_ = 0;
    std::vector<BlockIdx> index_;
    Stats* st_ = nullptr;
    std::atomic<bool> obsolete_{false};
};

class TableIter : public Iter {
public:
    explicit TableIter(std::shared_ptr<Table> t) : t_(std::move(t)) {}
    bool valid() const override { return valid_; }
    void seek_first() override { load(0); }
    void seek(Bytes key) override {
        load(t_->find_block(key));
        if (!valid_) return;
        pos_ = size_t(std::lower_bound(es_.begin(), es_.end(), key,
                      [](const Entry& e, Bytes k) { return Bytes(e.key) < k; }) - es_.begin());
        if (pos_ >= es_.size()) load(bi_ + 1);
    }
    void next() override { if (++pos_ >= es_.size()) load(bi_ + 1); }
    Bytes key() const override { return es_[pos_].key; }
    Bytes value() const override { return es_[pos_].value; }
    bool deleted() const override { return es_[pos_].del; }
private:
    void load(size_t b) {
        bi_ = b;
        if (b >= t_->num_blocks()) { valid_ = false; es_.clear(); return; }
        es_ = t_->read_block(b); pos_ = 0; valid_ = !es_.empty();
    }
    std::shared_ptr<Table> t_;
    size_t bi_ = 0, pos_ = 0;
    std::vector<Entry> es_;
    bool valid_ = false;
};
}  // namespace lsm
