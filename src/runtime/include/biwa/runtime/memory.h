// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "biwa/core/error.h"
#include "biwa/runtime/module.h"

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

enum class GuestMemoryType : std::uint32_t {
    kUnmapped = 0,
    kNormal = 2,
    kCode = 3,
    kCodeData = 4,
    kHeap = 5,
    kShared = 6,
    kStack = 0xb,
    kThreadLocal = 0xc,
    kReserved = 0x10,
};

struct GuestMapping {
    std::uint64_t address;
    std::uint64_t size;
    GuestAccess access;
    GuestMemoryType type;
    std::uint32_t attributes = 0;
};

inline constexpr std::uint32_t kPermissionLocked = 0x10;
enum class GuestProtectionResult { kOk, kInvalidRange, kOutOfMemory };

// All accesses use a virtual guest address and stay within a mapping. The scheduler serializes guest threads.
class GuestMemory {
   public:
    GuestMemory() = default;
    explicit GuestMemory(std::uint64_t address_limit) : address_limit_(address_limit) {}

    Status ReserveFastmem();
    [[nodiscard]] BiwaFastmem* Fastmem() { return window_ ? &fastmem_ : nullptr; }
    [[nodiscard]] bool CacheFastmem(std::uint64_t address, std::size_t size, bool writable);
    Status Map(std::uint64_t address, std::uint64_t size, GuestAccess access, std::span<const std::byte> initial = {},
               GuestMemoryType type = GuestMemoryType::kNormal);
    [[nodiscard]] bool Unmap(std::uint64_t address, std::uint64_t size, GuestMemoryType type);
    Status ReserveHeap(std::uint64_t address, std::uint64_t capacity);
    [[nodiscard]] std::optional<std::uint64_t> ResizeHeap(std::uint64_t size);
    [[nodiscard]] GuestProtectionResult UpdateCodeDataProtection(
        std::uint64_t address, std::size_t size, std::optional<GuestAccess> access, bool lock);
    [[nodiscard]] GuestMapping Query(std::uint64_t address) const;
    [[nodiscard]] std::uint64_t AccessibleBytes() const;
    [[nodiscard]] bool Read(std::uint64_t address, std::span<std::byte> out) const;
    [[nodiscard]] bool Write(std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool ReadExclusive(std::uint64_t address, std::span<std::byte> out);
    [[nodiscard]] bool WriteExclusive(std::uint64_t address, std::span<const std::byte> data, bool& stored);
    void ClearExclusive() { fastmem_.reservation.end = 0; }
    [[nodiscard]] bool CanAccess(std::uint64_t address, std::size_t size, GuestAccess access) const;
    [[nodiscard]] bool Fetch(std::uint64_t pc, std::uint32_t& word) const;

   private:
    struct Region {
        std::uint64_t end;
        GuestAccess access;
        GuestMemoryType type;
        std::vector<std::byte> bytes;
        std::uint32_t attributes = 0;
        bool backed = true;
    };
    using Regions = std::map<std::uint64_t, Region>;
    [[nodiscard]] Regions::const_iterator Find(std::uint64_t address, std::size_t size, GuestAccess access) const;
    [[nodiscard]] bool ContainsRange(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool OverlapsMappings(std::uint64_t begin, std::uint64_t end) const;
    [[nodiscard]] const std::byte* Backing(Regions::const_iterator region) const;
    [[nodiscard]] bool Commit(std::uint64_t begin, std::uint64_t end);
    void DiscardPages(std::uint64_t begin, std::uint64_t end);
    void ClearFastmemCache();

    struct WindowDeleter {
        std::uint64_t size = 0;
        void operator()(std::uint8_t* base) const;
    };

    struct Heap {
        std::uint64_t address;
        std::uint64_t end;
    };

    Regions regions_;
    std::optional<Heap> heap_;
    std::uint64_t address_limit_ = 0;  // Exclusive upper bound. Zero represents the full 64-bit range.
    std::unique_ptr<std::uint8_t[], WindowDeleter> window_{nullptr, {}};
    BiwaFastmem fastmem_{};
};

}  // namespace biwa::runtime
