// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "biwa/core/error.h"

namespace biwa::runtime {

enum class GuestAccess : unsigned {
    kNone = 0,
    kRead = 1,
    kWrite = 2,
    kExecute = 4,
};

constexpr GuestAccess operator|(GuestAccess left, GuestAccess right) {
    return static_cast<GuestAccess>(static_cast<unsigned>(left) | static_cast<unsigned>(right));
}

// One guest thread. All accesses use a virtual guest address and stay within a mapping.
class GuestMemory {
   public:
    Status Map(std::uint64_t address, std::uint64_t size, GuestAccess access, std::span<const std::byte> initial = {});
    [[nodiscard]] bool Read(std::uint64_t address, std::span<std::byte> out) const;
    [[nodiscard]] bool Write(std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool CanAccess(std::uint64_t address, std::size_t size, GuestAccess access) const;
    [[nodiscard]] bool Fetch(std::uint64_t pc, std::uint32_t& word) const;

   private:
    struct Region {
        std::uint64_t end;
        GuestAccess access;
        std::vector<std::byte> bytes;
    };
    using Regions = std::map<std::uint64_t, Region>;
    [[nodiscard]] Regions::const_iterator Find(std::uint64_t address, std::size_t size, GuestAccess access) const;

    Regions regions_;
};

}  // namespace biwa::runtime
