// Shim for aligned allocations.
#pragma once
#include <cstdlib>
#ifdef __SWITCH__
#include <malloc.h>
#endif
inline void *AllocateAlignedMemory(size_t size, size_t align) {
#ifdef __SWITCH__
    if (align < sizeof(void *)) align = sizeof(void *);
    return memalign(align, size ? size : align);
#else
    void *p = nullptr;
    return posix_memalign(&p, align, size ? size : align) == 0 ? p : nullptr;
#endif
}
inline void FreeAlignedMemory(void *p) { std::free(p); }
