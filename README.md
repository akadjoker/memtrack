# memtrack

An allocation tracker for C and C++ programs on Linux that tells you **who holds memory and who keeps growing**: per call site and per subsystem, the live bytes, the growth between two moments, the total allocated and the peak.

LeakSanitizer and Valgrind find memory that nobody owns any more. The bugs that hurt long-running programs are usually different: memory that *is* owned and is never let go, like a history that is only trimmed at 200 000 entries, a cache with no eviction or a map keyed by objects that died long ago. memtrack finds those by comparing two snapshots and naming the line that grew.

It was written for a from-scratch web engine, where it found a change journal, two style caches and a wrapper cache that made an idle page grow by 11 MB in five minutes (+178 KB after the fixes).

## What a report looks like

```
memtrack report: mode full, allocations 43915 (+40004), frees 32914 (+30004), live 1382178 B in 11001 blocks (+1272520 B)
scopes by live-byte growth:
  scope                        live B     growth B     live n   growth n        total B       peak B
  events                      1382178     +1272520      11001     +10000       48158224      1424454
sites by live-byte growth (top 5):
 #1 growth +780688 B (+9996 blocks)  live 780688 B (9996 blocks)  total 780688 B (9996 blocks)  peak 780688 B  scope events
      std::__cxx11::basic_string<...>::basic_string at bits/basic_string.h:556
        inlined in std::vector<std::string>::push_back at bits/stl_vector.h:1288
        inlined in handleEvent at examples/grow.cpp:15
      main at examples/grow.cpp:26
```

(from `examples/grow.cpp`, a program that appends to a vector it never trims)

## Use it

```cmake
set(MEMTRACK ON)                                       # or configure with -DMEMTRACK=ON
add_subdirectory(third_party/memtrack)
target_link_libraries(mylib PUBLIC memtrack::scopes)   # MEMTRACK_SCOPE is live in mylib (a no-op when OFF)
memtrack_link(myexe)                                   # myexe carries the tracker (nothing happens when OFF)
```

```cpp
#include <memtrack/memtrack.hpp>

void layout()
{
    MEMTRACK_SCOPE("layout");          // allocations below are charged to "layout" (nestable, per thread)
    ...
}

int main()
{
    warmUp();
    memtrack::Snapshot a = memtrack::snap();
    for (int i = 0; i < 1000; ++i) reload();
    memtrack::Snapshot b = memtrack::snap();
    memtrack::report(a, b, stderr, 10);            // the 10 sites and scopes that grew most from a to b
    if (memtrack::liveBytes(nullptr) > budget) return 1;
}
```

With `MEMTRACK` OFF nothing is compiled or linked and `MEMTRACK_SCOPE` expands to nothing: zero cost.

## Modes

Chosen at run time with the environment (`MEMTRACK=...`) or `memtrack::setMode()`:

| Mode | What runs per allocation | Use |
|---|---|---|
| `off` | forwards to glibc | the tracked build, tracking paused |
| `count` | one per-thread counter increment | "zero allocations per frame" checks: `memtrack::threadAllocations()` around a frame |
| `sample` | a per-thread byte countdown; a stack is captured only for sampled blocks (Poisson sampling by bytes, mean 128 KiB, `MEMTRACK_SAMPLE=<bytes>`), totals scaled | real workloads, a few percent of overhead |
| `full` (default) | every block recorded with its call site (frame-pointer walk, `MEMTRACK_DEPTH=1..32`, default 16) and scope | tests: exact numbers |

Measured on a web-engine test doing about 2 million allocations a second: `count` and `sample` cost a few percent over the same build with tracking off, `full` 1.6x. Most of the difference against an untracked build is `-fno-omit-frame-pointer`.

## API

