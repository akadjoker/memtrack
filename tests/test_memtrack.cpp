// Tests of the allocation tracker itself (memtrack): a known growth is reported at the right site and
// scope with the right bytes, a freed block is not, realloc is one allocation, threads add up, the sampling mode estimates, a walk
// on a coroutine stack follows the chain. Plain C on purpose.
#include <memtrack/memtrack.hpp>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ucontext.h>

static int g_checks = 0, g_failed = 0;
static void check(bool ok, const char *what)
{
    ++g_checks;
    if (!ok)
    {
        ++g_failed;
        printf("FAIL: %s\n", what);
    }
}

static const int kBlocks = 1000;
static void *g_held[kBlocks * 8];
static int g_heldN = 0;

extern "C" __attribute__((noinline)) void growSite(int n, size_t bytes)
{
    MEMTRACK_SCOPE("t_grow");
    for (int i = 0; i < n; ++i)
        g_held[g_heldN++] = malloc(bytes);
    asm volatile("" ::: "memory"); // keeps the loop and the frame
}

extern "C" __attribute__((noinline)) void churnSite(int n, size_t bytes)
{
    MEMTRACK_SCOPE("t_churn");
    for (int i = 0; i < n; ++i)
    {
        void *p = malloc(bytes);
        asm volatile("" : : "r"(p) : "memory");
        free(p);
    }
}

static const memtrack::SiteRow *findSite(const memtrack::Snapshot &s, uint16_t scope, int64_t liveBytes)
{
    for (uint32_t i = 0; i < s.siteCount; ++i)
        if (s.sites[i].scope == scope && s.sites[i].liveBytes == liveBytes)
            return &s.sites[i];
    return nullptr;
}

static char *reportText(const memtrack::Snapshot &a, const memtrack::Snapshot &b, int top)
{
    char *buf = nullptr;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    memtrack::report(a, b, f, top);
    fclose(f);
    return buf;
}

static void testKnownGrowth()
{
    memtrack::Snapshot a = memtrack::snap();
    growSite(kBlocks, 1000);
    memtrack::Snapshot b = memtrack::snap();
    uint16_t scope = memtrack::memtrack_register_scope("t_grow");
    check(b.scopes[scope].liveBytes - a.scopes[scope].liveBytes == kBlocks * 1000, "scope growth is exactly 1000 x 1000 bytes");
    check(b.scopes[scope].liveCount - a.scopes[scope].liveCount == kBlocks, "scope growth is 1000 blocks");
    check(memtrack::liveBytes("t_grow") == static_cast<size_t>(kBlocks) * 1000, "liveBytes(scope)");
    const memtrack::SiteRow *row = findSite(b, scope, kBlocks * 1000);
    check(row != nullptr, "one site holds all the bytes, under the scope");
    check(row && row->liveCount == kBlocks && row->totalBytes == kBlocks * 1000 && row->peakBytes == kBlocks * 1000, "site live, total, peak");
    char *text = reportText(a, b, 5);
    check(strstr(text, "growSite") != nullptr, "the report names the allocating function (symbolized at report time)");
    check(strstr(text, "t_grow") != nullptr && strstr(text, "+1000000 B") != nullptr, "the report shows scope and growth");
    // the report's own allocations are not counted
    memtrack::Snapshot c = memtrack::snap();
    check(c.liveBytes == b.liveBytes + 0 || c.liveBytes - b.liveBytes < 4096, "the report does not leave live bytes behind");
    free(text);
    // one more step grows by the same amount again, then a freed half shrinks it
    memtrack::Snapshot d = memtrack::snap();
    int keep = g_heldN / 2;
    for (int i = keep; i < g_heldN; ++i)
        free(g_held[i]);
    g_heldN = keep;
    memtrack::Snapshot e = memtrack::snap();
    check(e.scopes[scope].liveBytes - d.scopes[scope].liveBytes == -(kBlocks / 2) * 1000, "freeing half gives back half");
    check(e.scopes[scope].peakBytes == kBlocks * 1000, "peak stays");
    for (int i = 0; i < g_heldN; ++i)
        free(g_held[i]);
    g_heldN = 0;
    check(memtrack::liveBytes("t_grow") == 0, "all freed: nothing live");
}

static void testFreedNotReported()
{
    memtrack::Snapshot a = memtrack::snap();
    churnSite(5000, 300);
    memtrack::Snapshot b = memtrack::snap();
    uint16_t scope = memtrack::memtrack_register_scope("t_churn");
    check(b.scopes[scope].liveBytes - a.scopes[scope].liveBytes == 0, "allocate and free: no growth");
    check(b.scopes[scope].totalCount - a.scopes[scope].totalCount == 5000, "but the total counts the allocations");
    char *text = reportText(a, b, 3);
    check(strstr(text, "churnSite") == nullptr || strstr(text, "growth +0 B") != nullptr, "a freed block is not reported as growth");
    free(text);
}

