// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdlib.h>
#include <string.h>

#include <switch.h>

size_t __nx_heap_size = 0x200000;
u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

extern const char __relro_start[];
static unsigned constructors;

__attribute__((constructor)) static void constructed(void) {
    ++constructors;
}

static bool check_boot(void) {
    u64 program_id, thread_id, time;
    MemoryInfo info;
    u32 page_info;
    return constructors == 1 &&
           R_SUCCEEDED(svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0)) &&
           program_id == UINT64_C(0x42) &&
           R_SUCCEEDED(svcGetThreadId(&thread_id, envGetMainThreadHandle())) && thread_id != 0 &&
           R_SUCCEEDED(svcQueryMemory(&info, &page_info, (u64)__relro_start)) &&
           info.perm == Perm_R && (info.attr & MemAttr_IsPermissionLocked) != 0 &&
           R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &time)) && time != 0;
}

static bool check_libc(void) {
    static const char input[] =
        "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
        "The probe checks each byte copied by newlib into the guest heap."
        "Libnx initialized the process before the CRT called main.";
    char* buffer = malloc(sizeof(input));
    if (buffer == NULL) {
        return false;
    }
    MemoryInfo info;
    u32 page_info;
    bool ok = R_SUCCEEDED(svcQueryMemory(&info, &page_info, (u64)buffer)) &&
              info.type == MemType_Heap && info.perm == Perm_Rw;
    const volatile char* observed = buffer;
    memset(buffer, 'Z', sizeof(input));
    for (size_t i = 0; i < sizeof(input); ++i) {
        ok &= observed[i] == 'Z';
    }
    memcpy(buffer, input, sizeof(input));
    for (size_t i = 0; i < sizeof(input); ++i) {
        ok &= observed[i] == input[i];
    }
    free(buffer);
    return ok;
}

static bool check_settings(void) {
    if (R_FAILED(setInitialize())) {
        return false;
    }
    u64 language;
    const Result rc = setGetSystemLanguage(&language);
    setExit();
    return R_SUCCEEDED(rc) && language == UINT64_C(0x53552d6e65);  // en-US
}

int main(void) {
    static const char passed[] = "Biwa standard libnx probe passed\n";
    static const char failed[] = "Biwa standard libnx probe failed\n";
    if (check_boot() && check_libc() && check_settings()) {
        (void)svcOutputDebugString(passed, sizeof(passed) - 1);
        return EXIT_SUCCESS;
    }
    (void)svcOutputDebugString(failed, sizeof(failed) - 1);
    return EXIT_FAILURE;
}
