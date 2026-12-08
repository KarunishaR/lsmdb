// Unit, model-based, fault-injection and concurrency tests.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <random>
#include <thread>

#include "../src/db.h"

namespace fs = std::filesystem;
using namespace lsm;

static std::atomic<int> g_checks{0};
#define CHECK(c) do { ++g_checks; if (!(c)) { std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

static std::string tmpdir() {
    char t[] = "/tmp/lsmdb_test_XXXXXX";
    CHECK(mkdtemp(t));
    return t;
}
static Options tiny() {  // tiny buffers: forces constant flushing and multi-level compaction
    Options o;
    o.write_buffer_size = 16 << 10; o.block_size = 512; o.l0_compaction_trigger = 2;
    o.l0_stall_trigger = 8; o.level1_max_bytes = 32 << 10; o.target_file_size = 8 << 10;
    return o;
}
static std::string kfmt(int i) { char b[32]; std::snprintf(b, sizeof b, "k%06d", i); return b; }

static void test_basic() {
    auto dir = tmpdir();
    auto db = DB::open(dir);
    CHECK(!db->get("a"));
    db->put("a", "1"); db->put("b", "2"); db->put("a", "3");
    CHECK(*db->get("a") == "3" && *db->get("b") == "2");
    db->del("a");
    CHECK(!db->get("a"));
    db->put("a", "4");
    CHECK(*db->get("a") == "4");
    db->put("empty", "");
    CHECK(db->get("empty") && db->get("empty")->empty());
    std::vector<std::string> keys;
    db->scan("", "", [&](Bytes k, Bytes) { keys.emplace_back(k); return true; });
    CHECK((keys == std::vector<std::string>{"a", "b", "empty"}));
    keys.clear();
    db->scan("b", "c", [&](Bytes k, Bytes) { keys.emplace_back(k); return true; });
    CHECK((keys == std::vector<std::string>{"b"}));
    db.reset();
    fs::remove_all(dir);
    std::puts("PASS basic put/get/delete/scan");
}

static void test_persistence() {
    auto dir = tmpdir();
    {
        auto db = DB::open(dir);
        for (int i = 0; i < 1000; i++) db->put(kfmt(i), "v" + std::to_string(i));
        db->del(kfmt(10));
    }  // closed without flush: data lives only in the WAL
    {
        auto db = DB::open(dir);
        CHECK(!db->get(kfmt(10)));
        for (int i = 0; i < 1000; i++) if (i != 10) CHECK(*db->get(kfmt(i)) == "v" + std::to_string(i));
        db->flush();
    }
    {
        auto db = DB::open(dir);  // now served from an SSTable
        for (int i = 0; i < 1000; i++) if (i != 10) CHECK(*db->get(kfmt(i)) == "v" + std::to_string(i));
        CHECK(!db->get(kfmt(10)));
    }
    fs::remove_all(dir);
    std::puts("PASS persistence (WAL replay + SSTable reopen)");
}

static void test_lock() {
    auto dir = tmpdir();
    auto db = DB::open(dir);
    bool threw = false;
    try { auto db2 = DB::open(dir); } catch (const std::exception&) { threw = true; }
    CHECK(threw);
    db.reset();
    fs::remove_all(dir);
    std::puts("PASS directory lock");
}

static void verify_against_model(DB& db, const std::map<std::string, std::string>& model) {
    auto it = model.begin();
    db.scan("", "", [&](Bytes k, Bytes v) {
        CHECK(it != model.end());
        CHECK(Bytes(it->first) == k && Bytes(it->second) == v);
        ++it;
        return true;
    });
    CHECK(it == model.end());
}

static void test_model() {  // random ops vs std::map, with reopen and constant compaction
    auto dir = tmpdir();
    std::mt19937_64 rng(42);
    std::map<std::string, std::string> model;
    auto db = DB::open(dir, tiny());
    const int N = 150000, KEYS = 4000;
    for (int i = 0; i < N; i++) {
        std::string k = kfmt(int(rng() % KEYS));
        int op = int(rng() % 10);
        if (op < 6) { std::string v(rng() % 100, char('a' + rng() % 26)); v += std::to_string(i); db->put(k, v); model[k] = v; }
        else if (op < 8) { db->del(k); model.erase(k); }
        else { auto r = db->get(k); auto m = model.find(k); CHECK(r.has_value() == (m != model.end())); if (r) CHECK(*r == m->second); }
        if (i % 25000 == 24999) {
            db->wait_idle(); db->check_invariants();
            verify_against_model(*db, model);
            if (i % 50000 == 49999) { db.reset(); db = DB::open(dir, tiny()); verify_against_model(*db, model); }
        }
    }
    db->wait_idle(); db->check_invariants();
    verify_against_model(*db, model);
    std::printf("PASS model test: %d ops, levels:\n%s", N, db->describe_levels().c_str());
    db.reset();
    fs::remove_all(dir);
}

static std::vector<std::string> recovered_keys(const std::string& dir) {
    auto db = DB::open(dir);
    std::vector<std::string> ks;
    db->scan("", "", [&](Bytes k, Bytes) { ks.emplace_back(k); return true; });
    return ks;
}
static fs::path find_ext(const std::string& dir, const std::string& ext) {
    for (auto& e : fs::directory_iterator(dir)) if (e.path().extension() == ext) return e.path();
    return {};
}

