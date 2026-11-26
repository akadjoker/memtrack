// A program that keeps memory it no longer needs: a "history" that only grows. memtrack names the line and the scope.
//   cmake -B build -DMEMTRACK=ON && cmake --build build && MEMTRACK=full ./build/memtrack_example
#include <memtrack/memtrack.hpp>

#include <cstdio>
#include <string>
#include <vector>

static std::vector<std::string> history;  // never trimmed: the bug

__attribute__((noinline)) static void handleEvent(int i)
{
    MEMTRACK_SCOPE("events");
    std::string line = "event number " + std::to_string(i) + " with a payload long enough to leave the small-string buffer";
    history.push_back(line);  // grows forever
    std::vector<char> scratch(4096);  // freed at the end of the call: not growth
    scratch[0] = 1;
}

int main()
{
    for (int i = 0; i < 1000; ++i)
        handleEvent(i);
    memtrack::Snapshot before = memtrack::snap();
    for (int i = 1000; i < 11000; ++i)
        handleEvent(i);
    memtrack::Snapshot after = memtrack::snap();
    memtrack::report(before, after, stdout, 5);
    return 0;
}