static void testRealloc()
{
    MEMTRACK_SCOPE("t_realloc");
    uint64_t n0 = memtrack::allocations(), f0 = memtrack::frees();
    void *p = malloc(100);
    p = realloc(p, 1000);
    p = realloc(p, 5000);
    uint64_t n1 = memtrack::allocations();
    check(n1 - n0 == 3, "malloc + two realloc moves are three allocations (a move is counted once)");
    check(memtrack::liveBytes("t_realloc") == 5000, "after the moves only the last size is live");
    check(memtrack::threadAllocations() >= 3, "thread counter");
    free(p);
    check(memtrack::liveBytes("t_realloc") == 0, "freed");
    check(memtrack::frees() - f0 == 1, "one free");
    // realloc(p, 0) frees; realloc(NULL, n) allocates
    void *q = realloc(nullptr, 64);
    check(memtrack::liveBytes("t_realloc") == 64, "realloc(NULL, n)");
    q = realloc(q, 0);
    check(memtrack::liveBytes("t_realloc") == 0, "realloc(p, 0) frees");
    // calloc, posix_memalign, aligned_alloc, memalign, operator new
    void *c = calloc(10, 20);
    void *m = nullptr;
    int rc = posix_memalign(&m, 256, 500);
    void *al = aligned_alloc(64, 128);
    int *ni = new int[25];
    asm volatile("" : : "r"(ni), "r"(c), "r"(al) : "memory");
    check(rc == 0 && ((uintptr_t)m & 255) == 0, "posix_memalign aligns");
    check(memtrack::liveBytes("t_realloc") == 200 + 500 + 128 + 100, "calloc, posix_memalign, aligned_alloc and new[] are tracked");
    free(c);
    free(m);
    free(al);
    delete[] ni;
    check(memtrack::liveBytes("t_realloc") == 0, "and released again");
}

static void *threadMain(void *arg)
{
    MEMTRACK_SCOPE("t_thread");
    void **mine = static_cast<void **>(arg);
    for (int i = 0; i < 20000; ++i)
    {
        void *p = malloc(64);
        if (i % 2)
            free(p);
        else
            mine[i / 2] = p;
    }
    return nullptr;
}

static void testThreads()
{
    const int T = 4;
    static void *keep[T][10000];
    pthread_t th[T];
    for (int i = 0; i < T; ++i)
        pthread_create(&th[i], nullptr, threadMain, keep[i]);
    for (int i = 0; i < T; ++i)
        pthread_join(th[i], nullptr);
    check(memtrack::liveBytes("t_thread") == static_cast<size_t>(T) * 10000 * 64, "four threads: live bytes add up exactly");
    // freed on another thread than the allocating one: still subtracted from the scope that allocated
    for (int i = 0; i < T; ++i)
        for (int k = 0; k < 10000; ++k)
            free(keep[i][k]);
    check(memtrack::liveBytes("t_thread") == 0, "blocks freed by another thread leave their scope");
}

static __attribute__((noinline)) void *siteAlloc(size_t n) { return malloc(n); }
static void *stripeMain(void *arg)
{
    MEMTRACK_SCOPE("t_stripe");
    void **mine = static_cast<void **>(arg);
    for (int i = 0; i < 50000; ++i)
    {
        void *p = siteAlloc(48);
        if (i % 5)
            free(p);
        else
            mine[i / 5] = p;
    }
    return nullptr;
}

static void testStripes()
{
    const int T = 4;
    static void *keep[T][10000];
    pthread_t th[T];
    for (int i = 0; i < T; ++i)
        pthread_create(&th[i], nullptr, stripeMain, keep[i]);
    for (int i = 0; i < T; ++i)
        pthread_join(th[i], nullptr);
    memtrack::Snapshot s = memtrack::snap();
    uint16_t scope = memtrack::memtrack_register_scope("t_stripe");
    int64_t tb = 0, tc = 0, lb = 0, lc = 0, peak = 0;
    int rows = 0;
    for (uint32_t i = 0; i < s.siteCount; ++i)
        if (s.sites[i].scope == scope)
        {
            ++rows;
            tb += s.sites[i].totalBytes;
            tc += s.sites[i].totalCount;
            lb += s.sites[i].liveBytes;
            lc += s.sites[i].liveCount;
            peak = s.sites[i].peakBytes;
        }
    check(rows == 1, "four threads allocating at one site make one site");
    check(tc == T * 50000 && tb == int64_t(T) * 50000 * 48, "four threads at one site: totals exact");
    check(lc == T * 10000 && lb == int64_t(T) * 10000 * 48, "four threads at one site: live exact");
    check(peak >= lb && peak <= tb, "peak between live and total");
    for (int i = 0; i < T; ++i)
        for (int k = 0; k < 10000; ++k)
            free(keep[i][k]);  // freed by the main thread: its stripe goes negative, the sum stays right
    check(memtrack::liveBytes("t_stripe") == 0, "freed on another thread: live back to zero");
}