static void test_wal_faults() {  // torn tails and bit flips must yield a clean prefix of the history
    auto dir = tmpdir();
    const int N = 2000;
    { auto db = DB::open(dir); for (int i = 0; i < N; i++) db->put(kfmt(i), std::string(30, 'x') + std::to_string(i)); }
    std::mt19937_64 rng(7);
    int trials = 0;
    for (int t = 0; t < 60; t++) {
        std::string d2 = tmpdir() + "/copy";
        fs::copy(dir, d2, fs::copy_options::recursive);
        fs::path log;
        size_t best = 0;
        for (auto& e : fs::directory_iterator(d2))
            if (e.path().extension() == ".log" && fs::file_size(e.path()) > best) { best = fs::file_size(e.path()); log = e.path(); }
        CHECK(best > 0);
        if (t % 2 == 0) fs::resize_file(log, rng() % (best + 1));                       // torn write
        else {                                                                          // bit rot
            std::fstream f(log, std::ios::in | std::ios::out | std::ios::binary);
            size_t off = rng() % best; f.seekg(off); char c; f.get(c); c ^= char(1 << (rng() % 8));
            f.seekp(off); f.put(c);
        }
        auto ks = recovered_keys(d2);
        CHECK(ks.size() <= size_t(N));
        for (size_t i = 0; i < ks.size(); i++) CHECK(ks[i] == kfmt(int(i)));  // contiguous prefix, no holes or garbage
        trials++;
        fs::remove_all(fs::path(d2).parent_path());
    }
    fs::remove_all(dir);
    std::printf("PASS WAL fault injection: %d torn-write/bit-flip trials, recovery always a clean prefix\n", trials);
}

static void test_sst_corruption() {
    auto dir = tmpdir();
    { auto db = DB::open(dir); for (int i = 0; i < 5000; i++) db->put(kfmt(i), std::string(40, 'y')); db->flush(); }
    for (double frac : {0.0, 0.5}) {
        std::string d2 = tmpdir() + "/copy";
        fs::copy(dir, d2, fs::copy_options::recursive);
        auto sst = find_ext(d2, ".sst");
        CHECK(!sst.empty());
        { std::fstream f(sst, std::ios::in | std::ios::out | std::ios::binary);
          size_t off = size_t(fs::file_size(sst) * frac) + 100; f.seekg(off); char c; f.get(c); c ^= 0x40; f.seekp(off); f.put(c); }
        bool detected = false;
        try { auto db = DB::open(d2); db->scan("", "", [](Bytes, Bytes) { return true; }); }
        catch (const std::runtime_error&) { detected = true; }
        CHECK(detected);  // corruption must be reported, never silently returned
        fs::remove_all(fs::path(d2).parent_path());
    }
    fs::remove_all(dir);
    std::puts("PASS SSTable corruption is detected by checksums");
}

static void test_bloom() {
    std::vector<uint64_t> hs;
    for (int i = 0; i < 10000; i++) hs.push_back(hash64("in" + std::to_string(i)));
    std::string f = Bloom::build(hs, 10);
    for (auto h : hs) CHECK(Bloom::may_contain(f, h));  // no false negatives
    int fp = 0;
    for (int i = 0; i < 100000; i++) fp += Bloom::may_contain(f, hash64("out" + std::to_string(i)));
    double rate = fp / 100000.0;
    CHECK(rate < 0.03);
    std::printf("PASS bloom filter: 0 false negatives, false-positive rate %.2f%% at 10 bits/key\n", rate * 100);
}

static void test_concurrency() {  // run under TSan: 1 writer + 4 readers + background flush/compaction
    auto dir = tmpdir();
    auto db = DB::open(dir, tiny());
    std::atomic<int> written{0};
    std::atomic<bool> stop{false};
    const int N = 60000;
    std::vector<std::thread> readers;
    for (int r = 0; r < 4; r++)
        readers.emplace_back([&, r] {
            std::mt19937_64 rng(r);
            while (!stop) {
                int w = written.load();
                if (w == 0) continue;
                int i = int(rng() % w);
                auto v = db->get(kfmt(i));
                CHECK(v && *v == "val" + std::to_string(i));  // anything acknowledged must be visible
                if (rng() % 200 == 0) { int c = 0; db->scan(kfmt(i), "", [&](Bytes, Bytes) { return ++c < 50; }); }
            }
        });
    for (int i = 0; i < N; i++) { db->put(kfmt(i), "val" + std::to_string(i)); written = i + 1; }
    stop = true;
    for (auto& t : readers) t.join();
    db->wait_idle(); db->check_invariants();
    db.reset();
    fs::remove_all(dir);
    std::puts("PASS concurrent readers + writer + background compaction");
}

int main() {
    test_bloom();
    test_basic();
    test_lock();
    test_persistence();
    test_model();
    test_wal_faults();
    test_sst_corruption();
    test_concurrency();
    std::printf("\nALL TESTS PASSED (%d checks)\n", g_checks.load());
}
