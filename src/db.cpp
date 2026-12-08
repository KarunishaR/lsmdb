#include "db.h"

#include <sys/file.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
namespace lsm {

using TableVec = std::vector<std::shared_ptr<Table>>;

static uint64_t total_bytes(const TableVec& v) {
    uint64_t s = 0;
    for (auto& t : v) s += t->size();
    return s;
}
static TableVec overlapping(const TableVec& files, const std::string& lo, const std::string& hi) {
    TableVec out;
    for (auto& f : files)
        if (!(f->largest() < lo || f->smallest() > hi)) out.push_back(f);
    return out;
}
static void erase_tables(TableVec& vec, const TableVec& rm) {
    vec.erase(std::remove_if(vec.begin(), vec.end(),
                             [&](const std::shared_ptr<Table>& t) { return std::find(rm.begin(), rm.end(), t) != rm.end(); }),
              vec.end());
}
static void sort_level(TableVec& v) {
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a->smallest() < b->smallest(); });
}

DB::DB(const std::string& dir, const Options& opt) : dir_(dir), opt_(opt) {
    if (opt_.l0_stall_trigger <= opt_.l0_compaction_trigger) opt_.l0_stall_trigger = opt_.l0_compaction_trigger + 4;
    fs::create_directories(dir_);
    lock_fd_ = ::open((dir_ + "/LOCK").c_str(), O_CREAT | O_RDWR, 0644);
    if (lock_fd_ < 0) fail("cannot open LOCK file");
    if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) fail("database is locked by another process: " + dir_);
    compact_ptr_.assign(kNumLevels, "");
}

DB::~DB() {
    { std::lock_guard<std::mutex> l(mu_); shutting_down_ = true; }
    bg_cv_.notify_all();
    if (bg_.joinable()) bg_.join();
    if (lock_fd_ >= 0) ::close(lock_fd_);
}

std::unique_ptr<DB> DB::open(const std::string& dir, const Options& opt) {
    std::unique_ptr<DB> db(new DB(dir, opt));
    db->recover();
    db->bg_ = std::thread(&DB::bg_loop, db.get());
    return db;
}

std::string DB::path(uint64_t n, const char* ext) const {
    char b[40];
    std::snprintf(b, sizeof b, "%06llu.%s", (unsigned long long)n, ext);
    return dir_ + "/" + b;
}

uint64_t DB::max_bytes_for_level(int level) const {
    return uint64_t(double(opt_.level1_max_bytes) * std::pow(opt_.level_multiplier, level - 1));
}

// ------------------------------------------------------------------ manifest
// Text file: "next N", "log N", "file <level> <number>"..., "crc <hex>" (CRC of everything before it).
// Replaced atomically (write tmp, fsync, rename, fsync dir) so a crash leaves either the old or the new one.
void DB::write_manifest(const Version& v, uint64_t log_number) {
    std::ostringstream body;
    body << "next " << next_file_.load() << "\nlog " << log_number << "\n";
    for (int l = 0; l < kNumLevels; l++)
        for (auto& t : v.levels[l]) body << "file " << l << " " << t->number() << "\n";
    std::string b = body.str();
    char crc[32];
    std::snprintf(crc, sizeof crc, "crc %08x\n", crc32(b.data(), b.size()));
    b += crc;
    std::string tmp = dir_ + "/MANIFEST.tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) fail("cannot write manifest");
    try { write_full(fd, b.data(), b.size()); } catch (...) { ::close(fd); throw; }
    if (::fsync(fd) != 0) { ::close(fd); fail("fsync manifest"); }
    ::close(fd);
    if (::rename(tmp.c_str(), (dir_ + "/MANIFEST").c_str()) != 0) fail("rename manifest");
    fsync_dir(dir_);
}

