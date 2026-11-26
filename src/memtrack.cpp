// memtrack.cpp: see memtrack.hpp. Ideas from Chrome's PoissonAllocationSampler (sampling by bytes, exponential intervals, reentry
// guard, frame-pointer unwinding), MemoryInfra (per subsystem accounting, two dumps compared) and heaptrack (interposition, a stack
// becomes a small integer, leaked / peak per site); the code is ours.
//
// Compile this file with -fno-omit-frame-pointer -fno-optimize-sibling-calls (memtrack_link does): the hooks are the first
// frames of the walk.
#include <memtrack/memtrack.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <unordered_map>
#include <vector>

#include <dlfcn.h>
#include <link.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C"
{
void *__libc_malloc(size_t);
void __libc_free(void *);
void *__libc_calloc(size_t, size_t);
void *__libc_realloc(void *, size_t);
void *__libc_memalign(size_t, size_t);
void *__libc_valloc(size_t);
void *__libc_pvalloc(size_t);
}

#define MT_NOINLINE __attribute__((noinline))
#define MT_HOT __attribute__((noinline, used))
#define MT_LIKELY(x) __builtin_expect(!!(x), 1)
#define MT_UNLIKELY(x) __builtin_expect(!!(x), 0)

namespace memtrack
{
namespace
{

// ---------------------------------------------------------------- memory of the tracker itself: mmap only

std::atomic<size_t> g_mapped{0};

void *mapAnon(size_t bytes)
{
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        return nullptr;
    g_mapped.fetch_add(bytes, std::memory_order_relaxed);
    return p;
}
void unmapAnon(void *p, size_t bytes)
{
    if (!p)
        return;
    munmap(p, bytes);
    g_mapped.fetch_sub(bytes, std::memory_order_relaxed);
}

struct SpinLock
{
    std::atomic<uint32_t> v{0};
    void lock()
    {
        int spins = 0;
        while (v.exchange(1, std::memory_order_acquire))
        {
            if (++spins < 64)
                __builtin_ia32_pause();
            else
                sched_yield();
        }
    }
    void unlock() { v.store(0, std::memory_order_release); }
};

// ---------------------------------------------------------------- global state (constant-initialised)

constexpr int kShards = 64;
constexpr size_t kShardInitial = 2048; // entries, power of two
constexpr uint32_t kSiteCap = 1u << 16;
constexpr uint32_t kSiteLimit = kSiteCap - kSiteCap / 8;
constexpr uint32_t kFilterBits = 17; // 256 KiB of counts: stays in cache; ~sampled blocks / 131072 false positives
constexpr size_t kDefaultInterval = 128 * 1024;
constexpr int kStripes = 256; // a thread owns one slot for good (plain increments); the last slot is shared by the threads after the 255th

std::atomic<int> g_mode{0};
std::atomic<int> g_depth{16};
std::atomic<size_t> g_interval{kDefaultInterval};
std::atomic<bool> g_everTracked{false};
std::atomic<int> g_init{0};

struct alignas(64) Stripe
{
    std::atomic<uint64_t> allocs{0};
    std::atomic<uint64_t> frees{0};
};
Stripe g_stripes[kStripes];
std::atomic<uint32_t> g_nextStripe{0};

struct Entry
{
    uintptr_t ptr;
    uint64_t bytes;  // scaled by the sampling weight
    uint32_t count;  // the weight (1 in full mode)
    uint32_t site;
    uint16_t scope;
    uint16_t pad[3];
};
static_assert(sizeof(Entry) == 32, "entry");

struct alignas(64) Shard
{
    SpinLock lock;
    Entry *tab = nullptr;
    size_t cap = 0;
    size_t n = 0;
};
Shard g_shards[kShards];

struct Site
{
    std::atomic<uint64_t> hash;
    std::atomic<int64_t> peakB; // the counters live in the stripes (CStripe); the peak is the shared lower bound, see notePeak
    uint16_t scope;
    uint8_t depth;
    uintptr_t frames[kMaxDepth];
};
Site *g_sites = nullptr;
std::atomic<uint32_t> g_siteCount{0};
SpinLock g_siteLock;

// Per-thread striped counters. A thread updates only its own stripe with plain load + store (no lock prefix, no shared cache line);
// the last stripe is shared by the threads after the (kCStripes-1)th and uses atomic adds. snap() / liveBytes() sum the stripes,
// so live and total stay exact (a block freed by another thread subtracts in the freeing thread's stripe; only the sum is meaningful).
// Layout [stripe][site]: a thread touches its own pages only; untouched pages cost no RSS (MAP_NORESERVE).
constexpr int kCStripes = 64;
struct Cnt
{
    std::atomic<int64_t> liveB, liveC, totB, totC;
    std::atomic<int64_t> checked; // live bytes of this stripe when it last looked at the sum (peak bookkeeping)
};
struct CStripe
{
    Cnt sites[kSiteCap];
    Cnt scopes[kMaxScopes];
    Cnt total;
};
CStripe *g_cs = nullptr;
std::atomic<int64_t> g_scopePeak[kMaxScopes];
std::atomic<int64_t> g_totalPeak;
char g_scopeNames[kMaxScopes][40] = {"(none)"};
std::atomic<uint32_t> g_scopeCount{1};
SpinLock g_scopeLock;

std::atomic<uint16_t> *g_filter = nullptr;

// ---------------------------------------------------------------- thread-local state (constant-initialised POD)

struct Tls
{
    bool busy;
    uint16_t stripe; // index + 1, 0 = not assigned
    int64_t budget;
    uint64_t rng;
    uint64_t allocs;
    uintptr_t stackLo, stackHi;
};
thread_local Tls tl;

MT_NOINLINE void assignStripe(Tls &t)
{
    uint32_t i = g_nextStripe.fetch_add(1, std::memory_order_relaxed);
    t.stripe = static_cast<uint16_t>((i < kStripes - 1 ? i : kStripes - 1) + 1);
}

// A thread's own slot is written by that thread only: load + store, no lock prefix. The shared last slot needs the atomic add.
inline void bump(Tls &t, std::atomic<uint64_t> Stripe::*field)
{
    if (MT_UNLIKELY(t.stripe == 0))
        assignStripe(t);
    std::atomic<uint64_t> &c = g_stripes[t.stripe - 1].*field;
    if (MT_LIKELY(t.stripe != kStripes))
        c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    else
        c.fetch_add(1, std::memory_order_relaxed);
}

uint64_t nextRand(Tls &t)
{
    uint64_t x = t.rng;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    t.rng = x;
    return x;
}

int64_t drawInterval(Tls &t)
{
    // exponential with the mean interval: -ln(u) * mean, u in (0, 1]; no allocation (Chrome does the same for the same reason)
    double u = (static_cast<double>(nextRand(t) >> 11) + 1.0) * (1.0 / 9007199254740992.0);
    double v = -std::log(u) * static_cast<double>(g_interval.load(std::memory_order_relaxed));
    return v < 1.0 ? 1 : static_cast<int64_t>(v);
}

MT_NOINLINE void initThread(Tls &t)
{
    t.busy = true;
    pthread_attr_t a;
    if (pthread_getattr_np(pthread_self(), &a) == 0)
    {
        void *addr = nullptr;
        size_t sz = 0;
        pthread_attr_getstack(&a, &addr, &sz);
        t.stackLo = reinterpret_cast<uintptr_t>(addr);
        t.stackHi = t.stackLo + sz;
        pthread_attr_destroy(&a);
    }
    else
    {
        t.stackLo = t.stackHi = 1;
    }
    uint64_t seed = reinterpret_cast<uintptr_t>(&t) * 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(getpid()) << 32;
    t.rng = seed ? seed : 0x1234567;
    t.budget = drawInterval(t);
    t.busy = false;
}

// ---------------------------------------------------------------- the pointer table (sharded, open addressing, backward-shift delete)

inline uint64_t mix(uintptr_t p) { return (static_cast<uint64_t>(p) >> 4) * 0x9E3779B97F4A7C15ull; }
// The shard comes from the 256 KiB region of the address, not from the whole pointer: a thread allocates from its own arena, so it keeps
// meeting the same few shards (their lock lines stay in its cache) and other threads meet others; hashing the whole pointer sent every
// thread to every shard and bounced all 64 lock lines between the cores.
inline size_t shardOf(uintptr_t p) { return static_cast<size_t>(((static_cast<uint64_t>(p) >> 18) * 0x9E3779B97F4A7C15ull) >> 58); }
inline size_t homeOf(uint64_t h, size_t mask) { return static_cast<size_t>(h >> 8) & mask; }

bool growShard(Shard &s)
{
    size_t ncap = s.cap ? s.cap * 2 : kShardInitial;
    Entry *nt = static_cast<Entry *>(mapAnon(ncap * sizeof(Entry)));
    if (!nt)
        return false;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < s.cap; ++i)
    {
        if (!s.tab[i].ptr)
            continue;
        size_t j = homeOf(mix(s.tab[i].ptr), mask);
        while (nt[j].ptr)
            j = (j + 1) & mask;
        nt[j] = s.tab[i];
    }
    unmapAnon(s.tab, s.cap * sizeof(Entry));
    s.tab = nt;
    s.cap = ncap;
    return true;
}

// Returns true when it replaced an entry (the old one is in *old).
bool tableInsert(const Entry &e, Entry *old)
{
    uint64_t h = mix(e.ptr);
    Shard &s = g_shards[shardOf(e.ptr)];
    s.lock.lock();
    if ((s.n + 1) * 10 > s.cap * 7)
        growShard(s);
    if (!s.tab)
    {
        s.lock.unlock();
        return false;
    }
    size_t mask = s.cap - 1;
    size_t i = homeOf(h, mask);
    while (s.tab[i].ptr)
    {
        if (s.tab[i].ptr == e.ptr)
        {
            *old = s.tab[i];
            s.tab[i] = e;
            s.lock.unlock();
            return true;
        }
        i = (i + 1) & mask;
    }
    s.tab[i] = e;
    ++s.n;
    s.lock.unlock();
    return false;
}

bool tableErase(uintptr_t ptr, Entry *out)
{
    uint64_t h = mix(ptr);
    Shard &s = g_shards[shardOf(ptr)];
    s.lock.lock();
    if (!s.tab || s.n == 0)
    {
        s.lock.unlock();
        return false;
    }
    size_t mask = s.cap - 1;
    size_t i = homeOf(h, mask);
    while (s.tab[i].ptr)
    {
        if (s.tab[i].ptr == ptr)
            break;
        i = (i + 1) & mask;
    }
    if (!s.tab[i].ptr)
    {
        s.lock.unlock();
        return false;
    }
    *out = s.tab[i];
    size_t j = i;
    for (;;)
    {
        j = (j + 1) & mask;
        if (!s.tab[j].ptr)
            break;
        size_t k = homeOf(mix(s.tab[j].ptr), mask);
        bool move = (j > i) ? (k <= i || k > j) : (k <= i && k > j);
        if (move)
        {
            s.tab[i] = s.tab[j];
            i = j;
        }
    }
    s.tab[i].ptr = 0;
    --s.n;
    s.lock.unlock();
    return true;
}

// ---------------------------------------------------------------- the free filter of the sampling mode: a count per slot

inline size_t filterSlot(uintptr_t p) { return static_cast<size_t>(mix(p) >> (64 - kFilterBits)); }
void filterAdd(uintptr_t p)
{
    std::atomic<uint16_t> &c = g_filter[filterSlot(p)];
    uint16_t v = c.load(std::memory_order_relaxed);
    while (v != 0xFFFF && !c.compare_exchange_weak(v, static_cast<uint16_t>(v + 1), std::memory_order_relaxed))
    {
    }
}
void filterSub(uintptr_t p)
{
    std::atomic<uint16_t> &c = g_filter[filterSlot(p)];
    uint16_t v = c.load(std::memory_order_relaxed);
    // 0xFFFF is pinned: it saturated, the real number is unknown, the slot stays "maybe" until the filter is rebuilt
    while (v != 0xFFFF && v != 0 && !c.compare_exchange_weak(v, static_cast<uint16_t>(v - 1), std::memory_order_relaxed))
    {
    }
}
void filterRebuild()
{
    for (size_t i = 0; i < (size_t(1) << kFilterBits); ++i)
        g_filter[i].store(0, std::memory_order_relaxed);
    for (Shard &s : g_shards)
    {
        s.lock.lock();
        for (size_t i = 0; i < s.cap; ++i)
            if (s.tab && s.tab[i].ptr)
                filterAdd(s.tab[i].ptr);
        s.lock.unlock();
    }
}

// ---------------------------------------------------------------- sites

uint32_t siteFor(uint64_t hash, const uintptr_t *frames, int depth, uint16_t scope)
{
    hash |= 1;
    const uint32_t mask = kSiteCap - 1;
    uint32_t i = static_cast<uint32_t>(hash >> 20) & mask;
    for (uint32_t probes = 0; probes < kSiteCap; ++probes, i = (i + 1) & mask)
    {
        Site &s = g_sites[i];
        uint64_t v = s.hash.load(std::memory_order_acquire);
        if (v == hash)
            return i;
        if (v != 0)
            continue;
        g_siteLock.lock();
        v = s.hash.load(std::memory_order_acquire);
        if (v == 0)
        {
            if (g_siteCount.load(std::memory_order_relaxed) >= kSiteLimit)
            {
                g_siteLock.unlock();
                return 0; // slot 0 is the overflow site
            }
            for (int k = 0; k < depth; ++k)
                s.frames[k] = frames[k];
            s.depth = static_cast<uint8_t>(depth);
            s.scope = scope;
            g_siteCount.fetch_add(1, std::memory_order_relaxed);
            s.hash.store(hash, std::memory_order_release);
            g_siteLock.unlock();
            return i;
        }
        g_siteLock.unlock();
        if (v == hash)
            return i;
    }
    return 0;
}

inline void bumpPeak(std::atomic<int64_t> &peak, int64_t v)
{
    int64_t p = peak.load(std::memory_order_relaxed);
    while (v > p && !peak.compare_exchange_weak(p, v, std::memory_order_relaxed))
    {
    }
}

inline uint32_t activeStripes()
{
    uint32_t n = g_nextStripe.load(std::memory_order_relaxed);
    return n < kCStripes ? n : kCStripes;
}

// Counter stripe of this thread: the stripe of bump() (index + 1) when it owns a slot, else the shared last one.
inline int myStripe(Tls &t)
{
    if (MT_UNLIKELY(t.stripe == 0))
        assignStripe(t);
    return t.stripe <= kCStripes - 1 ? t.stripe - 1 : kCStripes - 1;
}

// Sum of one counter over the active stripes (field picks live bytes of a site / scope / the total).
template <class F> inline int64_t sumLive(F pick)
{
    int64_t sum = 0;
    uint32_t n = activeStripes();
    for (uint32_t i = 0; i < n; ++i)
        sum += pick(g_cs[i]).liveB.load(std::memory_order_relaxed);
    return sum;
}

// Peak: exact global peak would need the sum on every allocation. A thread looks at the sum only when its own live bytes set a new
// high by 12.5 % (+1 KiB) over the last look (every new high while a single stripe exists, where the sum is its own value, exact);
// the shared peak is the maximum of those sums. It is a lower bound of the true peak and also at most the true peak.
template <class F> inline void notePeak(Cnt &mine, int64_t live, std::atomic<int64_t> &peak, F pick)
{
    int64_t chk = mine.checked.load(std::memory_order_relaxed);
    if (MT_LIKELY(live <= chk))
        return;
    if (activeStripes() > 1 && live < chk + (chk >> 3) + 1024)
        return;
    mine.checked.store(live, std::memory_order_relaxed);
    bumpPeak(peak, sumLive(pick));
}

template <class F> inline void addCnt(Cnt &c, int64_t bytes, int64_t count, bool shared, std::atomic<int64_t> &peak, F pick)
{
    int64_t live;
    if (MT_LIKELY(!shared))
    {
        live = c.liveB.load(std::memory_order_relaxed) + bytes;
        c.liveB.store(live, std::memory_order_relaxed);
        c.liveC.store(c.liveC.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
        c.totB.store(c.totB.load(std::memory_order_relaxed) + bytes, std::memory_order_relaxed);
        c.totC.store(c.totC.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
    }
    else
    {
        live = c.liveB.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        c.liveC.fetch_add(count, std::memory_order_relaxed);
        c.totB.fetch_add(bytes, std::memory_order_relaxed);
        c.totC.fetch_add(count, std::memory_order_relaxed);
    }
    notePeak(c, live, peak, pick);
}
inline void subCnt(Cnt &c, int64_t bytes, int64_t count, bool shared)
{
    if (MT_LIKELY(!shared))
    {
        c.liveB.store(c.liveB.load(std::memory_order_relaxed) - bytes, std::memory_order_relaxed);
        c.liveC.store(c.liveC.load(std::memory_order_relaxed) - count, std::memory_order_relaxed);
    }
    else
    {
        c.liveB.fetch_sub(bytes, std::memory_order_relaxed);
        c.liveC.fetch_sub(count, std::memory_order_relaxed);
    }
}

void applyAdd(const Entry &e)
{
    int si = myStripe(tl);
    bool sh = si == kCStripes - 1;
    CStripe &cs = g_cs[si];
    int64_t b = static_cast<int64_t>(e.bytes);
    uint32_t site = e.site, scope = e.scope;
    addCnt(cs.sites[site], b, e.count, sh, g_sites[site].peakB, [site](CStripe &x) -> Cnt & { return x.sites[site]; });
    addCnt(cs.scopes[scope], b, e.count, sh, g_scopePeak[scope], [scope](CStripe &x) -> Cnt & { return x.scopes[scope]; });
    addCnt(cs.total, b, e.count, sh, g_totalPeak, [](CStripe &x) -> Cnt & { return x.total; });
}
void applySub(const Entry &e)
{
    int si = myStripe(tl);
    bool sh = si == kCStripes - 1;
    CStripe &cs = g_cs[si];
    int64_t b = static_cast<int64_t>(e.bytes);
    subCnt(cs.sites[e.site], b, e.count, sh);
    subCnt(cs.scopes[e.scope], b, e.count, sh);
    subCnt(cs.total, b, e.count, sh);
}

struct Sum
{
    int64_t liveB = 0, liveC = 0, totB = 0, totC = 0;
};
template <class F> Sum sumOf(F pick)
{
    Sum r;
    uint32_t n = g_cs ? activeStripes() : 0;
    for (uint32_t i = 0; i < n; ++i)
    {
        const Cnt &c = pick(g_cs[i]);
        r.liveB += c.liveB.load(std::memory_order_relaxed);
        r.liveC += c.liveC.load(std::memory_order_relaxed);
        r.totB += c.totB.load(std::memory_order_relaxed);
        r.totC += c.totC.load(std::memory_order_relaxed);
    }
    return r;
}

// ---------------------------------------------------------------- the stack walk

// fa is the frame address of the hook: [fa + 8] is the return address into the caller of malloc, [fa] the caller's frame.
MT_NOINLINE int walk(Tls &t, void *fa, uintptr_t *out, int maxDepth)
{
    detail::ScopeTls &st = detail::tls;
    uintptr_t *fp = static_cast<uintptr_t *>(fa);
    int n = 0;
    while (n < maxDepth)
    {
        uintptr_t a = reinterpret_cast<uintptr_t>(fp);
        // the first frame is the hook's own, always valid (even on a coroutine stack); the rest must lie on a known stack
        bool ok = n == 0 || ((a & 7) == 0 && ((a >= t.stackLo && a + 16 <= t.stackHi) || (a >= st.altLo && a + 16 <= st.altHi)));
        if (!ok)
            break;
        uintptr_t ra = fp[1];
        if (!ra)
            break;
        out[n++] = ra;
        uintptr_t *next = reinterpret_cast<uintptr_t *>(fp[0]);
        // the chain goes up the stack in small steps; anything else is a register that is not a frame pointer
        if (next <= fp || reinterpret_cast<uintptr_t>(next) - a > (size_t(8) << 20))
            break;
        fp = next;
    }
    return n;
}

inline uint16_t currentScope()
{
    detail::ScopeTls &st = detail::tls;
    uint32_t d = st.depth;
    if (d == 0)
        return 0;
    return st.stack[(d > kScopeStack ? kScopeStack : d) - 1];
}

// ---------------------------------------------------------------- recording

MT_NOINLINE void recordSlow(Tls &t, void *p, size_t size, void *fa, Mode m)
{
    if (MT_UNLIKELY(t.stackHi == 0))
        initThread(t);
    uint64_t bytes = size;
    uint32_t count = 1;
    if (m == Mode::Sample)
    {
        // record() already took the block's bytes off the budget and found it empty: this block is the sample
        t.budget = drawInterval(t);
        // the sample represents 1 / P(sampled) blocks of this size, P = 1 - exp(-size / mean)
        double x = static_cast<double>(size ? size : 1) / static_cast<double>(g_interval.load(std::memory_order_relaxed));
        double w = 1.0 / (-std::expm1(-x));
        if (w > 1e9)
            w = 1e9;
        count = static_cast<uint32_t>(w + 0.5);
        if (count == 0)
            count = 1;
        bytes = static_cast<uint64_t>(static_cast<double>(size) * w + 0.5);
    }
    uintptr_t frames[kMaxDepth];
    int depth = g_depth.load(std::memory_order_relaxed);
    int n = walk(t, fa, frames, depth);
    uint16_t scope = currentScope();
    uint64_t h = 0xCBF29CE484222325ull ^ scope;
    for (int i = 0; i < n; ++i)
        h = (h ^ frames[i]) * 0x100000001B3ull;
    Entry e;
    e.ptr = reinterpret_cast<uintptr_t>(p);
    e.bytes = bytes;
    e.count = count;
    e.site = siteFor(h, frames, n, scope);
    e.scope = scope;
    e.pad[0] = e.pad[1] = e.pad[2] = 0;
    if (m == Mode::Sample)
        filterAdd(e.ptr);
    if (!g_everTracked.load(std::memory_order_relaxed))
        g_everTracked.store(true, std::memory_order_relaxed);
    Entry old;
    if (tableInsert(e, &old))
    {
        applySub(old);
        if (m == Mode::Sample)
            filterSub(e.ptr);
    }
    applyAdd(e);
}

inline void record(void *p, size_t size, void *fa)
{
    if (!p)
        return;
    Tls &t = tl;
    if (t.busy)
        return;
    Mode m = static_cast<Mode>(g_mode.load(std::memory_order_relaxed));
    if (m == Mode::Off)
        return;
    bump(t, &Stripe::allocs);
    ++t.allocs;
    if (m == Mode::Count)
        return;
    if (m == Mode::Sample)
    {
        // the fast path of the sampling mode: bytes off the countdown; the walk and the table only when it runs out
        t.budget -= static_cast<int64_t>(size);
        if (MT_LIKELY(t.budget > 0))
            return;
    }
    recordSlow(t, p, size, fa, m);
}

// Removes the entry of p from the table without touching the counters (realloc may have to put it back).
inline bool detach(void *p, Entry *e)
{
    if (!p)
        return false;
    Mode m = static_cast<Mode>(g_mode.load(std::memory_order_relaxed));
    if (m != Mode::Full && !g_everTracked.load(std::memory_order_relaxed))
        return false;
    if (m == Mode::Sample && g_filter && g_filter[filterSlot(reinterpret_cast<uintptr_t>(p))].load(std::memory_order_relaxed) == 0)
        return false;
    if (!tableErase(reinterpret_cast<uintptr_t>(p), e))
        return false;
    if (g_filter && m == Mode::Sample)
        filterSub(reinterpret_cast<uintptr_t>(p));
    return true;
}

inline void releaseBlock(void *p)
{
    if (!p)
        return;
    Mode m = static_cast<Mode>(g_mode.load(std::memory_order_relaxed));
    if (m == Mode::Off && !g_everTracked.load(std::memory_order_relaxed))
        return;
    Tls &t = tl;
    if (m != Mode::Off && !t.busy)
        bump(t, &Stripe::frees);
    Entry e;
    if (detach(p, &e))
        applySub(e);
}

MT_NOINLINE void doFree(void *p)
{
    releaseBlock(p);
    __libc_free(p);
}

void initTracker()
{
    int expected = 0;
    if (!g_init.compare_exchange_strong(expected, 1))
    {
        while (g_init.load(std::memory_order_acquire) != 2)
            sched_yield();
        return;
    }
    g_sites = static_cast<Site *>(mapAnon(sizeof(Site) * kSiteCap));
    g_filter = static_cast<std::atomic<uint16_t> *>(mapAnon(sizeof(uint16_t) << kFilterBits));
    g_cs = static_cast<CStripe *>(mapAnon(sizeof(CStripe) * kCStripes));
    for (Shard &s : g_shards)
        growShard(s);
    if (g_sites)
    {
        g_sites[0].hash.store(1, std::memory_order_relaxed); // overflow site, never matches a real stack
        g_sites[0].depth = 0;
    }
    Mode m = Mode::Full;
    if (const char *e = getenv("MEMTRACK"))
    {
        if (!strcmp(e, "off") || !strcmp(e, "0"))
            m = Mode::Off;
        else if (!strcmp(e, "count"))
            m = Mode::Count;
        else if (!strcmp(e, "sample"))
            m = Mode::Sample;
    }
    if (const char *e = getenv("MEMTRACK_SAMPLE"))
    {
        long v = atol(e);
        if (v > 0)
            g_interval.store(static_cast<size_t>(v));
    }
    if (const char *e = getenv("MEMTRACK_DEPTH"))
    {
        int v = atoi(e);
        if (v >= 1 && v <= kMaxDepth)
            g_depth.store(v);
    }
    if (!g_sites || !g_filter || !g_cs)
        m = Mode::Off;
    g_mode.store(static_cast<int>(m), std::memory_order_release);
    g_init.store(2, std::memory_order_release);
}

__attribute__((constructor(101))) void ctor() { initTracker(); }

// ---------------------------------------------------------------- symbolization (report time only)

struct Frame
{
    std::string module;
    uintptr_t offset = 0;
    std::string text;
};

struct PhdrSearch
{
    uintptr_t ip;
    std::string name;
    uintptr_t bias;
    bool found;
};

int phdrCb(struct dl_phdr_info *info, size_t, void *data)
{
    PhdrSearch *s = static_cast<PhdrSearch *>(data);
    for (int i = 0; i < info->dlpi_phnum; ++i)
    {
        const ElfW(Phdr) &ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD)
            continue;
        uintptr_t lo = info->dlpi_addr + ph.p_vaddr;
        if (s->ip >= lo && s->ip < lo + ph.p_memsz)
        {
            s->name = info->dlpi_name ? info->dlpi_name : "";
            s->bias = info->dlpi_addr;
            s->found = true;
            return 1;
        }
    }
    return 0;
}

std::string shortPath(const std::string &s)
{
    size_t last = s.rfind('/');
    if (last == std::string::npos)
        return s;
    size_t prev = last ? s.rfind('/', last - 1) : std::string::npos;
    return prev == std::string::npos ? s.substr(last + 1) : s.substr(prev + 1);
}

// "ns::f(int, char const*) const at file:line" -> "ns::f at file:line": the argument list is noise in a stack of ten frames. Lambdas and
// "(anonymous namespace)" keep their parentheses; operator() keeps its own.
std::string dropArguments(const std::string &fn)
{
    int brace = 0;
    for (size_t i = 0; i < fn.size(); ++i)
    {
        char c = fn[i];
        if (c == '{')
            ++brace;
        else if (c == '}')
            --brace;
        else if (c == '(' && brace == 0)
        {
            if (fn.compare(i, 21, "(anonymous namespace)") == 0)
            {
                i += 20;
                continue;
            }
            if (i >= 8 && fn.compare(i - 8, 8, "operator") == 0 && i + 1 < fn.size() && fn[i + 1] == ')')
            {
                ++i;
                continue;
            }
            return fn.substr(0, i);
        }
    }
    return fn;
}

std::unordered_map<uintptr_t, std::string> symbolize(const std::vector<uintptr_t> &ips)
{
    std::unordered_map<uintptr_t, std::string> out;
    std::unordered_map<std::string, std::vector<std::pair<uintptr_t, uintptr_t>>> byModule; // module -> (ip, offset)
    char exe[4096];
    ssize_t el = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    std::string exePath = el > 0 ? std::string(exe, static_cast<size_t>(el)) : std::string();
    for (uintptr_t ip : ips)
    {
        PhdrSearch s{ip - 1, "", 0, false};
        dl_iterate_phdr(phdrCb, &s);
        char buf[64];
        if (!s.found)
        {
            snprintf(buf, sizeof(buf), "0x%lx", static_cast<unsigned long>(ip));
            out[ip] = buf;
            continue;
        }
        std::string mod = s.name.empty() ? exePath : s.name;
        byModule[mod].push_back({ip, ip - 1 - s.bias});
    }
    for (auto &kv : byModule)
    {
        const std::string &mod = kv.first;
        bool safe = mod.find('\'') == std::string::npos && !mod.empty();
        std::vector<std::string> lines;
        if (safe)
        {
            // -i: a frame whose call was inlined also names the functions it was inlined into (the line of the caller's own code is
            // often only there: a std::string built inside handleEvent() otherwise reads as basic_string.h)
            std::string cmd = "addr2line -f -C -p -i -e '" + mod + "'";
            for (auto &pr : kv.second)
            {
                char buf[32];
                snprintf(buf, sizeof(buf), " 0x%lx", static_cast<unsigned long>(pr.second));
                cmd += buf;
            }
            cmd += " 2>/dev/null";
            if (FILE *f = popen(cmd.c_str(), "r"))
            {
                char line[2048];
                while (fgets(line, sizeof(line), f))
                {
                    size_t l = strlen(line);
                    while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
                        line[--l] = 0;
                    // an "(inlined by)" line belongs to the address above it
                    if (!lines.empty() && strncmp(line, " (inlined by) ", 14) == 0)
                    {
                        std::string more = line + 14;
                        size_t at = more.rfind(" at ");
                        if (at != std::string::npos)
                            more = dropArguments(more.substr(0, at)) + " at " + shortPath(more.substr(at + 4));
                        lines.back() += "\n        inlined in " + more;
                        continue;
                    }
                    lines.push_back(line);
                }
                pclose(f);
            }
        }
        for (size_t i = 0; i < kv.second.size(); ++i)
        {
            uintptr_t ip = kv.second[i].first;
            std::string text;
            if (i < lines.size() && lines[i].compare(0, 2, "??") != 0)
            {
                text = lines[i];
                size_t nl = text.find('\n');
                std::string inl = nl == std::string::npos ? std::string() : text.substr(nl);
                text = text.substr(0, nl);
                size_t at = text.rfind(" at ");
                if (at != std::string::npos)
                    text = dropArguments(text.substr(0, at)) + " at " + shortPath(text.substr(at + 4));
                text += inl;
            }
            else
            {
                Dl_info di;
                char buf[64];
                snprintf(buf, sizeof(buf), "%s+0x%lx", shortPath(mod).c_str(), static_cast<unsigned long>(kv.second[i].second));
                text = buf;
                if (dladdr(reinterpret_cast<void *>(ip - 1), &di) && di.dli_sname)
                    text = std::string(di.dli_sname) + " (" + text + ")";
            }
            out[ip] = text;
        }
    }
    return out;
}

const char *scopeName(uint32_t id) { return id < kMaxScopes ? g_scopeNames[id] : "?"; }

int64_t clampPos(int64_t v) { return v < 0 ? 0 : v; }

} // namespace

// ---------------------------------------------------------------- public API

Mute::Mute()
{
    Tls &t = tl;
    was_ = t.busy;
    t.busy = true;
}
Mute::~Mute() { tl.busy = was_; }

Snapshot::Snapshot(Snapshot &&o) noexcept { *this = static_cast<Snapshot &&>(o); }
Snapshot &Snapshot::operator=(Snapshot &&o) noexcept
{
    if (this == &o)
        return *this;
    unmapAnon(sites, mapped_);
    allocations = o.allocations;
    frees = o.frees;
    liveBytes = o.liveBytes;
    liveCount = o.liveCount;
    trackerBytes = o.trackerBytes;
    mode = o.mode;
    siteCount = o.siteCount;
    sites = o.sites;
    mapped_ = o.mapped_;
    memcpy(scopes, o.scopes, sizeof(scopes));
    o.sites = nullptr;
    o.mapped_ = 0;
    o.siteCount = 0;
    return *this;
}
Snapshot::~Snapshot() { unmapAnon(sites, mapped_); }

Snapshot snap()
{
    Snapshot s;
    s.mode = mode();
    s.allocations = allocations();
    s.frees = memtrack::frees();
    Sum tot = sumOf([](const CStripe &x) -> const Cnt & { return x.total; });
    s.liveBytes = tot.liveB;
    s.liveCount = tot.liveC;
    s.trackerBytes = memtrack::trackerBytes();
    for (int i = 0; i < kMaxScopes; ++i)
    {
        Sum x = sumOf([i](const CStripe &c) -> const Cnt & { return c.scopes[i]; });
        s.scopes[i].liveBytes = x.liveB;
        s.scopes[i].liveCount = x.liveC;
        s.scopes[i].totalBytes = x.totB;
        s.scopes[i].totalCount = x.totC;
        s.scopes[i].peakBytes = std::max(g_scopePeak[i].load(std::memory_order_relaxed), x.liveB);
    }
    if (!g_sites)
        return s;
    uint32_t cap = g_siteCount.load(std::memory_order_relaxed) + 8;
    size_t bytes = (static_cast<size_t>(cap) * sizeof(SiteRow) + 4095) & ~size_t(4095);
    SiteRow *rows = static_cast<SiteRow *>(mapAnon(bytes));
    if (!rows)
        return s;
    uint32_t n = 0;
    for (uint32_t i = 0; i < kSiteCap && n < cap; ++i)
    {
        Site &st = g_sites[i];
        if (st.hash.load(std::memory_order_acquire) == 0)
            continue;
        SiteRow &r = rows[n++];
        r.site = i;
        r.scope = st.scope;
        r.depth = st.depth;
        Sum x = sumOf([i](const CStripe &c) -> const Cnt & { return c.sites[i]; });
        r.liveBytes = x.liveB;
        r.liveCount = x.liveC;
        r.totalBytes = x.totB;
        r.totalCount = x.totC;
        r.peakBytes = std::max(st.peakB.load(std::memory_order_relaxed), x.liveB);
    }
    s.sites = rows;
    s.mapped_ = bytes;
    s.siteCount = n;
    return s;
}

void report(const Snapshot &a, const Snapshot &b, FILE *out, int topN)
{
    Mute mute; // the report's own allocations (strings, popen, stdio) are not counted
    const char *modes[] = {"off", "count", "sample", "full"};
    fprintf(out, "memtrack report: mode %s, allocations %llu (+%llu), frees %llu (+%llu), live %lld B in %lld blocks (%+lld B), tracker memory %zu kB\n",
            modes[static_cast<int>(b.mode)], static_cast<unsigned long long>(b.allocations),
            static_cast<unsigned long long>(b.allocations - a.allocations), static_cast<unsigned long long>(b.frees),
            static_cast<unsigned long long>(b.frees - a.frees), static_cast<long long>(b.liveBytes), static_cast<long long>(b.liveCount),
            static_cast<long long>(b.liveBytes - a.liveBytes), b.trackerBytes / 1024);
    if (b.mode == Mode::Sample)
        fprintf(out, "  (sampling mode: bytes and counts are estimates scaled by the sampling weight)\n");

    // scopes
    struct SRow
    {
        uint32_t id;
        int64_t growth, growthN;
    };
    std::vector<SRow> srows;
    for (uint32_t i = 0; i < kMaxScopes; ++i)
    {
        const ScopeRow &x = a.scopes[i], &y = b.scopes[i];
        if (y.totalCount == 0 && x.totalCount == 0)
            continue;
        srows.push_back({i, y.liveBytes - x.liveBytes, y.liveCount - x.liveCount});
    }
    std::sort(srows.begin(), srows.end(), [](const SRow &p, const SRow &q) { return p.growth > q.growth; });
    fprintf(out, "scopes by live-byte growth:\n  %-22s %12s %12s %10s %10s %14s %12s\n", "scope", "live B", "growth B", "live n", "growth n", "total B", "peak B");
    for (size_t i = 0; i < srows.size() && static_cast<int>(i) < topN; ++i)
    {
        const ScopeRow &y = b.scopes[srows[i].id];
        fprintf(out, "  %-22s %12lld %+12lld %10lld %+10lld %14lld %12lld\n", scopeName(srows[i].id), static_cast<long long>(y.liveBytes),
                static_cast<long long>(srows[i].growth), static_cast<long long>(y.liveCount), static_cast<long long>(srows[i].growthN),
                static_cast<long long>(y.totalBytes), static_cast<long long>(y.peakBytes));
    }

    // sites
    std::unordered_map<uint32_t, const SiteRow *> before;
    for (uint32_t i = 0; i < a.siteCount; ++i)
        before[a.sites[i].site] = &a.sites[i];
    struct Row
    {
        const SiteRow *r;
        int64_t growth, growthN;
    };
    std::vector<Row> rows;
    for (uint32_t i = 0; i < b.siteCount; ++i)
    {
        const SiteRow &r = b.sites[i];
        auto it = before.find(r.site);
        int64_t gb = r.liveBytes, gn = r.liveCount;
        if (it != before.end())
        {
            gb -= it->second->liveBytes;
            gn -= it->second->liveCount;
        }
        rows.push_back({&r, gb, gn});
    }
    std::sort(rows.begin(), rows.end(), [](const Row &p, const Row &q) { return p.growth > q.growth; });
    if (static_cast<int>(rows.size()) > topN)
        rows.resize(static_cast<size_t>(topN));
    std::vector<uintptr_t> ips;
    for (const Row &r : rows)
        if (g_sites)
            for (int k = 0; k < r.r->depth && k < 10; ++k)
                ips.push_back(g_sites[r.r->site].frames[k]);
    std::sort(ips.begin(), ips.end());
    ips.erase(std::unique(ips.begin(), ips.end()), ips.end());
    std::unordered_map<uintptr_t, std::string> names = symbolize(ips);
    fprintf(out, "sites by live-byte growth (top %d):\n", topN);
    int rank = 0;
    for (const Row &r : rows)
    {
        const SiteRow &s = *r.r;
        fprintf(out, " #%d growth %+lld B (%+lld blocks)  live %lld B (%lld blocks)  total %lld B (%lld blocks)  peak %lld B  scope %s\n", ++rank,
                static_cast<long long>(r.growth), static_cast<long long>(r.growthN), static_cast<long long>(s.liveBytes),
                static_cast<long long>(s.liveCount), static_cast<long long>(s.totalBytes), static_cast<long long>(s.totalCount),
                static_cast<long long>(s.peakBytes), scopeName(s.scope));
        if (s.site == 0)
        {
            fprintf(out, "      (overflow: more than %u distinct sites)\n", kSiteLimit);
            continue;
        }
        for (int k = 0; k < s.depth && k < 10; ++k)
        {
            uintptr_t ip = g_sites[s.site].frames[k];
            auto it = names.find(ip);
            fprintf(out, "      %s\n", it != names.end() ? it->second.c_str() : "?");
        }
        if (s.depth > 10)
            fprintf(out, "      ... (%d more frames)\n", s.depth - 10);
    }
}

void report(const Snapshot &b, FILE *out, int topN)
{
    Snapshot empty;
    empty.mode = b.mode;
    report(empty, b, out, topN);
}

uint64_t allocations()
{
    uint64_t n = 0;
    for (Stripe &s : g_stripes)
        n += s.allocs.load(std::memory_order_relaxed);
    return n;
}
uint64_t frees()
{
    uint64_t n = 0;
    for (Stripe &s : g_stripes)
        n += s.frees.load(std::memory_order_relaxed);
    return n;
}
uint64_t threadAllocations() { return tl.allocs; }

size_t liveBytes(const char *scope)
{
    if (!scope)
        return static_cast<size_t>(clampPos(sumOf([](const CStripe &x) -> const Cnt & { return x.total; }).liveB));
    uint32_t n = g_scopeCount.load(std::memory_order_acquire);
    for (uint32_t i = 0; i < n; ++i)
        if (!strcmp(g_scopeNames[i], scope))
            return static_cast<size_t>(clampPos(sumOf([i](const CStripe &x) -> const Cnt & { return x.scopes[i]; }).liveB));
    return 0;
}

// the tables of sites and the filter are mapped lazily (only touched pages are resident): the sites in use count, not the reservation
size_t trackerBytes()
{
    size_t reserved = sizeof(Site) * kSiteCap + (sizeof(uint16_t) << kFilterBits) + sizeof(CStripe) * kCStripes;
    size_t used = sizeof(Site) * g_siteCount.load(std::memory_order_relaxed);
    used += static_cast<size_t>(activeStripes()) * (sizeof(Cnt) * (g_siteCount.load(std::memory_order_relaxed) + kMaxScopes + 1)); // touched counters
    return g_mapped.load(std::memory_order_relaxed) - reserved + used;
}

Mode mode() { return static_cast<Mode>(g_mode.load(std::memory_order_relaxed)); }

void setMode(Mode m)
{
    initTracker();
    if (m == Mode::Sample && mode() != Mode::Sample && g_filter)
        filterRebuild();
    g_mode.store(static_cast<int>(m), std::memory_order_release);
}

void setSampleInterval(size_t meanBytes)
{
    if (meanBytes)
        g_interval.store(meanBytes);
}

extern "C" uint16_t memtrack_register_scope(const char *name)
{
    g_scopeLock.lock();
    uint32_t n = g_scopeCount.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i)
        if (!strncmp(g_scopeNames[i], name, sizeof(g_scopeNames[i]) - 1))
        {
            g_scopeLock.unlock();
            return static_cast<uint16_t>(i);
        }
    uint16_t id = 0;
    if (n < kMaxScopes)
    {
        strncpy(g_scopeNames[n], name, sizeof(g_scopeNames[n]) - 1);
        id = static_cast<uint16_t>(n);
        g_scopeCount.store(n + 1, std::memory_order_release);
    }
    g_scopeLock.unlock();
    return id;
}

} // namespace memtrack

