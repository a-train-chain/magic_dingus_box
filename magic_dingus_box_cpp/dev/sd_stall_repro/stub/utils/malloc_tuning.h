#pragma once

// glibc's allocator, tuned for a kiosk with 2 GB that runs for weeks.
//
// Each thread that allocates gets its own arena (up to 8 per core), and an
// arena keeps what is freed in it. Every film starts new GStreamer and
// decoder threads, so on magicpi5 (2026-12-26) 29 arenas held 234 of the
// kiosk's 345 MB, most of it pushed out to zram. Playing films one after
// another there with the real GstPlayer:
//
//                          while playing   after 8 films
//   as it was                  186 MB      126 MB, growing
//   both calls below           106 MB       17 MB, steady
//
// No-ops without glibc (the Mac test builds).

#include <cstdlib>  // defines __GLIBC__
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace utils {

// Two arenas for the whole process. Call first thing in main(): it only
// stops NEW arenas.
inline void limit_malloc_arenas() {
#if defined(__GLIBC__)
    mallopt(M_ARENA_MAX, 2);
#endif
}

// Hands freed memory back to the system. 6-8 ms after a film on a Pi 5, so not
// for the render thread.
inline void release_free_memory() {
#if defined(__GLIBC__)
    malloc_trim(0);
#endif
}

}  // namespace utils