// ------------------------------------------------------------------ recovery
void DB::recover() {
    auto v = std::make_shared<Version>();
    uint64_t next = 1, log = 0;
    std::set<uint64_t> live;
    std::string mpath = dir_ + "/MANIFEST";
    if (fs::exists(mpath)) {
        std::ifstream f(mpath);
        std::stringstream ss; ss << f.rdbuf();
        std::string all = ss.str();
        size_t cpos = all.rfind("crc ");
        if (cpos == std::string::npos) fail("manifest has no checksum");
        unsigned want = 0;
        std::sscanf(all.c_str() + cpos + 4, "%x", &want);
        if (crc32(all.data(), cpos) != want) fail("manifest checksum mismatch");
        std::istringstream in(all.substr(0, cpos));
        std::string tag;
        while (in >> tag) {
            if (tag == "next") in >> next;
            else if (tag == "log") in >> log;
            else if (tag == "file") {
                int lvl; uint64_t num; in >> lvl >> num;
                if (lvl < 0 || lvl >= kNumLevels) fail("manifest: bad level");
                v->levels[lvl].push_back(Table::open(path(num, "sst"), num, &stats_));
                live.insert(num);
            } else fail("manifest: unknown record " + tag);
        }
        for (int l = 1; l < kNumLevels; l++) sort_level(v->levels[l]);
    }

    // Remove files the manifest does not know about (crash leftovers) and collect logs to replay.
    std::vector<uint64_t> logs;
    uint64_t max_seen = next;
    for (auto& e : fs::directory_iterator(dir_)) {
        std::string name = e.path().filename().string();
        if (name == "MANIFEST.tmp") { fs::remove(e.path()); continue; }
        unsigned long long n = 0;
        if (name.size() > 4 && name.substr(name.size() - 4) == ".sst" && std::sscanf(name.c_str(), "%llu", &n) == 1) {
            max_seen = std::max<uint64_t>(max_seen, n + 1);
            if (!live.count(n)) fs::remove(e.path());
        } else if (name.size() > 4 && name.substr(name.size() - 4) == ".log" && std::sscanf(name.c_str(), "%llu", &n) == 1) {
            max_seen = std::max<uint64_t>(max_seen, n + 1);
            if (n >= log) logs.push_back(n); else fs::remove(e.path());
        }
    }
    next_file_ = std::max(next, max_seen);
    std::sort(logs.begin(), logs.end());

    auto mem = std::make_shared<MemTable>();
    for (uint64_t ln : logs)
        Wal::replay(path(ln, "log"), [&](bool del, Bytes k, Bytes val) { mem->insert(k, ++seq_, val, del); });

    uint64_t newlog = next_file_++;
    wal_ = std::make_unique<Wal>(path(newlog, "log"), opt_.sync_writes);
    fsync_dir(dir_);
    if (!mem->empty()) {
        auto t = build_table(mem);
        v->levels[0].insert(v->levels[0].begin(), t);
    }
    log_number_ = manifest_log_ = newlog;
    version_ = v;
    write_manifest(*v, newlog);
    for (uint64_t ln : logs) fs::remove(path(ln, "log"));
    mem_ = std::make_shared<MemTable>();
}

std::shared_ptr<Table> DB::build_table(const std::shared_ptr<MemTable>& mem) {
    uint64_t num = next_file_++;
    std::string p = path(num, "sst");
    TableBuilder b(p, opt_.block_size, opt_.bloom_bits);
    MemIter it(mem, UINT64_MAX);
    for (it.seek_first(); it.valid(); it.next()) b.add(it.key(), it.value(), it.deleted());
    uint64_t sz = b.finish();
    stats_.flush_bytes += sz;
    return Table::open(p, num, &stats_);
}

// ------------------------------------------------------------------ write path
void DB::write(Bytes k, Bytes v, bool del) {
    std::lock_guard<std::mutex> wl(write_mu_);
    make_room();
    stats_.wal_bytes += wal_->append(del, k, v);
    mem_->insert(k, ++seq_, v, del);
    stats_.user_bytes += k.size() + v.size();
    stats_.puts++;
}

