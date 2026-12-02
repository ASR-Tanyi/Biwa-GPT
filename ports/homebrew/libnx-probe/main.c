// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdlib.h>
#include <string.h>

#include <switch.h>

int __system_argc;
char** __system_argv;

// Use libnx's CRT entry and SVC stubs with a minimal initialization routine.
void __libnx_init(void* context, Handle thread, void* return_address) {
    (void)context;
    (void)thread;
    (void)return_address;
}

void __libnx_exception_entry(void) {
    svcExitProcess();
}

void exit(int status) {
    static const char passed[] = "Biwa libnx kernel probe passed\n";
    static const char failed[] = "Biwa libnx kernel probe failed\n";
    if (status == EXIT_SUCCESS) {
        (void)svcOutputDebugString(passed, sizeof(passed) - 1);
    } else {
        (void)svcOutputDebugString(failed, sizeof(failed) - 1);
    }
    svcExitProcess();
}

// Keep the CRT's memory-fill dependency within the probe's scalar instruction subset.
void* memset(void* destination, int value, size_t size) {
    volatile unsigned char* bytes = destination;
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = (unsigned char)value;
    }
    return destination;
}

int main(void) {
    u64 id;
    void* heap;
    MemoryInfo info;
    u32 page_info;
    const u64 heap_size = 0x200000;
    if (__system_argc != 0 || __system_argv != NULL ||
        R_FAILED(svcGetInfo(&id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) ||
        id != UINT64_C(0x42) ||
        R_FAILED(svcSetHeapSize(&heap, heap_size)) ||
        R_FAILED(svcQueryMemory(&info, &page_info, (u64)heap)) ||
        info.addr != (u64)heap || info.size != heap_size || info.type != MemType_Heap || info.perm != Perm_Rw) {
        return EXIT_FAILURE;
    }
    volatile u32* word = heap;
    *word = 123;
    return *word == 123 ? EXIT_SUCCESS : EXIT_FAILURE;
}
