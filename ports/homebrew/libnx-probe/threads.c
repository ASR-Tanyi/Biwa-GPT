// SPDX-License-Identifier: GPL-3.0-or-later

#include <switch.h>

size_t __nx_heap_size = 0x400000;
u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

#define DEBUG(message) svcOutputDebugString(message "\n", sizeof(message))

enum { kMutexWaiters = 0x40000000, kTimeout = 0xea01 };

static _Alignas(4096) u8 stack[0x4000];
static Handle main_thread, worker_thread;
static u32 mutex, condition;
static u64 worker_id;
static void* worker_tlr;
static bool worker_finished;

static void Worker(void* arg) {
    u8* tlr = armGetTls();
    bool valid = arg == &worker_finished && tlr[0x100] == 0 &&
                 R_SUCCEEDED(svcGetThreadId(&worker_id, CUR_THREAD_HANDLE));
    worker_tlr = tlr;
    tlr[0x100] = 1;
    __atomic_fetch_or(&mutex, kMutexWaiters, __ATOMIC_ACQ_REL);
    valid = R_SUCCEEDED(svcArbitrateLock(main_thread, &mutex, worker_thread)) && mutex == worker_thread && valid;
    svcSignalProcessWideKey(&condition, 1);
    worker_finished = R_SUCCEEDED(svcArbitrateUnlock(&mutex)) && valid;
    svcExitThread();
}

static bool ExerciseThreads(u64 main_id, u64 previous_id) {
    worker_finished = false;
    mutex = main_thread;
    s32 index = -1;
    if (R_FAILED(svcCreateThread(&worker_thread, Worker, &worker_finished, stack + sizeof(stack), 44, -2)) ||
        svcWaitSynchronization(&index, &worker_thread, 1, 0) != kTimeout ||
        R_FAILED(svcStartThread(worker_thread))) {
        return false;
    }

    // On a single host thread, only dispatch preemption lets the worker set the waiters bit.
    u32 observed = 0;
    for (unsigned i = 0; i < 1000000 && observed != (main_thread | kMutexWaiters); ++i) {
        observed = __atomic_load_n(&mutex, __ATOMIC_ACQUIRE);
    }
    if (observed != (main_thread | kMutexWaiters) ||
        R_FAILED(svcWaitProcessWideKeyAtomic(&mutex, &condition, main_thread, 1000000000)) || mutex != main_thread ||
        R_FAILED(svcWaitSynchronization(&index, &worker_thread, 1, UINT64_MAX)) || index != 0 || !worker_finished ||
        worker_id == main_id || worker_id == previous_id || worker_tlr == armGetTls()) {
        return false;
    }

    // A timeout on the raw SVC leaves the mutex released.
    return svcWaitProcessWideKeyAtomic(&mutex, &condition, main_thread, 1000) == kTimeout && mutex == 0 &&
           R_SUCCEEDED(svcCloseHandle(worker_thread));
}

int main(void) {
    main_thread = envGetMainThreadHandle();
    u64 main_id = 0;
    DEBUG("Biwa libnx threads main");
    if (R_FAILED(svcGetThreadId(&main_id, main_thread)) || !ExerciseThreads(main_id, 0) ||
        !ExerciseThreads(main_id, worker_id)) {
        DEBUG("Biwa libnx threads probe failed");
        return 1;
    }
    FsFileSystem fs;
    const Result result = fsOpenFileSystem(&fs, FsFileSystemType_ApplicationPackage, "/unmounted.nsp");
    if (R_SUCCEEDED(result)) {
        fsFsClose(&fs);
    } else if (result != MAKERESULT(2, 1002)) {
        DEBUG("Biwa libnx filesystem path request failed");
        return 1;
    }
    DEBUG("Biwa libnx threads probe passed");
    return 0;
}