void DB::rotate_locked() {  // requires write_mu_ and mu_
    uint64_t n = next_file_++;
    auto nw = std::make_unique<Wal>(path(n, "log"), opt_.sync_writes);
    if (opt_.sync_writes) fsync_dir(dir_);
    imm_ = mem_;
    imm_log_ = log_number_;
    mem_ = std::make_shared<MemTable>();
    wal_ = std::move(nw);
    log_number_ = n;
    bg_cv_.notify_one();
}

void DB::make_room() {
    std::unique_lock<std::mutex> lk(mu_);
    while (true) {
        if (!bg_error_.empty()) fail("background error: " + bg_error_);
        if (mem_->usage() < opt_.write_buffer_size) {
            if (version_->levels[0].size() >= opt_.l0_stall_trigger) {  // too many L0 files: back-pressure
                bg_cv_.notify_one();
                fg_cv_.wait_for(lk, std::chrono::milliseconds(50));
                continue;
            }
            return;
        }
        if (imm_) { fg_cv_.wait_for(lk, std::chrono::milliseconds(50)); continue; }
        rotate_locked();
    }
}

void DB::flush() {
    {
        std::lock_guard<std::mutex> wl(write_mu_);
        std::unique_lock<std::mutex> lk(mu_);
        while (imm_ && bg_error_.empty()) fg_cv_.wait_for(lk, std::chrono::milliseconds(50));
        if (!mem_->empty()) rotate_locked();
    }
    std::unique_lock<std::mutex> lk(mu_);
    while (imm_ && bg_error_.empty()) fg_cv_.wait_for(lk, std::chrono::milliseconds(50));
    if (!bg_error_.empty()) fail("background error: " + bg_error_);
}

void DB::wait_idle() {
    std::unique_lock<std::mutex> lk(mu_);
    while (bg_error_.empty() && (imm_ || bg_running_ || needs_compaction(*version_)))
        fg_cv_.wait_for(lk, std::chrono::milliseconds(50));
    if (!bg_error_.empty()) fail("background error: " + bg_error_);
}

// ------------------------------------------------------------------ read path
std::optional<std::string> DB::get(Bytes key) {
    std::shared_ptr<MemTable> mem, imm;
    std::shared_ptr<const Version> v;
    {
        std::lock_guard<std::mutex> l(mu_);
        mem = mem_; imm = imm_; v = version_;
    }
    stats_.gets++;
    std::string val; bool del = false;
    auto result = [&]() -> std::optional<std::string> { if (del) return std::nullopt; return val; };
    if (mem->get(key, UINT64_MAX, &val, &del)) return result();
    if (imm && imm->get(key, UINT64_MAX, &val, &del)) return result();
    for (auto& t : v->levels[0]) {  // newest first
        if (key < Bytes(t->smallest()) || key > Bytes(t->largest())) continue;
        if (t->get(key, &val, &del)) return result();
    }
    for (int l = 1; l < kNumLevels; l++) {
        auto& files = v->levels[l];
        size_t lo = 0, hi = files.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (Bytes(files[mid]->largest()) < key) lo = mid + 1; else hi = mid;
        }
        if (lo < files.size() && Bytes(files[lo]->smallest()) <= key && files[lo]->get(key, &val, &del)) return result();
    }
    return std::nullopt;
}

void DB::scan(Bytes start, Bytes end, const std::function<bool(Bytes, Bytes)>& fn) {
    std::shared_ptr<MemTable> mem, imm;
    std::shared_ptr<const Version> v;
    uint64_t snap;
    {
        std::lock_guard<std::mutex> l(mu_);
        mem = mem_; imm = imm_; v = version_;
        snap = seq_.load();
    }
    std::vector<std::unique_ptr<Iter>> ch;  // newest -> oldest
    ch.push_back(std::make_unique<MemIter>(mem, snap));
    if (imm) ch.push_back(std::make_unique<MemIter>(imm, UINT64_MAX));
    for (int l = 0; l < kNumLevels; l++)
        for (auto& t : v->levels[l]) {
            if (t->largest() < start || (!end.empty() && Bytes(t->smallest()) >= end)) continue;
            ch.push_back(std::make_unique<TableIter>(t));
        }
    MergeIter it(std::move(ch));
    for (start.empty() ? it.seek_first() : it.seek(start); it.valid(); it.next()) {
        if (!end.empty() && it.key() >= end) break;
        if (it.deleted()) continue;
        if (!fn(it.key(), it.value())) break;
    }
}

