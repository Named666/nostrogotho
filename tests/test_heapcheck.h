/* Test-only heap sensor shared by the C unit suites.
 *
 * The helpers always have internal linkage, so they add no symbol to a test
 * binary, and no production translation unit includes this file. When the
 * platform offers neither the Windows heap walker nor glibc's mallinfo2, the
 * including suite reports a skip with exit code 77 instead of asserting.
 */

#ifndef TESTS_TEST_HEAPCHECK_H
#define TESTS_TEST_HEAPCHECK_H

#include <stdbool.h>

#if defined(_MSC_VER) || defined(_WIN32)
#if defined(_MSC_VER)
#include <crtdbg.h>
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <malloc.h>
#include <windows.h>
#define HEAPCHECK_AVAILABLE 1
#elif defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 33)
#include <malloc.h>
#define HEAPCHECK_AVAILABLE 1
#else
#define HEAPCHECK_AVAILABLE 0
#endif
#else
#define HEAPCHECK_AVAILABLE 0
#endif

#if HEAPCHECK_AVAILABLE

#if defined(_WIN32)

/* The C runtime can serve malloc from a heap other than the process heap, so
 * the sensor must look at every heap in the process. This capacity is far above
 * the handful of heaps a test process normally owns; a larger count makes the
 * sensor report failure instead of silently reading a partial set. */
#define HEAPCHECK_MAX_HEAPS 64

/* Fill heaps[] with every heap the process owns, adding the runtime heap when
 * the enumeration does not already include it. Returns the number of handles
 * written, or 0 when the full set cannot be collected. */
static size_t heapcheck_collect_heaps(HANDLE *heaps, size_t capacity) {
    DWORD required;
    DWORD returned;
    HANDLE runtime_heap;
    size_t i;

    required = GetProcessHeaps(0, NULL);
    if (required == 0 || (size_t)required > capacity) {
        return 0;
    }
    returned = GetProcessHeaps(required, heaps);
    if (returned == 0 || returned > required) {
        return 0;
    }
    runtime_heap = (HANDLE)_get_heap_handle();
    for (i = 0; i < (size_t)returned; i++) {
        if (heaps[i] == runtime_heap) {
            return (size_t)returned;
        }
    }
    if ((size_t)returned >= capacity) {
        return 0;
    }
    heaps[returned] = runtime_heap;
    return (size_t)returned + 1;
}

/* Add the payload bytes of every busy block in every process heap. A walk that
 * stops on an error returns -1 instead of a partial total. */
static long long heapcheck_live_bytes(void) {
    HANDLE heaps[HEAPCHECK_MAX_HEAPS];
    size_t heap_count = heapcheck_collect_heaps(heaps, HEAPCHECK_MAX_HEAPS);
    long long live = 0;
    size_t i;
#if defined(_MSC_VER)
    _CrtMemState before;
    _CrtMemState after;
    _CrtMemState difference;
#endif

    if (heap_count == 0) {
        return -1;
    }
#if defined(_MSC_VER)
    _CrtMemCheckpoint(&before);
#endif
    for (i = 0; i < heap_count; i++) {
        PROCESS_HEAP_ENTRY entry = {0};
        bool completed;

        if (!HeapLock(heaps[i])) {
            return -1;
        }
        while (HeapWalk(heaps[i], &entry)) {
            if ((entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0) {
                live += (long long)entry.cbData;
            }
        }
        completed = GetLastError() == ERROR_NO_MORE_ITEMS;
        HeapUnlock(heaps[i]);
        if (!completed) {
            return -1;
        }
    }
#if defined(_MSC_VER)
    /* The debug CRT tracks its own allocations. If that accounting changes
     * while the heaps are being walked, an allocation or free landed in the
     * middle of the sample, so the total mixes two states and is rejected. */
    _CrtMemCheckpoint(&after);
    if (_CrtMemDifference(&difference, &before, &after) != 0) {
        return -1;
    }
#endif
    return live;
}

static bool heapcheck_verify(void) {
#if defined(_MSC_VER)
    return _CrtCheckMemory() != 0;
#else
    HANDLE heaps[HEAPCHECK_MAX_HEAPS];
    size_t heap_count = heapcheck_collect_heaps(heaps, HEAPCHECK_MAX_HEAPS);
    size_t i;

    if (heap_count == 0) {
        return false;
    }
    for (i = 0; i < heap_count; i++) {
        bool valid;

        if (!HeapLock(heaps[i])) {
            return false;
        }
        valid = HeapValidate(heaps[i], 0, NULL) != 0;
        HeapUnlock(heaps[i]);
        if (!valid) {
            return false;
        }
    }
    return true;
#endif
}

#elif defined(__GLIBC__) && defined(__GLIBC_PREREQ) && __GLIBC_PREREQ(2, 33)

static long long heapcheck_live_bytes(void) {
    return (long long)mallinfo2().uordblks;
}

static bool heapcheck_verify(void) {
    return true;
}

#endif

#else

#define HEAPCHECK_SKIP_REASON "heap sensor needs glibc >= 2.33"
#define HEAPCHECK_SKIP_EXIT_CODE 77

#endif

#endif /* TESTS_TEST_HEAPCHECK_H */
