// Crash-consistency test. Repeatedly: fork a child that writes as fast as it can, SIGKILL it at a random
// moment (including during WAL appends, flushes, compactions and recovery), reopen, and verify that every
// operation the child acknowledged is present. Runs with tiny buffers so flush/compaction are constantly active.
#include <sys/mman.h>
#include <sys/wait.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <thread>

#include "../src/db.h"

namespace fs = std::filesystem;
using namespace lsm;

static std::string key_of(int round, uint64_t j) { char b[48]; std::snprintf(b, sizeof b, "r%03d:%010llu", round, (unsigned long long)j); return b; }
static std::string val_of(int round, uint64_t j) {
    uint64_t h = hash64(key_of(round, j));
    return std::to_string(j) + std::string(10 + h % 150, char('a' + h % 26));
}
// Op j: every 5th op deletes key j-1, otherwise puts key j.
static bool is_del(uint64_t j) { return j % 5 == 4; }

static Options crash_opts() {
    Options o;
    o.write_buffer_size = 16 << 10; o.block_size = 512; o.l0_compaction_trigger = 2; o.l0_stall_trigger = 6;
    o.level1_max_bytes = 32 << 10; o.target_file_size = 8 << 10;
    return o;
}

static void child_main(const std::string& dir, int round, volatile uint64_t* acked) {
    try {
        auto db = DB::open(dir, crash_opts());
        for (uint64_t j = 0;; j++) {
            if (is_del(j)) db->del(key_of(round, j - 1)); else db->put(key_of(round, j), val_of(round, j));
            __atomic_store_n(acked, j + 1, __ATOMIC_RELEASE);  // acknowledged: the call returned
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "child error: %s\n", e.what());
        _exit(3);
    }
}

static void verify_round(DB& db, int round, uint64_t A, uint64_t* checked) {
    // Ops [0, A) were acknowledged. Op A may or may not have been applied (it was in flight at kill time),
    // and it touches key A (put) or key A-1 (delete), so those two keys are ambiguous.
    for (uint64_t j = 0; j < A; j++) {
        if (j + 1 == A) continue;
        bool present = !is_del(j) && !(j + 1 < A && is_del(j + 1));
        auto v = db.get(key_of(round, j));
        if (present) {
            if (!v || *v != val_of(round, j)) { std::fprintf(stderr, "LOST/CORRUPT key %s (acked=%llu)\n", key_of(round, j).c_str(), (unsigned long long)A); std::exit(1); }
        } else if (v) { std::fprintf(stderr, "RESURRECTED key %s (acked=%llu)\n", key_of(round, j).c_str(), (unsigned long long)A); std::exit(1); }
        ++*checked;
    }
    char pfx[16]; std::snprintf(pfx, sizeof pfx, "r%03d:", round);
    db.scan(pfx, "", [&](Bytes k, Bytes) {   // no phantom writes beyond the in-flight op
        if (k.substr(0, 5) != pfx) return false;
        if (std::strtoull(std::string(k.substr(5)).c_str(), nullptr, 10) > A) { std::fprintf(stderr, "PHANTOM key %.*s\n", int(k.size()), k.data()); std::exit(1); }
        return true;
    });
}

int main(int argc, char** argv) {
    int rounds = argc > 1 ? std::atoi(argv[1]) : 25;
    char t[] = "/tmp/lsmdb_crash_XXXXXX";
    std::string dir = mkdtemp(t);
    auto* acked = static_cast<volatile uint64_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    std::mt19937_64 rng(1234);
    std::vector<uint64_t> A;
    uint64_t total_acked = 0, checked = 0;

    for (int r = 0; r < rounds; r++) {
        {   // recover (after the previous kill) and verify every earlier round
            auto db = DB::open(dir, crash_opts());
            for (int s = 0; s < r; s++) verify_round(*db, s, A[s], &checked);
            if (r % 5 == 4) { db->wait_idle(); db->check_invariants(); }
        }
        *acked = 0;
        pid_t pid = fork();
        if (pid == 0) { child_main(dir, r, acked); _exit(0); }
        std::this_thread::sleep_for(std::chrono::milliseconds(5 + rng() % 400));
        kill(pid, SIGKILL);
        int status = 0; waitpid(pid, &status, 0);
        if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) { std::fprintf(stderr, "child died on its own (status %d)\n", status); return 1; }
        A.push_back(__atomic_load_n(acked, __ATOMIC_ACQUIRE));
        total_acked += A.back();
        std::printf("round %2d: killed after %llu acknowledged ops\n", r, (unsigned long long)A.back());
    }
    {
        auto db = DB::open(dir, crash_opts());
        for (int s = 0; s < rounds; s++) verify_round(*db, s, A[s], &checked);
        db->wait_idle(); db->check_invariants();
        std::printf("final levels:\n%s", db->describe_levels().c_str());
    }
    std::printf("\nCRASH TEST PASSED: %d SIGKILLs, %llu acknowledged ops, %llu key checks, 0 lost / 0 resurrected / 0 phantom\n",
                rounds, (unsigned long long)total_acked, (unsigned long long)checked);
    fs::remove_all(dir);
}
