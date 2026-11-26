// memtrack_bench: malloc / free churn. 1024 live blocks per thread, one replaced at a time (free the old, allocate a new one of 16..1040
// bytes), N pairs per thread, T threads, all allocating at the same call site. Prints the mean ns per malloc+free pair per thread.
//   memtrack_bench [threads=1] [pairs=2000000]
// Built twice: memtrack_bench (with the tracker; MEMTRACK=off|count|sample|full picks the mode) and memtrack_bench_plain (without).
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

static __attribute__((noinline)) void *allocBlock(size_t n) { return malloc(n); }

static double churn(long pairs, unsigned seed)
{
    constexpr int kLive = 1024;
    std::vector<void *> live(kLive, nullptr);
    uint64_t x = 0x9E3779B97F4A7C15ull ^ seed;
    auto next = [&] { x ^= x << 13; x ^= x >> 7; x ^= x << 17; return x; };
    for (int i = 0; i < kLive; ++i)
        live[i] = allocBlock(16 + next() % 1025);
    auto t0 = std::chrono::steady_clock::now();
    for (long i = 0; i < pairs; ++i)
    {
        uint64_t r = next();
        size_t slot = r % kLive;
        free(live[slot]);
        live[slot] = allocBlock(16 + (r >> 20) % 1025);
    }
    auto t1 = std::chrono::steady_clock::now();
    for (void *p : live)
        free(p);
    return std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(pairs);
}

int main(int argc, char **argv)
{
    int threads = argc > 1 ? atoi(argv[1]) : 1;
    long pairs = argc > 2 ? atol(argv[2]) : 2000000;
    std::vector<double> ns(threads, 0.0);
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t)
        ts.emplace_back([&, t] { ns[t] = churn(pairs, static_cast<unsigned>(t) * 7919u + 1); });
    for (auto &t : ts)
        t.join();
    double sum = 0;
    for (double v : ns)
        sum += v;
    printf("threads %d pairs %ld: %.1f ns per pair per thread\n", threads, pairs, sum / threads);
    return 0;
}
