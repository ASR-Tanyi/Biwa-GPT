// SPDX-License-Identifier: GPL-3.0-or-later

#include <switch.h>

size_t __nx_heap_size = 0x400000;
u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

#define DEBUG(message) svcOutputDebugString(message "\n", sizeof(message))

enum { kWaiters = 0x40000000, kTimeout = 0xea01, kWorkers = 4, kIterations = 400 };
static const u64 kDeadline = 5000000000;
static _Alignas(4096) u8 stacks[kWorkers][0x4000];
static _Alignas(64) volatile u32 exclusive_total;
static _Alignas(64) volatile u32 stress_mutex;
static _Alignas(64) volatile u32 cross_thread_word;
static _Alignas(64) volatile u32 exclusive_phase;
static volatile u32 gate, condition, prepared, awakened, failed, release_owner;
static u32 locked_total;
static unsigned order[kWorkers];

typedef struct Worker {
    Handle handle;
    unsigned index;
    u64 id;
    void* tlr;
} Worker;

static Handle TlrHandle(void) {
    return *(const Handle*)((const u8*)armGetTls() + 0x110);
}

static u32 Load(const volatile u32* word) {
    return __atomic_load_n(word, __ATOMIC_ACQUIRE);
}

static void Store(volatile u32* word, u32 value) {
    __atomic_store_n(word, value, __ATOMIC_RELEASE);
}

static u32 LoadExclusive(volatile u32* word) {
    u32 value;
    __asm__ volatile("ldaxr %w0, %1" : "=&r"(value) : "Q"(*word) : "memory");
    return value;
}

static u32 StoreExclusive(volatile u32* word, u32 value) {
    u32 status;
    __asm__ volatile("stlxr %w0, %w1, %2" : "=&r"(status) : "r"(value), "Q"(*word) : "memory");
    return status;
}

static bool Lock(volatile u32* word, Handle tag) {
    for (;;) {
        const u32 owner = LoadExclusive(word);
        if (owner == 0) {
            if (StoreExclusive(word, tag) == 0) {
                return true;
            }
            continue;
        }
        if ((owner & kWaiters) == 0 && StoreExclusive(word, owner | kWaiters) != 0) {
            continue;
        }
        if (R_FAILED(svcArbitrateLock(owner & ~kWaiters, (u32*)word, tag))) {
            return false;
        }
        if ((Load(word) & ~kWaiters) == tag) {
            return true;
        }
    }
}

static bool Unlock(volatile u32* word, Handle tag) {
    for (;;) {
        const u32 owner = LoadExclusive(word);
        if (owner != tag) {
            __asm__ volatile("clrex" ::: "memory");
            return owner == (tag | kWaiters) && R_SUCCEEDED(svcArbitrateUnlock((u32*)word));
        }
        if (StoreExclusive(word, 0) == 0) {
            return true;
        }
    }
}

static bool Await(volatile u32* word, u32 value) {
    for (unsigned attempt = 0; attempt < 3000; ++attempt) {
        if (Load(word) == value) {
            return true;
        }
        svcSleepThread(1000000);
    }
    return false;
}

static bool Join(Handle handle) {
    s32 index = -1;
    return R_SUCCEEDED(svcWaitSynchronization(&index, &handle, 1, kDeadline)) && index == 0 &&
           R_SUCCEEDED(svcCloseHandle(handle));
}

static void ExclusiveWriter(void* arg) {
    (void)arg;
    if (Await(&exclusive_phase, 1)) {
        // An ordinary same-value STR must invalidate the other CPU's reservation, even in Fastmem.
        cross_thread_word = 42;
        Store(&exclusive_phase, 2);
    }
    svcExitThread();
}

static bool CheckCrossThreadExclusive(void) {
    cross_thread_word = 42;
    Store(&exclusive_phase, 0);
    Handle worker;
    if (R_FAILED(svcCreateThread(&worker, ExclusiveWriter, NULL, stacks[0] + sizeof(stacks[0]), 44, -2)) ||
        R_FAILED(svcStartThread(worker))) {
        return false;
    }
    u32 before, status;
    __asm__ volatile("ldxr %w0, %1" : "=&r"(before) : "Q"(cross_thread_word) : "memory");
    Store(&exclusive_phase, 1);
    // Keep the local monitor live. Even a successful SVC would clear it.
    unsigned attempts = 0;
    while (Load(&exclusive_phase) != 2 && ++attempts < 2000000) {
    }
    __asm__ volatile("stxr %w0, %w1, %2" : "=&r"(status) : "r"(43u), "Q"(cross_thread_word) : "memory");
    return attempts < 2000000 && before == 42 && status == 1 && Load(&cross_thread_word) == 42 && Join(worker);
}

static void Contender(void* arg) {
    Worker* worker = arg;
    const Handle tag = TlrHandle();
    u8* tlr = armGetTls();
    worker->tlr = tlr;
    if (tag != worker->handle || tlr[0x100] != 0 ||
        R_FAILED(svcGetThreadId(&worker->id, CUR_THREAD_HANDLE)) || !Lock(&gate, tag)) {
        Store(&failed, 1);
        svcExitThread();
    }
    tlr[0x100] = 1;
    Store(&prepared, Load(&prepared) + 1);
    const Result result = svcWaitProcessWideKeyAtomic((u32*)&gate, (u32*)&condition, tag, kDeadline);
    if (R_FAILED(result) || (Load(&gate) & ~kWaiters) != tag) {
        Store(&failed, 1);
        svcExitThread();
    }
    const u32 position = Load(&awakened);
    order[position] = worker->index;
    Store(&awakened, position + 1);
    if (!Unlock(&gate, tag)) {
        Store(&failed, 1);
        svcExitThread();
    }

    for (unsigned i = 0; i < kIterations; ++i) {
        if (!Lock(&stress_mutex, tag)) {
            Store(&failed, 1);
            svcExitThread();
        }
        ++locked_total;
        if (!Unlock(&stress_mutex, tag)) {
            Store(&failed, 1);
            svcExitThread();
        }
        u32 value;
        do {
            value = LoadExclusive(&exclusive_total);
        } while (StoreExclusive(&exclusive_total, value + 1) != 0);
    }
    svcExitThread();
}

