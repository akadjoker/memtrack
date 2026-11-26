// memtrack: an allocation tracker that says who holds memory and who grows.
//
// Built only when the CMake option MEMTRACK is ON; then MEMTRACK_ENABLED is defined for the targets that use memtrack::scopes
// and MEMTRACK_SCOPE below is live (ZENHTML_MEMTRACK is accepted as a synonym). With the option OFF the macro expands to nothing, memtrack.cpp is not compiled and no symbol
// is linked: zero cost.
//
// The tracker interposes malloc / calloc / realloc / free / posix_memalign / aligned_alloc / memalign / valloc / pvalloc /
// reallocarray and operator new / delete in the executable it is linked into, and forwards to glibc's __libc_* entry points.
// Modes (environment MEMTRACK=off|count|sample|full, MEMTRACK_SAMPLE=<mean bytes>, MEMTRACK_DEPTH=<1..32>; default: full):
//   off    forward only
//   count  one striped counter increment per allocation (allocations(), frees())
//   sample Poisson sampling by bytes (mean 128 KiB): a stack is captured only for sampled blocks, totals are scaled
//   full   every block is recorded with its call site (frame-pointer walk) and scope
// The tracker's own memory (tables, snapshots) comes from mmap; its own work (reports, symbolization) is not counted.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

#if defined(ZENHTML_MEMTRACK) && !defined(MEMTRACK_ENABLED)
#define MEMTRACK_ENABLED 1
#endif

namespace memtrack
{

enum class Mode : int
{
    Off = 0,
    Count = 1,
    Sample = 2,
    Full = 3
};

constexpr int kMaxScopes = 256;
constexpr int kScopeStack = 8;
constexpr int kMaxDepth = 32;

namespace detail
{
// Constant-initialised, trivially destructible: safe to touch from inside malloc on any thread.
struct ScopeTls
{
    uint16_t stack[kScopeStack];
    uint32_t depth;
    uintptr_t altLo; // a stack that is not the thread's own (a coroutine): frame-pointer walks may follow it
    uintptr_t altHi;
};
inline thread_local ScopeTls tls{};
} // namespace detail

// Number of the scope with this name (registered on first use). Defined in memtrack.cpp; weak, so code that uses the macro still
// links into an executable that does not carry the tracker (the scope is then a plain thread-local store).
extern "C" __attribute__((weak)) uint16_t memtrack_register_scope(const char *name);

class Scope
{
public:
    explicit Scope(uint16_t id)
    {
        detail::ScopeTls &t = detail::tls;
        if (t.depth < kScopeStack)
            t.stack[t.depth] = id;
        ++t.depth;
    }
    ~Scope() { --detail::tls.depth; }
    Scope(const Scope &) = delete;
    Scope &operator=(const Scope &) = delete;
};

// A coroutine (or any code running on a stack that is not the thread's own) tells the tracker the range, so the frame-pointer
// walk can follow the chain there instead of stopping at the first frame. enterStack returns the previous range through prev.
struct StackRange
{
    uintptr_t lo = 0, hi = 0;
};
inline StackRange enterStack(const void *lo, size_t size)
{
    detail::ScopeTls &t = detail::tls;
    StackRange prev{t.altLo, t.altHi};
    t.altLo = reinterpret_cast<uintptr_t>(lo);
    t.altHi = t.altLo + size;
    return prev;
}
inline void leaveStack(StackRange prev)
{
    detail::tls.altLo = prev.lo;
    detail::tls.altHi = prev.hi;
}

// ---- the counters and snapshots (memtrack.cpp; link it into the executable with memtrack_link) ----

struct SiteRow
{
    uint32_t site;      // stable id of the (stack, scope) pair
    uint16_t scope;
    uint8_t depth;
    int64_t liveBytes, liveCount, totalBytes, totalCount, peakBytes; // scaled by the sampling weight in sample mode
};
struct ScopeRow
{
    int64_t liveBytes, liveCount, totalBytes, totalCount, peakBytes;
};

// A copy of every counter at one moment (pull-based, like a MemoryInfra dump). Its storage is mmap'd, never malloc'd.
class Snapshot
{
public:
    Snapshot() = default;
    Snapshot(const Snapshot &) = delete;
    Snapshot &operator=(const Snapshot &) = delete;
    Snapshot(Snapshot &&o) noexcept;
    Snapshot &operator=(Snapshot &&o) noexcept;
    ~Snapshot();

    uint64_t allocations = 0, frees = 0; // exact in every mode but off
    int64_t liveBytes = 0, liveCount = 0; // all tracked blocks
    size_t trackerBytes = 0;              // the tracker's own mapped memory
    Mode mode = Mode::Off;
    uint32_t siteCount = 0;
    SiteRow *sites = nullptr;
    ScopeRow scopes[kMaxScopes] = {};
    size_t mapped_ = 0;
};

Snapshot snap();

// Sites and scopes sorted by growth of live bytes from a to b (count growth beside it); per site: live, growth, total, peak, scope and
// the symbolized stack (dladdr + addr2line, only here). topN rows of each.
void report(const Snapshot &a, const Snapshot &b, FILE *out, int topN = 10);
// Text report of one snapshot (a against an empty one).
void report(const Snapshot &b, FILE *out, int topN = 10);

uint64_t allocations();       // malloc-family calls so far (all threads, exact in count / sample / full)
uint64_t frees();
uint64_t threadAllocations(); // the same for the calling thread only: "zero allocations per frame"
size_t liveBytes(const char *scope); // live bytes of a scope (nullptr: all tracked blocks); estimated in sample mode
size_t trackerBytes();        // memory the tracker itself has mapped

void setMode(Mode m);         // Sample after Full rebuilds the free filter; Off keeps the table
Mode mode();
void setSampleInterval(size_t meanBytes);

// RAII: allocations made by the calling thread while it lives are not recorded (the tracker's own work, reports).
class Mute
{
public:
    Mute();
    ~Mute();
private:
    bool was_;
};

} // namespace memtrack

#ifdef MEMTRACK_ENABLED
#define MEMTRACK_CAT2(a, b) a##b
#define MEMTRACK_CAT(a, b) MEMTRACK_CAT2(a, b)
#define MEMTRACK_SCOPE(name)                                                                                                    \
    static const uint16_t MEMTRACK_CAT(memtrack_id_, __LINE__) = ::memtrack::memtrack_register_scope ? ::memtrack::memtrack_register_scope(name) : 0; \
    ::memtrack::Scope MEMTRACK_CAT(memtrack_scope_, __LINE__)(MEMTRACK_CAT(memtrack_id_, __LINE__))
#else
#define MEMTRACK_SCOPE(name) ((void)0)
#endif
