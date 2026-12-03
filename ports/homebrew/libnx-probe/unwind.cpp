// SPDX-License-Identifier: GPL-3.0-or-later

#include <csetjmp>

#include <switch.h>

extern "C" {
size_t __nx_heap_size = 0x400000;
u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;
}

// Biwa binds this guest address to a stack check. It has no effect on the console.
extern "C" [[gnu::noipa]] void biwa_unwind_checkpoint(unsigned group) {
    asm volatile("" : : "r"(group) : "memory");
}

namespace {

std::jmp_buf resume;
unsigned cleaned = 0;

struct Cleanup {
    ~Cleanup() { ++cleaned; }
};

[[gnu::noinline]] void Raise(unsigned value) {
    const Cleanup guard;
    throw value;
}

[[gnu::noinline]] void ThrowMiddleOne(unsigned value) { Raise(value); }
[[gnu::noinline]] void ThrowMiddleTwo(unsigned value) { ThrowMiddleOne(value); }

[[gnu::noinline]] bool Catch(unsigned value) {
    try {
        ThrowMiddleTwo(value);
    } catch (unsigned caught) {
        return caught == value;
    }
    return false;
}

[[gnu::noinline]] void JumpMiddleOne(int value) { std::longjmp(resume, value); }
[[gnu::noinline]] void JumpMiddleTwo(int value) { JumpMiddleOne(value); }

[[gnu::noinline]] bool Jump(int value) {
    const int result = setjmp(resume);
    if (result == 0) {
        JumpMiddleTwo(value);
        return false;
    }
    return result == value;
}

template <size_t N>
void Debug(const char (&message)[N]) {
    svcOutputDebugString(message, N - 1);
}

}  // namespace

int main() {
    Debug("Biwa libnx unwind main\n");
    for (unsigned value = 1; value <= 256; ++value) {
        if (!Catch(value) || cleaned != value) {
            Debug("Biwa libnx throw or cleanup failed\n");
            return 1;
        }
        biwa_unwind_checkpoint(0);
    }
    Debug("Biwa libnx throw loop passed\n");
    for (int value = 1; value <= 256; ++value) {
        if (!Jump(value)) {
            Debug("Biwa libnx longjmp failed\n");
            return 1;
        }
        biwa_unwind_checkpoint(1);
    }
    Debug("Biwa libnx unwind probe passed\n");
    return 0;
}
