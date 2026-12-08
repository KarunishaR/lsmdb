// memtable.h - insert-only skip list. One writer at a time (external lock), lock-free readers.
// Ordering: user key ascending, sequence number descending (newest version first).
#pragma once
#include <atomic>
#include <memory>
#include "iter.h"
#include "util.h"

namespace lsm {
class MemTable {
public:
    static constexpr int kMaxH = 12;
    struct Node {
        std::string key, value;
        uint64_t seq;
        bool del;
        std::unique_ptr<std::atomic<Node*>[]> next;
        Node(Bytes k, Bytes v, uint64_t s, bool d, int h)
            : key(k), value(v), seq(s), del(d), next(new std::atomic<Node*>[h]) {
            for (int i = 0; i < h; i++) next[i].store(nullptr, std::memory_order_relaxed);
        }
    };

    MemTable() : head_(new Node("", "", 0, false, kMaxH)) {}
    ~MemTable() {
        Node* n = head_->next[0].load();
        delete head_;
        while (n) { Node* nx = n->next[0].load(); delete n; n = nx; }
    }
    MemTable(const MemTable&) = delete;
    MemTable& operator=(const MemTable&) = delete;

    void insert(Bytes key, uint64_t seq, Bytes val, bool del) {
        Node* prev[kMaxH];
        for (int i = 0; i < kMaxH; i++) prev[i] = head_;
        find_ge(key, seq, prev);
        int h = random_height();
        if (h > max_h_.load(std::memory_order_relaxed)) max_h_.store(h, std::memory_order_relaxed);
        Node* n = new Node(key, val, seq, del, h);
        for (int i = 0; i < h; i++) {
            n->next[i].store(prev[i]->next[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
            prev[i]->next[i].store(n, std::memory_order_release);
        }
        usage_.fetch_add(key.size() + val.size() + 64, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
    }
    // Newest version of `key` with seq <= snap. Returns true if any version exists.
    bool get(Bytes key, uint64_t snap, std::string* v, bool* del) const {
        Node* n = find_ge(key, snap, nullptr);
        if (n && n->key == key) { *v = n->value; *del = n->del; return true; }
        return false;
    }
    size_t usage() const { return usage_.load(std::memory_order_relaxed); }
    size_t count() const { return count_.load(std::memory_order_relaxed); }
    bool empty() const { return count() == 0; }
    Node* first() const { return head_->next[0].load(std::memory_order_acquire); }
    Node* seek_node(Bytes key) const { return find_ge(key, UINT64_MAX, nullptr); }

private:
    static bool before(Bytes k1, uint64_t s1, Bytes k2, uint64_t s2) {
        int c = k1.compare(k2);
        return c < 0 || (c == 0 && s1 > s2);
    }
    Node* find_ge(Bytes key, uint64_t seq, Node** prev) const {
        Node* x = head_;
        int lvl = max_h_.load(std::memory_order_relaxed) - 1;
        while (true) {
            Node* nx = x->next[lvl].load(std::memory_order_acquire);
            if (nx && before(nx->key, nx->seq, key, seq)) x = nx;
            else {
                if (prev) prev[lvl] = x;
                if (lvl == 0) return nx;
                lvl--;
            }
        }
    }
    int random_height() {
        int h = 1;
        rng_ = rng_ * 6364136223846793005ULL + 1442695040888963407ULL;
        uint64_t r = rng_ >> 33;
        while (h < kMaxH && (r & 3) == 0) { h++; r >>= 2; }
        return h;
    }
    Node* head_;
    std::atomic<int> max_h_{1};
    std::atomic<size_t> usage_{0}, count_{0};
    uint64_t rng_ = 0xC0FFEE1234567ULL;  // writer-only
};

// Iterates newest-visible version per key, as of snapshot `snap`. Tombstones are returned.
class MemIter : public Iter {
public:
    MemIter(std::shared_ptr<const MemTable> m, uint64_t snap) : m_(std::move(m)), snap_(snap) {}
    bool valid() const override { return n_ != nullptr; }
    void seek_first() override { n_ = m_->first(); skip_invisible(); }
    void seek(Bytes k) override { n_ = m_->seek_node(k); skip_invisible(); }
    void next() override {
        Bytes k = n_->key;  // node memory is stable while the memtable lives
        do n_ = n_->next[0].load(std::memory_order_acquire);
        while (n_ && n_->key == k);
        skip_invisible();
    }
    Bytes key() const override { return n_->key; }
    Bytes value() const override { return n_->value; }
    bool deleted() const override { return n_->del; }
private:
    void skip_invisible() {
        while (n_ && n_->seq > snap_) n_ = n_->next[0].load(std::memory_order_acquire);
    }
    std::shared_ptr<const MemTable> m_;
    MemTable::Node* n_ = nullptr;
    uint64_t snap_;
};
}  // namespace lsm
