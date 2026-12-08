// iter.h - iterator interface and k-way merge (newest source wins on equal keys).
#pragma once
#include <memory>
#include <vector>
#include "util.h"

namespace lsm {
struct Iter {
    virtual ~Iter() = default;
    virtual bool valid() const = 0;
    virtual void seek_first() = 0;
    virtual void seek(Bytes key) = 0;  // first entry with key >= `key`
    virtual void next() = 0;
    virtual Bytes key() const = 0;
    virtual Bytes value() const = 0;
    virtual bool deleted() const = 0;  // tombstone?
};

// Children are ordered newest -> oldest. For equal keys the lowest index is returned and
// the shadowed older versions are skipped.
class MergeIter : public Iter {
public:
    explicit MergeIter(std::vector<std::unique_ptr<Iter>> children) : ch_(std::move(children)) {}
    bool valid() const override { return cur_ >= 0; }
    void seek_first() override { for (auto& c : ch_) c->seek_first(); pick(); }
    void seek(Bytes k) override { for (auto& c : ch_) c->seek(k); pick(); }
    void next() override {
        std::string k(ch_[cur_]->key());  // copy: advancing invalidates views
        for (auto& c : ch_)
            while (c->valid() && c->key() == k) c->next();
        pick();
    }
    Bytes key() const override { return ch_[cur_]->key(); }
    Bytes value() const override { return ch_[cur_]->value(); }
    bool deleted() const override { return ch_[cur_]->deleted(); }
private:
    void pick() {
        cur_ = -1;
        for (int i = 0; i < int(ch_.size()); i++)
            if (ch_[i]->valid() && (cur_ < 0 || ch_[i]->key() < ch_[cur_]->key())) cur_ = i;
    }
    std::vector<std::unique_ptr<Iter>> ch_;
    int cur_ = -1;
};
}  // namespace lsm
