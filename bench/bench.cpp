// Micro-benchmark. Usage: bench [--num N] [--value_size B] [--bloom_bits K] [--sync 0|1] [--dir PATH]
// Reports throughput, latency percentiles and amplification. Run on an idle machine and state your hardware.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>

#include "../src/db.h"

namespace fs = std::filesystem;
using namespace lsm;
using Clock = std::chrono::steady_clock;

static std::string kfmt(uint64_t i) { char b[32]; std::snprintf(b, sizeof b, "user%012llu", (unsigned long long)i); return b; }
static double now() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

struct Lat {
    std::vector<double> us;
    void add(double s) { us.push_back(s * 1e6); }
    void report(const char* name, double total_s, size_t ops) {
        std::sort(us.begin(), us.end());
        auto p = [&](double q) { return us.empty() ? 0.0 : us[size_t(q * (us.size() - 1))]; };
        std::printf("%-22s %10.0f ops/s   p50 %7.1f us   p99 %8.1f us   p99.9 %9.1f us\n", name, ops / total_s, p(0.5), p(0.99), p(0.999));
        us.clear();
    }
};

int main(int argc, char** argv) {
    uint64_t num = 500000; size_t vsize = 100; int bloom = 10; bool sync = false;
    std::string dir = "/tmp/lsmdb_bench";
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        if (a == "--num") num = std::strtoull(argv[i + 1], nullptr, 10);
        else if (a == "--value_size") vsize = std::strtoul(argv[i + 1], nullptr, 10);
        else if (a == "--bloom_bits") bloom = std::atoi(argv[i + 1]);
        else if (a == "--sync") sync = std::atoi(argv[i + 1]) != 0;
        else if (a == "--dir") dir = argv[i + 1];
    }
    fs::remove_all(dir);
    Options o; o.bloom_bits = bloom; o.sync_writes = sync;
    auto db = DB::open(dir, o);
    std::string value(vsize, 'v');
    std::mt19937_64 rng(2024);
    Lat lat;
    std::printf("num=%llu key=16B value=%zuB bloom_bits=%d sync=%d\n", (unsigned long long)num, vsize, bloom, int(sync));

    auto run = [&](const char* name, uint64_t n, auto&& op) {
        double t0 = now();
        for (uint64_t i = 0; i < n; i++) { double s = now(); op(i); lat.add(now() - s); }
        lat.report(name, now() - t0, n);
    };

    run("fillseq", num, [&](uint64_t i) { db->put(kfmt(i), value); });
    db->wait_idle();
    db.reset(); fs::remove_all(dir); db = DB::open(dir, o);  // fresh DB for the random-order fill

    std::vector<uint64_t> perm(num);
    for (uint64_t i = 0; i < num; i++) perm[i] = i;
    std::shuffle(perm.begin(), perm.end(), rng);
    double t0 = now();
    run("fillrandom", num, [&](uint64_t i) { db->put(kfmt(perm[i]), value); });
    db->wait_idle();
    double fill_total = now() - t0;

    const uint64_t reads = std::min<uint64_t>(num, 200000);
    run("readrandom (hits)", reads, [&](uint64_t) { auto v = db->get(kfmt(rng() % num)); if (!v) { std::puts("MISSING KEY!"); std::abort(); } });
    run("readmissing (in-range)", reads, [&](uint64_t) { auto v = db->get(kfmt(rng() % num) + "m"); if (v) std::abort(); });  // sorts between real keys, so only the Bloom filter can skip the block read

    {
        double s = now(); uint64_t n = 0;
        db->scan("", "", [&](Bytes, Bytes) { ++n; return true; });
        double e = now() - s;
        std::printf("%-22s %10.0f keys/s (%llu keys in %.2fs)\n", "full scan", n / e, (unsigned long long)n, e);
    }

    auto& st = db->stats();
    double user = double(st.user_bytes.load());
    double disk = double(st.wal_bytes + st.flush_bytes + st.compact_write_bytes);
    std::printf("\nfill phase wall time (incl. compaction drain): %.2fs\n", fill_total);
    std::printf("write amplification (WAL+flush+compaction / user bytes): %.2fx  [flush %.2fx, compaction %.2fx, WAL %.2fx]\n",
                disk / user, st.flush_bytes / user, st.compact_write_bytes / user, st.wal_bytes / user);
    std::printf("space amplification (SSTable bytes / user bytes): %.2fx\n", double(db->disk_bytes()) / user);
    std::printf("bloom filter: %llu checks, %llu skipped a block read (%.1f%%)\n",
                (unsigned long long)st.bloom_checks.load(), (unsigned long long)st.bloom_negatives.load(),
                st.bloom_checks ? 100.0 * st.bloom_negatives / st.bloom_checks : 0.0);
    std::printf("levels:\n%s", db->describe_levels().c_str());
    db.reset(); fs::remove_all(dir);
}
