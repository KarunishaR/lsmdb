// db.h - public interface of the LSM key-value store.
#pragma once
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "memtable.h"
#include "sstable.h"
#include "util.h"
#include "wal.h"

namespace lsm {
constexpr int kNumLevels = 7;

struct Options {
    size_t write_buffer_size = 4 << 20;     // memtable size before it is flushed
    size_t block_size = 4096;
    int bloom_bits = 10;                    // 0 disables Bloom filters
    bool sync_writes = false;               // fdatasync the WAL on every write (power-loss safe)
    size_t l0_compaction_trigger = 4;       // L0 file count that triggers L0->L1
    size_t l0_stall_trigger = 12;           // writers wait when L0 has this many files
    uint64_t level1_max_bytes = 10 << 20;   // size budget of L1; each level is `multiplier` x bigger
    double level_multiplier = 10;
    uint64_t target_file_size = 2 << 20;
};

// Immutable snapshot of the table layout. L0: newest first, may overlap. L1+: sorted, non-overlapping.
struct Version {
    std::vector<std::vector<std::shared_ptr<Table>>> levels;
    Version() { levels.resize(kNumLevels); }
};

class DB {
public:
    static std::unique_ptr<DB> open(const std::string& dir, const Options& opt = Options());
    ~DB();
    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;

    void put(Bytes key, Bytes value) { write(key, value, false); }
    void del(Bytes key) { write(key, Bytes(), true); }
    std::optional<std::string> get(Bytes key);
    // Calls fn(key, value) for keys in [start, end) in order (end empty = unbounded); fn returns false to stop.
    void scan(Bytes start, Bytes end, const std::function<bool(Bytes, Bytes)>& fn);

    void flush();      // force the memtable to an L0 table and wait for it
    void wait_idle();  // wait until no flush/compaction is pending (for tests and benchmarks)
    void check_invariants();  // throws if the level structure is inconsistent
    std::string describe_levels();
    uint64_t disk_bytes();
    Stats& stats() { return stats_; }

private:
    struct Compaction { int level; std::vector<std::shared_ptr<Table>> in0, in1; };

    DB(const std::string& dir, const Options& opt);
    void recover();
    void write(Bytes k, Bytes v, bool del);
    void make_room();
    void rotate_locked();
    void bg_loop();
    void flush_imm(const std::shared_ptr<MemTable>& imm);
    std::shared_ptr<Table> build_table(const std::shared_ptr<MemTable>& mem);
    bool needs_compaction(const Version& v) const;
    Compaction pick_compaction(const Version& v);
    void do_compaction(const Compaction& c);
    void write_manifest(const Version& v, uint64_t log_number);
    uint64_t max_bytes_for_level(int level) const;
    std::string path(uint64_t n, const char* ext) const;

    std::string dir_;
    Options opt_;
    Stats stats_;
    int lock_fd_ = -1;

    std::mutex write_mu_;  // serializes writers
    std::mutex mu_;        // guards mem_, imm_, version_, wal_, log numbers, flags
    std::condition_variable bg_cv_, fg_cv_;
    std::shared_ptr<MemTable> mem_, imm_;
    std::shared_ptr<const Version> version_;
    std::unique_ptr<Wal> wal_;
    uint64_t log_number_ = 0, imm_log_ = 0;
    uint64_t manifest_log_ = 0;  // logs numbered below this are covered by tables (bg thread only)
    std::atomic<uint64_t> next_file_{1}, seq_{0};
    std::vector<std::string> compact_ptr_;  // round-robin cursor per level (bg thread only)
    std::thread bg_;
    std::atomic<bool> shutting_down_{false};
    bool bg_running_ = false;
    std::string bg_error_;
};
}  // namespace lsm