- `Snapshot snap()`: a copy of every counter (its storage is mmap'd, taking one allocates nothing).
- `report(a, b, FILE*, topN)` / `report(b, FILE*, topN)`: sites and scopes by live-byte growth, with live, growth, total and peak, and the symbolized stack (`dladdr` + `addr2line`, only at report time).
- `allocations()`, `frees()`, `threadAllocations()`: exact counters in every mode but `off`.
- `liveBytes(scope)` (`nullptr` = everything), `trackerBytes()`.
- `setMode()`, `mode()`, `setSampleInterval()`, `Mute` (RAII: the calling thread's allocations are not recorded).
- `enterStack(lo, size)` / `leaveStack(prev)`: tell the tracker a coroutine runs on its own stack, so the walk follows it.

## How it works

- It interposes `malloc`, `calloc`, `realloc`, `reallocarray`, `free`, `posix_memalign`, `aligned_alloc`, `memalign`, `valloc`, `pvalloc` and every `operator new` / `delete` **in the executable it is linked into**, and forwards to glibc's `__libc_*` entry points. Shared libraries loaded by that executable (libstdc++, codecs, GL drivers) are covered too, through the dynamic linker.
- Its own memory (pointer table in 64 lock-sharded shards, site table, snapshots) comes from `mmap`, never from `malloc`, and its own work is never counted.
- Call sites come from a defensive frame-pointer walk (aligned, rising, inside the thread's or an announced stack), hashed with the scope.
- Ideas taken from Chrome's sampling heap profiler (Poisson sampling by bytes, reentry guard, frame pointers first), Chrome's MemoryInfra (pull-based snapshots, accounting per subsystem) and heaptrack (one record per distinct stack, leaked and peak per site). No code from them.

## Limits

- Linux, glibc and GCC (x86_64 tested). It refuses to configure with a sanitizer: AddressSanitizer interposes malloc too.
- Code built without frame pointers (glibc, most of libstdc++) cuts the walk short; the site shown is still the first frame of your code.
- Peak bytes are a lower bound of the true peak, exact with one thread: counters are per-thread stripes (no shared cache line, so full mode scales); a global peak would need the sum of all stripes on every allocation. A thread looks at the sum when its own live bytes set a new high by 12.5 % (+1 KiB) over its last look (on every new high while only one thread has allocated); the report prints the maximum of those sums and of the live sum at snapshot time. Live and total counts are exact (a block freed by another thread subtracts in the freeing thread's stripe; only the sum is meaningful). Threads beyond the 63rd share one stripe with atomic adds.
- `sample` gives estimates; use `full` when a test needs exact bytes.
- A block is charged to the scope that allocated it; a `realloc` moves it to the scope of the thread that reallocated it.

## Performance

`bench/bench.cpp` (`memtrack_bench`, and `memtrack_bench_plain` without the tracker): each thread keeps 1024 live blocks and replaces one at a time (free the old one, allocate 16..1040 bytes), 2,000,000 pairs per thread, all threads at the same call site. Nanoseconds per malloc + free pair per thread, mean of 2 runs, x86_64, Linux, GCC `-O2` (RelWithDebInfo), machine load average about 1 during the runs.

| mode | 1 thread | 4 threads |
|---|---|---|
| plain (no tracker) | 15 | 18 |
| off | 21 | 22 |
| count | 23 | 23 |
| sample (128 KiB) | 24 | 30 |
| full | 53 | 55 |
| full, before the striped counters | 99 | 1196 |
| valgrind massif | 297 | |
| valgrind memcheck | 839 | |

Full mode cost 1 thread to 4 threads was 12x before (every recorded allocation did about 15 atomic read-modify-writes on counters shared by all threads, and the pointer table's 64 shard locks were picked by the hash of the whole pointer, so each thread hit every lock line and the lines bounced between cores). Now the counters are per-thread stripes written with plain load + store, and the shard comes from the 256 KiB address region of the block (a thread allocates from its own arena, so it keeps meeting the same few shards). Valgrind runs use 200,000 pairs.

```
cmake -B build -DMEMTRACK=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build
MEMTRACK=full ./build/memtrack_bench 4          # threads, pairs
```

## Build and test this repository

```
cmake -B build -DMEMTRACK=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
./build/memtrack_test                       # 36 checks
MEMTRACK=full ./build/memtrack_example      # the report above
```

MIT licence.