static bool Stress(Handle tag, s32 broadcast) {
    static const s32 priorities[kWorkers] = {44, 38, 38, 49};
    static const unsigned expected_order[kWorkers] = {1, 2, 0, 3};
    Worker workers[kWorkers] = {0};
    gate = condition = prepared = awakened = failed = stress_mutex = exclusive_total = locked_total = 0;
    for (unsigned i = 0; i < kWorkers; ++i) {
        Worker* worker = &workers[i];
        worker->index = i;
        if (R_FAILED(svcCreateThread(&worker->handle, Contender, worker, stacks[i] + sizeof(stacks[i]), priorities[i], -2)) ||
            R_FAILED(svcStartThread(worker->handle)) || !Await(&prepared, i + 1) ||
            !Lock(&gate, tag) || !Unlock(&gate, tag)) {
            return false;
        }
    }
    if (!Lock(&gate, tag) || Load(&condition) != 1) {
        return false;
    }
    svcSignalProcessWideKey((u32*)&condition, 1);
    if (Load(&gate) != (tag | kWaiters) || Load(&awakened) != 0 || Load(&condition) != 1 ||
        !Unlock(&gate, tag) || !Await(&awakened, 1) || !Lock(&gate, tag) ||
        Load(&awakened) != 1 || order[0] != expected_order[0]) {
        return false;
    }
    svcSignalProcessWideKey((u32*)&condition, broadcast);
    if (Load(&gate) != (tag | kWaiters) || Load(&condition) != 0 || !Unlock(&gate, tag)) {
        return false;
    }
    for (unsigned i = 0; i < kWorkers; ++i) {
        if (!Join(workers[i].handle) || workers[i].tlr == armGetTls() || workers[i].id == 0) {
            return false;
        }
        for (unsigned j = 0; j < i; ++j) {
            if (workers[i].id == workers[j].id || workers[i].tlr == workers[j].tlr) {
                return false;
            }
        }
    }
    for (unsigned i = 0; i < kWorkers; ++i) {
        if (order[i] != expected_order[i]) {
            return false;
        }
    }
    return Load(&failed) == 0 && Load(&awakened) == kWorkers &&
           locked_total == kWorkers * kIterations && Load(&exclusive_total) == kWorkers * kIterations;
}

static void TimeoutOwner(void* arg) {
    (void)arg;
    const Handle tag = TlrHandle();
    if (!Lock(&gate, tag)) {
        Store(&failed, 1);
        svcExitThread();
    }
    const bool released = Await(&release_owner, 1);
    if (!Unlock(&gate, tag) || !released) {
        Store(&failed, 1);
    }
    svcExitThread();
}

static bool CheckTimeout(Handle tag) {
    // The stale arbitration request must return success with the mutex still unowned.
    if (R_FAILED(svcArbitrateLock(tag, (u32*)&gate, tag)) || Load(&gate) != 0 ||
        R_SUCCEEDED(svcArbitrateLock(tag, (u32*)((u8*)&gate + 1), tag)) || !Lock(&gate, tag)) {
        return false;
    }
    if (svcWaitProcessWideKeyAtomic((u32*)&gate, (u32*)&condition, tag, 0) != kTimeout ||
        Load(&gate) != 0 || Load(&condition) != 0 || !Lock(&gate, tag)) {
        return false;
    }

    Handle owner;
    if (R_FAILED(svcCreateThread(&owner, TimeoutOwner, NULL, stacks[0] + sizeof(stacks[0]), 44, -2)) ||
        R_FAILED(svcStartThread(owner)) || !Await(&gate, tag | kWaiters)) {
        return false;
    }
    const Result result = svcWaitProcessWideKeyAtomic((u32*)&gate, (u32*)&condition, tag, 1000000);
    const bool timed_out = result == kTimeout && Load(&gate) == owner && Load(&condition) == 0;
    Store(&release_owner, 1);
    if (!Join(owner) || !timed_out || Load(&failed) != 0) {
        return false;
    }

    CondVar cv;
    Mutex mutex;
    condvarInit(&cv);
    mutexInit(&mutex);
    mutexLock(&mutex);
    const bool libnx_relocked = condvarWaitTimeout(&cv, &mutex, 0) == kTimeout && mutex == tag && cv == 0;
    mutexUnlock(&mutex);
    return libnx_relocked && mutex == 0;
}

int main(void) {
    DEBUG("Biwa libnx threads main");
    const Handle tag = TlrHandle();
    if (tag != envGetMainThreadHandle() || !CheckCrossThreadExclusive()) {
        DEBUG("Biwa libnx cross-thread exclusive probe failed");
        return 1;
    }
    if (!Stress(tag, -1) || !Stress(tag, 0)) {
        DEBUG("Biwa libnx mutex handoff and condition stress failed");
        return 1;
    }
    if (!CheckTimeout(tag)) {
        DEBUG("Biwa libnx condition timeout probe failed");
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