// ------------------------------------------------------------------ background work
void DB::bg_loop() {
    std::unique_lock<std::mutex> lk(mu_);
    while (!shutting_down_) {
        if (!bg_error_.empty()) { fg_cv_.notify_all(); bg_cv_.wait(lk); continue; }
        try {
            if (imm_) {
                auto imm = imm_;
                bg_running_ = true;
                lk.unlock();
                flush_imm(imm);
                lk.lock();
                imm_.reset();
                bg_running_ = false;
                fg_cv_.notify_all();
                continue;
            }
            if (needs_compaction(*version_)) {
                Compaction c = pick_compaction(*version_);
                bg_running_ = true;
                lk.unlock();
                do_compaction(c);
                lk.lock();
                bg_running_ = false;
                fg_cv_.notify_all();
                continue;
            }
        } catch (const std::exception& e) {
            if (!lk.owns_lock()) lk.lock();
            bg_error_ = e.what();
            bg_running_ = false;
            fg_cv_.notify_all();
            continue;
        }
        fg_cv_.notify_all();
        bg_cv_.wait(lk);
    }
}

void DB::flush_imm(const std::shared_ptr<MemTable>& imm) {
    std::shared_ptr<Table> t;
    if (!imm->empty()) t = build_table(imm);
    auto nv = std::make_shared<Version>(*version_);
    if (t) nv->levels[0].insert(nv->levels[0].begin(), t);
    uint64_t newlog, oldlog;
    {   // writers cannot rotate while imm_ is set, so log_number_ is stable here
        std::lock_guard<std::mutex> l(mu_);
        newlog = log_number_; oldlog = imm_log_;
    }
    write_manifest(*nv, newlog);   // commit point: the table now owns the data of the old WAL
    manifest_log_ = newlog;
    { std::lock_guard<std::mutex> l(mu_); version_ = nv; }
    ::unlink(path(oldlog, "log").c_str());
}

bool DB::needs_compaction(const Version& v) const {
    if (v.levels[0].size() >= opt_.l0_compaction_trigger) return true;
    for (int l = 1; l < kNumLevels - 1; l++)
        if (total_bytes(v.levels[l]) > max_bytes_for_level(l)) return true;
    return false;
}

DB::Compaction DB::pick_compaction(const Version& v) {
    Compaction c;
    if (v.levels[0].size() >= opt_.l0_compaction_trigger) {
        c.level = 0;
        c.in0 = v.levels[0];
        std::string lo = c.in0[0]->smallest(), hi = c.in0[0]->largest();
        for (auto& t : c.in0) { lo = std::min(lo, t->smallest()); hi = std::max(hi, t->largest()); }
        c.in1 = overlapping(v.levels[1], lo, hi);
        return c;
    }
    int best = -1; double best_score = 1.0;
    for (int l = 1; l < kNumLevels - 1; l++) {
        double s = double(total_bytes(v.levels[l])) / double(max_bytes_for_level(l));
        if (s > best_score) { best_score = s; best = l; }
    }
    c.level = best;
    const TableVec& files = v.levels[best];
    std::shared_ptr<Table> pick = files.front();
    for (auto& f : files) if (f->smallest() > compact_ptr_[best]) { pick = f; break; }
    compact_ptr_[best] = pick->largest();
    c.in0 = {pick};
    c.in1 = overlapping(v.levels[best + 1], pick->smallest(), pick->largest());
    return c;
}

