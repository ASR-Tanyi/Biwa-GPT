// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string_view>
#include "biwa/a64/cpu.h"

namespace biwa::runtime {
class FaultHistory {
    struct Entry {
        uint64_t seq, ticks, tlr, pc, lr, a, b, c, d;
        char name[32];
    };
    struct Ring {
        std::array<Entry, 256> entries{};
        size_t cursor = 0;
    };
    std::array<Ring, 6> rings_{};
    std::mutex mutex_;
    uint64_t serial_ = 0;
public:
    enum Kind { Svc, Ipc, Audio, Media, Wake, Movie };
    static inline thread_local FaultHistory* current = nullptr;
    struct Scope {
        FaultHistory* previous = current;
        explicit Scope(FaultHistory* history) { current = history; }
        ~Scope() { current = previous; }
    };
    static void Add(Kind kind, std::string_view name, const BiwaCpu& cpu,
                    uint64_t a=0, uint64_t b=0, uint64_t c=0, uint64_t d=0) {
        if (!current) return;
        std::lock_guard guard(current->mutex_);
        auto& ring = current->rings_[kind];
        auto& e = ring.entries[ring.cursor++ % ring.entries.size()];
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        e = {++current->serial_, uint64_t(us), cpu.tpidrro_el0, cpu.pc, cpu.x[30], a,b,c,d,{}};
        std::copy_n(name.begin(), std::min(name.size(), sizeof e.name - 1), e.name);
    }
    void Dump(const BiwaCpu& cpu) {
        std::lock_guard guard(mutex_);
        std::fputs(std::format("Fault registers tlr={:x} pc={:x} sp={:x} nzcv={:x}\n",
            cpu.tpidrro_el0,cpu.pc,cpu.sp,cpu.nzcv).c_str(),stderr);
        for (unsigned i=0;i<31;++i) std::fputs(std::format("x{}={:x}{}",i,cpu.x[i],i%4==3?'\n':' ').c_str(),stderr);
        std::fputs("\nHistory seq us service tlr pc lr arg0 arg1 arg2 arg3\n",stderr);
        for (auto& ring : rings_) {
            for (auto i=ring.cursor-std::min(ring.cursor,ring.entries.size()); i<ring.cursor; ++i) {
                auto& e=ring.entries[i%ring.entries.size()];
                std::fputs(std::format("{} {} {} {:x} {:x} {:x} {:x} {:x} {:x} {:x}\n",e.seq,e.ticks,e.name,
                    e.tlr,e.pc,e.lr,e.a,e.b,e.c,e.d).c_str(),stderr);
            }
        }
    }
};
}