// ====================================================================== the interposed allocator entry points

using namespace memtrack;

extern "C"
{

MT_HOT void *malloc(size_t n)
{
    void *p = __libc_malloc(n);
    record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT void free(void *p) { doFree(p); }

MT_HOT void *calloc(size_t a, size_t b)
{
    void *p = __libc_calloc(a, b);
    record(p, a * b, __builtin_frame_address(0));
    return p;
}

MT_HOT void *realloc(void *old, size_t n)
{
    if (!old)
    {
        void *p = __libc_malloc(n);
        record(p, n, __builtin_frame_address(0));
        return p;
    }
    Entry e;
    bool had = detach(old, &e);
    void *p = __libc_realloc(old, n);
    if (!p && n != 0)
    {
        // failed: the old block is still alive and still tracked
        if (had)
        {
            Entry dummy;
            tableInsert(e, &dummy);
            if (static_cast<Mode>(g_mode.load(std::memory_order_relaxed)) == Mode::Sample)
                filterAdd(e.ptr);
        }
        return nullptr;
    }
    if (had)
        applySub(e);
    if (p)
        record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT void *reallocarray(void *old, size_t a, size_t b)
{
    size_t n;
    if (__builtin_mul_overflow(a, b, &n))
    {
        errno = ENOMEM;
        return nullptr;
    }
    if (!old)
    {
        void *p = __libc_malloc(n);
        record(p, n, __builtin_frame_address(0));
        return p;
    }
    Entry e;
    bool had = detach(old, &e);
    void *p = __libc_realloc(old, n);
    if (!p && n != 0)
    {
        if (had)
        {
            Entry dummy;
            tableInsert(e, &dummy);
            if (static_cast<Mode>(g_mode.load(std::memory_order_relaxed)) == Mode::Sample)
                filterAdd(e.ptr);
        }
        return nullptr;
    }
    if (had)
        applySub(e);
    if (p)
        record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT int posix_memalign(void **out, size_t align, size_t n)
{
    if (align < sizeof(void *) || (align & (align - 1)) != 0)
        return EINVAL;
    void *p = __libc_memalign(align, n);
    if (!p)
        return ENOMEM;
    *out = p;
    record(p, n, __builtin_frame_address(0));
    return 0;
}

MT_HOT void *aligned_alloc(size_t align, size_t n)
{
    void *p = __libc_memalign(align, n);
    record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT void *memalign(size_t align, size_t n)
{
    void *p = __libc_memalign(align, n);
    record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT void *valloc(size_t n)
{
    void *p = __libc_valloc(n);
    record(p, n, __builtin_frame_address(0));
    return p;
}

MT_HOT void *pvalloc(size_t n)
{
    void *p = __libc_pvalloc(n);
    record(p, n, __builtin_frame_address(0));
    return p;
}

} // extern "C"

// ---------------------------------------------------------------- operator new / delete: exact frames (libstdc++'s own are not
// frame-pointer code, a walk through them would lose the caller)

namespace
{
MT_NOINLINE void *newImpl(size_t n, void *fa, bool nothrow)
{
    for (;;)
    {
        void *p = __libc_malloc(n ? n : 1);
        if (p)
        {
            record(p, n, fa);
            return p;
        }
        std::new_handler h = std::get_new_handler();
        if (!h)
        {
            if (nothrow)
                return nullptr;
            throw std::bad_alloc();
        }
        h();
    }
}
MT_NOINLINE void *newAlignedImpl(size_t n, size_t align, void *fa, bool nothrow)
{
    if (align < sizeof(void *))
        align = sizeof(void *);
    for (;;)
    {
        void *p = __libc_memalign(align, n ? n : 1);
        if (p)
        {
            record(p, n, fa);
            return p;
        }
        std::new_handler h = std::get_new_handler();
        if (!h)
        {
            if (nothrow)
                return nullptr;
            throw std::bad_alloc();
        }
        h();
    }
}
} // namespace

// The frame address of these functions is the walk's start: each one calls the helper with its own frame.
MT_HOT void *operator new(size_t n) { return newImpl(n, __builtin_frame_address(0), false); }
MT_HOT void *operator new[](size_t n) { return newImpl(n, __builtin_frame_address(0), false); }
MT_HOT void *operator new(size_t n, const std::nothrow_t &) noexcept { return newImpl(n, __builtin_frame_address(0), true); }
MT_HOT void *operator new[](size_t n, const std::nothrow_t &) noexcept { return newImpl(n, __builtin_frame_address(0), true); }
MT_HOT void *operator new(size_t n, std::align_val_t a) { return newAlignedImpl(n, static_cast<size_t>(a), __builtin_frame_address(0), false); }
MT_HOT void *operator new[](size_t n, std::align_val_t a) { return newAlignedImpl(n, static_cast<size_t>(a), __builtin_frame_address(0), false); }
MT_HOT void *operator new(size_t n, std::align_val_t a, const std::nothrow_t &) noexcept
{
    return newAlignedImpl(n, static_cast<size_t>(a), __builtin_frame_address(0), true);
}
MT_HOT void *operator new[](size_t n, std::align_val_t a, const std::nothrow_t &) noexcept
{
    return newAlignedImpl(n, static_cast<size_t>(a), __builtin_frame_address(0), true);
}
MT_HOT void operator delete(void *p) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p) noexcept { doFree(p); }
MT_HOT void operator delete(void *p, size_t) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p, size_t) noexcept { doFree(p); }
MT_HOT void operator delete(void *p, const std::nothrow_t &) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p, const std::nothrow_t &) noexcept { doFree(p); }
MT_HOT void operator delete(void *p, std::align_val_t) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p, std::align_val_t) noexcept { doFree(p); }
MT_HOT void operator delete(void *p, size_t, std::align_val_t) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p, size_t, std::align_val_t) noexcept { doFree(p); }
MT_HOT void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { doFree(p); }
MT_HOT void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { doFree(p); }