static void testSampling()
{
    memtrack::setSampleInterval(4096);
    memtrack::setMode(memtrack::Mode::Sample);
    static void *held[100000];
    {
        MEMTRACK_SCOPE("t_sample");
        for (int i = 0; i < 100000; ++i)
            held[i] = malloc(64);
    }
    double est = static_cast<double>(memtrack::liveBytes("t_sample"));
    double truth = 100000.0 * 64.0;
    printf("  sampling mode: estimate %.0f B for %.0f B (%.1f %%)\n", est, truth, est / truth * 100.0);
    check(est > truth * 0.85 && est < truth * 1.15, "sampling estimate within 15 % of the truth");
    uint64_t t0 = memtrack::threadAllocations();
    void *x = malloc(8);
    free(x);
    check(memtrack::threadAllocations() - t0 == 1, "allocations() stays exact in sampling mode");
    for (int i = 0; i < 100000; ++i)
        free(held[i]);
    check(memtrack::liveBytes("t_sample") == 0, "all sampled blocks freed: back to zero (the free filter finds every one)");
    memtrack::setMode(memtrack::Mode::Full);
    memtrack::setSampleInterval(128 * 1024);
}

static ucontext_t g_main, g_co;
extern "C" __attribute__((noinline)) void coAlloc()
{
    MEMTRACK_SCOPE("t_co");
    void *p = malloc(777);
    asm volatile("" : : "r"(p) : "memory");
    // leaked on purpose into g_coHeld
    static void *sink[4];
    static int n = 0;
    sink[n++ & 3] = p;
}
extern "C" __attribute__((noinline)) void coMiddle() { coAlloc(); asm volatile("" ::: "memory"); }
static bool g_useAlt;
static char *g_coStack;
static const size_t kCoStack = 256 * 1024;
static void coEntry()
{
    memtrack::StackRange prev;
    if (g_useAlt)
        prev = memtrack::enterStack(g_coStack, kCoStack);
    coMiddle();
    if (g_useAlt)
        memtrack::leaveStack(prev);
}

static int coDepth(bool alt)
{
    g_useAlt = alt;
    g_coStack = static_cast<char *>(malloc(kCoStack));
    getcontext(&g_co);
    g_co.uc_stack.ss_sp = g_coStack;
    g_co.uc_stack.ss_size = kCoStack;
    g_co.uc_link = &g_main;
    makecontext(&g_co, coEntry, 0);
    swapcontext(&g_main, &g_co);
    free(g_coStack);
    memtrack::Snapshot s = memtrack::snap();
    uint16_t scope = memtrack::memtrack_register_scope("t_co");
    int best = -1;
    for (uint32_t i = 0; i < s.siteCount; ++i)
        if (s.sites[i].scope == scope && s.sites[i].depth > best && s.sites[i].liveBytes > 0)
            best = s.sites[i].depth;
    return best;
}

static void testCoroutineStack()
{
    // a walk on a stack that is not the thread's own stops at the first frame unless the range is announced (enterStack)
    int plain = coDepth(false);
    // the allocation site differs only by the walk: take the deepest of both runs apart by freeing nothing (distinct hashes)
    int alt = coDepth(true);
    printf("  coroutine stack: depth without enterStack %d, with %d\n", plain, alt);
    check(plain == 1, "without enterStack the walk on a coroutine stack keeps only the call site (no stray reads)");
    check(alt >= 3, "with enterStack the walk follows coAlloc <- coMiddle <- coEntry");
}

int main()
{
    testKnownGrowth();
    testFreedNotReported();
    testRealloc();
    testThreads();
    testStripes();
    testSampling();
    testCoroutineStack();
    printf("memtrack: %d checks, %d failed, mapped tracker memory %zu kB\n", g_checks, g_failed, memtrack::trackerBytes() / 1024);
    return g_failed ? 1 : 0;
}