void DB::do_compaction(const Compaction& c) {
    std::shared_ptr<const Version> v = version_;  // bg thread is the only writer of version_
    int out = c.level + 1;
    auto nv = std::make_shared<Version>(*v);

    if (c.level > 0 && c.in1.empty()) {  // trivial move: just re-label the file, no I/O
        erase_tables(nv->levels[c.level], c.in0);
        nv->levels[out].insert(nv->levels[out].end(), c.in0.begin(), c.in0.end());
        sort_level(nv->levels[out]);
        write_manifest(*nv, manifest_log_);
        std::lock_guard<std::mutex> l(mu_);
        version_ = nv;
        return;
    }

    std::vector<std::unique_ptr<Iter>> ch;  // newer level first
    for (auto& t : c.in0) ch.push_back(std::make_unique<TableIter>(t));
    for (auto& t : c.in1) ch.push_back(std::make_unique<TableIter>(t));
    MergeIter mi(std::move(ch));

    auto is_bottom = [&](Bytes key) {  // no deeper level can hold an older version of this key
        for (int l = out + 1; l < kNumLevels; l++)
            for (auto& f : v->levels[l])
                if (key >= Bytes(f->smallest()) && key <= Bytes(f->largest())) return false;
        return true;
    };

    TableVec outputs;
    std::unique_ptr<TableBuilder> b;
    uint64_t num = 0;
    auto finish_output = [&] {
        stats_.compact_write_bytes += b->finish();
        b.reset();
        outputs.push_back(Table::open(path(num, "sst"), num, &stats_));
    };
    for (mi.seek_first(); mi.valid(); mi.next()) {
        if (shutting_down_.load()) {  // abort: outputs are unreferenced and get cleaned up on next open
            if (b) { b.reset(); ::unlink(path(num, "sst").c_str()); }
            for (auto& t : outputs) t->mark_obsolete();
            return;
        }
        if (mi.deleted() && is_bottom(mi.key())) continue;  // tombstone no longer needed
        if (!b) { num = next_file_++; b = std::make_unique<TableBuilder>(path(num, "sst"), opt_.block_size, opt_.bloom_bits); }
        b->add(mi.key(), mi.value(), mi.deleted());
        if (b->estimated_size() >= opt_.target_file_size) finish_output();
    }
    if (b) finish_output();

    erase_tables(nv->levels[c.level], c.in0);
    erase_tables(nv->levels[out], c.in1);
    nv->levels[out].insert(nv->levels[out].end(), outputs.begin(), outputs.end());
    sort_level(nv->levels[out]);
    write_manifest(*nv, manifest_log_);   // commit point
    { std::lock_guard<std::mutex> l(mu_); version_ = nv; }
    for (auto& t : c.in0) t->mark_obsolete();   // file is unlinked when the last reader lets go
    for (auto& t : c.in1) t->mark_obsolete();
}

// ------------------------------------------------------------------ introspection
void DB::check_invariants() {
    std::shared_ptr<const Version> v;
    { std::lock_guard<std::mutex> l(mu_); v = version_; }
    for (int l = 0; l < kNumLevels; l++) {
        for (auto& t : v->levels[l])
            if (t->smallest() > t->largest()) fail("table with inverted range");
        if (l == 0) continue;
        for (size_t i = 1; i < v->levels[l].size(); i++)
            if (!(v->levels[l][i - 1]->largest() < v->levels[l][i]->smallest()))
                fail("overlapping or unsorted files in level " + std::to_string(l));
    }
}

std::string DB::describe_levels() {
    std::shared_ptr<const Version> v;
    { std::lock_guard<std::mutex> l(mu_); v = version_; }
    std::ostringstream o;
    for (int l = 0; l < kNumLevels; l++)
        if (!v->levels[l].empty())
            o << "  L" << l << ": " << v->levels[l].size() << " files, " << total_bytes(v->levels[l]) / 1024 << " KB\n";
    return o.str();
}

uint64_t DB::disk_bytes() {
    std::shared_ptr<const Version> v;
    { std::lock_guard<std::mutex> l(mu_); v = version_; }
    uint64_t s = 0;
    for (auto& lv : v->levels) s += total_bytes(lv);
    return s;
}
}  // namespace lsm
