// tests/utils/test_malloc_tuning.cpp
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "utils/malloc_tuning.h"

TEST_CASE("release_free_memory is safe at any time", "[malloc_tuning]") {
    utils::release_free_memory();
    std::vector<char> live(1 << 20, 'x');
    utils::release_free_memory();
    CHECK(std::count(live.begin(), live.end(), 'x') == 1 << 20);
}

#if defined(__GLIBC__)
#include <cstdio>
#include <malloc.h>

namespace {
// How many arenas ("heaps") glibc has made so far in this process.
int arenas() {
    char* text = nullptr;
    size_t size = 0;
    FILE* out = open_memstream(&text, &size);
    malloc_info(0, out);
    fclose(out);
    const std::string xml(text, size);
    free(text);
    int n = 0;
    for (size_t at = 0; (at = xml.find("<heap nr=", at)) != std::string::npos; ++at) ++n;
    return n;
}
}  // namespace

TEST_CASE("limit_malloc_arenas: many threads share two arenas", "[malloc_tuning]") {
    const int before = arenas();
    utils::limit_malloc_arenas();
    // 16 threads allocating at the same moment: each would get its own arena.
    std::atomic<int> ready{0};
    std::atomic<bool> done{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 16; ++i) {
        threads.emplace_back([&] {
            // volatile: the compiler drops a malloc/free pair nobody uses.
            void* volatile p = std::malloc(4096);
            ++ready;
            while (!done) std::this_thread::yield();
            std::free(p);
        });
    }
    while (ready < 16) std::this_thread::yield();
    const int during = arenas();
    done = true;
    for (auto& t : threads) t.join();
    CHECK(during <= std::max(before, 2));
}
#endif
