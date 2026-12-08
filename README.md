# lsmdb: an LSM-tree key-value store in C++17, built to be verified

[![CI](https://github.com/YOUR_USERNAME/lsmdb/actions/workflows/ci.yml/badge.svg)](https://github.com/YOUR_USERNAME/lsmdb/actions)

An embedded, persistent, ordered key-value store (LevelDB-style) with a WAL, skip-list memtable, SSTables with
Bloom filters and checksums, background flush, and leveled compaction. About 1154 lines of engine code, no dependencies.

The goal was not "yet another toy LSM". Every durability claim here is backed by a test that tries to break it.

## Quick start
```cpp
#include "src/db.h"
auto db = lsm::DB::open("/tmp/mydb");
db->put("user:1", "alice");
auto v = db->get("user:1");                       // std::optional<std::string>
db->scan("user:", "user;", [](lsm::Bytes k, lsm::Bytes v) { return true; });
db->del("user:1");
```
Compile with `g++ -std=c++17 -pthread your.cpp src/db.cpp`.

## Features
- `put / get / del / scan(range)` with tombstones and snapshot-consistent scans
- **WAL** with per-record CRC32; recovery stops at the first torn or corrupt record
- **Skip-list memtable**: single writer, lock-free readers (acquire/release atomics)
- **SSTables**: 4 KB blocks, sparse block index, Bloom filter (10 bits/key), CRC32 on every block, checksummed footer
- **Leveled compaction** (L0 overlapping, L1+ sorted non-overlapping), round-robin file picking, trivial-move
  optimisation, tombstone dropping at the bottom level, L0 write-stall back-pressure
- **Atomic manifest** (write tmp, fsync, rename, fsync dir) so a crash leaves either the old or the new version
- Orphan-file cleanup on open, `flock` to prevent two processes opening one directory
- Stats for write / space amplification and Bloom effectiveness

## Build and run
```
make            # builds into ./build (use BUILD=/tmp/x if your filesystem is mounted noexec)
make check      # unit tests + 25-round SIGKILL crash test
make asan       # AddressSanitizer + UBSan builds    (build/test_asan, build/crash_asan)
make tsan       # ThreadSanitizer build              (build/test_tsan)
build/bench --num 1000000 --value_size 100 --bloom_bits 10
```

## How correctness is tested
| Test | What it proves |
|---|---|
| Model test | 150k random put/delete/get ops vs `std::map` under tiny buffers (constant flush and multi-level compaction), with full-scan comparison and close/reopen in the middle |
| `kill -9` crash test | A child writes at full speed and is SIGKILLed at random moments (mid-WAL, mid-flush, mid-compaction, mid-recovery). After each kill every acknowledged op must be present, deleted keys must stay deleted, and no phantom keys may exist |
| WAL fault injection | 60 trials of random truncation (torn write) and single-bit flips; recovery must yield a clean prefix of history |
| SSTable corruption | Flipped bytes must be reported by checksums, never returned as data |
| Concurrency stress | 1 writer + 4 readers + background compaction; anything acknowledged must be readable |
| Sanitizers | Whole suite passes under ASan+UBSan and TSan |

Result of the last run (sandbox): 30 SIGKILLs, 191,679 acknowledged ops, 3.3M key checks, 0 lost / 0 resurrected /
0 phantom; unit tests pass under ASan, UBSan and TSan with no reports.

A bug the tests caught in the test harness itself: TSan flagged a non-atomic check counter shared by reader threads.
No race was reported inside the engine.

## Design decisions (and why)
- **Durability ordering.** A flush writes and fsyncs the SSTable, then commits the manifest, then deletes the old
  WAL. A compaction fsyncs outputs, commits the manifest, then unlinks inputs. A crash at any point leaves either
  the old or the new state, plus orphan files that are removed on open.
- **Manifest as a whole-file atomic rename**, not an append-only edit log. It is simpler to prove correct;
  the cost is rewriting it on every version change (fine at this scale, see roadmap).
- **Insert-only skip list with (key asc, seq desc) ordering.** Overwrites are new nodes, so readers never see a
  node mutate; a snapshot is just a sequence number.
- **Copy-on-write `Version` + `shared_ptr<Table>`.** Readers and scans pin a version; compaction can delete files
  immediately, and the OS file is only unlinked when the last reader drops its reference.
- **Single background thread** for flush and compaction. It makes the version-edit protocol simple to reason about.

## Measured results
Sandbox: **1 vCPU** Intel Xeon @ 2.1 GHz, shared VM, page-cached data. 500k keys, 16 B key, 100 B value, `sync=0`.
Treat these as indicative, not as a claim of competitiveness.

| Workload | Result |
|---|---|
| fillseq | ~321k ops/s (p99 3.8 us) |
| fillrandom | ~189k ops/s (p99 7.1 us) |
| readrandom, hits | ~37-43k ops/s with Bloom, ~18-20k without |
| read of keys that do not exist (in-range) | **443k ops/s with Bloom vs 17k without (~26x)** |
| full scan | ~1.2M keys/s |
| write amplification | ~5.0x total (WAL 1.1, flush 1.0, compaction 2.8) |
| space amplification | ~1.02x |

Not measured: comparison with LevelDB/RocksDB (not installed in the sandbox). Run their `db_bench` with the same
parameters on your own machine and add a column. Do not quote a number you did not run.

## Known limitations (be upfront about these in interviews)
- Process-crash safety (`kill -9`) is tested. **Power-loss safety is designed (`sync_writes`, fsync ordering)
  but not tested**, since killing a process does not drop the OS page cache. A dm-flakey / QEMU power-cut
  harness is the next step.
- No block cache (relies on the OS page cache), no compression, no group commit, one background thread.
- Merge iterator is a linear scan over children (fine for ~10 inputs, a heap would be better at scale).
- Manifest is rewritten in full; little-endian hosts only; no user-visible snapshots or batches yet.

## Roadmap: pick ONE twist and do it deeply
1. **Time-series mode (gives the project a "real problem" story):** key = (series, timestamp), time-window
   compaction, TTL expiry dropped during compaction, range queries by time. Benchmark vs generic leveled.
2. **WiscKey-style key/value separation:** store large values in an append-only value log; measure write
   amplification drop for 1 KB+ values and the range-scan cost.
3. **Tiered vs leveled compaction switch** with measured write/read/space amplification trade-offs.
4. **Power-loss testing** with a fault-injecting block layer.
5. Block cache, write batches + group commit, user snapshots, heap-based merge.

## Resume bullet (fill with numbers you measured yourself)
> Built an LSM-tree key-value store in C++17 (WAL, lock-free skip-list memtable, checksummed SSTables with Bloom
> filters, leveled compaction, atomic manifest). Verified with SIGKILL crash-injection (N kills, 0 acknowledged
> writes lost), WAL torn-write/bit-flip fuzzing, a model-based test and ASan/UBSan/TSan. Bloom filters cut
> missing-key lookup cost ~26x; sustained X ops/s at Y x write amplification on <your hardware>.
