// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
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

inline constexpr std::uint32_t kIsBorrowed = 1;
inline constexpr std::uint32_t kUncached = 8;
inline constexpr std::uint32_t kPermissionLocked = 0x10;
enum class GuestProtectionResult { kOk, kInvalidRange, kOutOfMemory };
enum class GuestPhysicalResult { kOk, kInvalidRange, kLimitReached, kOutOfMemory };

// Enable concurrency before publishing the address space to workers.
class GuestMemory {
   public:
    GuestMemory() = default;
    explicit GuestMemory(std::uint64_t address_limit) : address_limit_(address_limit) {}

    Status ReserveFastmem();
    void EnableConcurrency();
    [[nodiscard]] BiwaFastmem* Fastmem() { return window_ ? &fastmem_ : nullptr; }
    void EnterFastmem();
    void LeaveFastmem(std::uint64_t address, std::size_t written);
    // A concurrent miss is resolved with the lock already held by EnterFastmem.
    [[nodiscard]] bool CacheFastmem(std::uint64_t address, std::size_t size, bool writable);
    Status Map(std::uint64_t address, std::uint64_t size, GuestAccess access, std::span<const std::byte> initial = {},
               GuestMemoryType type = GuestMemoryType::kNormal);
    [[nodiscard]] bool Unmap(std::uint64_t address, std::uint64_t size, GuestMemoryType type);
    Status ReserveHeap(std::uint64_t address, std::uint64_t capacity);
    [[nodiscard]] std::optional<std::uint64_t> ResizeHeap(std::uint64_t size);
    Status ReserveAlias(std::uint64_t address, std::uint64_t capacity);
    [[nodiscard]] GuestPhysicalResult MapPhysical(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] GuestPhysicalResult UnmapPhysical(std::uint64_t address, std::uint64_t size);
    [[nodiscard]] GuestProtectionResult SetHeapUncached(std::uint64_t address, std::size_t size, bool enabled);
    [[nodiscard]] GuestProtectionResult UpdateCodeDataProtection(
        std::uint64_t address, std::size_t size, std::optional<GuestAccess> access, bool lock);
    [[nodiscard]] GuestProtectionResult MapStack(std::uint64_t destination, std::uint64_t source, std::size_t size);
    [[nodiscard]] bool UnmapStack(std::uint64_t destination, std::uint64_t source, std::size_t size);
    [[nodiscard]] GuestMapping Query(std::uint64_t address) const;
    [[nodiscard]] std::uint64_t AccessibleBytes() const;
    [[nodiscard]] bool Read(std::uint64_t address, std::span<std::byte> out) const;
    [[nodiscard]] bool Write(std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool PublishShared(std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool ReadOrdered(std::uint64_t address, std::span<std::byte> out) const;
    [[nodiscard]] bool WriteOrdered(std::uint64_t address, std::span<const std::byte> data);
    [[nodiscard]] bool ReadExclusive(std::uint64_t address, std::span<std::byte> out, const BiwaCpu* owner = nullptr);
    [[nodiscard]] bool WriteExclusive(std::uint64_t address, std::span<const std::byte> data, bool& stored,
                                      const BiwaCpu* owner = nullptr);
    void ClearExclusive(const BiwaCpu* owner = nullptr);
    [[nodiscard]] std::optional<std::uint32_t> ReadSyncWord(std::uint64_t address) const;
    [[nodiscard]] bool WriteSyncWord(std::uint64_t address, std::uint32_t value);
    [[nodiscard]] std::optional<bool> CompareExchangeSyncWord(std::uint64_t address, std::uint32_t& expected,
                                                              std::uint32_t value);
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
        bool stack_alias = false;
        bool physical = false;
    };
    using Regions = std::map<std::uint64_t, Region>;
    Status MapLocked(std::uint64_t address, std::uint64_t size, GuestAccess access,
                     std::span<const std::byte> initial, GuestMemoryType type);
    void UnmapLocked(Regions::iterator region);
    [[nodiscard]] Regions::const_iterator Find(std::uint64_t address, std::size_t size, GuestAccess access) const;
    [[nodiscard]] Regions::const_iterator FindPhysicalEnd(Regions::const_iterator first, std::uint64_t address,
                                                         std::size_t size, GuestAccess access) const;
    [[nodiscard]] GuestMapping VisibleMapping(Regions::const_iterator region, std::uint64_t address) const;
    [[nodiscard]] bool ContainsRange(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] bool OverlapsMappings(std::uint64_t begin, std::uint64_t end) const;
    [[nodiscard]] bool InAliasRange(std::uint64_t address, std::uint64_t size) const;
    [[nodiscard]] std::uint64_t HeapSize() const;
    [[nodiscard]] const std::byte* Backing(Regions::const_iterator region) const;
    [[nodiscard]] const std::byte* AtomicBacking(std::uint64_t address, std::size_t size, GuestAccess access) const;
    [[nodiscard]] std::unique_lock<std::mutex> Lock() const;
    void InvalidateReservations(std::uint64_t address, std::size_t size);
    [[nodiscard]] bool Commit(std::uint64_t begin, std::uint64_t end);
    void DiscardPages(std::uint64_t begin, std::uint64_t end);
    void ClearFastmemCache();

    struct WindowDeleter {
        std::uint64_t size = 0;
        void operator()(std::uint8_t* base) const;
    };

    struct Range {
        std::uint64_t address;
        std::uint64_t end;
    };

    // Sorted, disjoint guest cache-policy ranges. Both memory backends are coherent.
    std::vector<Range> uncached_;
    [[nodiscard]] bool ChangeCachePolicy(std::uint64_t start, std::uint64_t end, bool uncached);
    Regions regions_;
    struct StackAlias {
        std::uint64_t source_end;
        std::uint64_t destination;
    };
    std::map<std::uint64_t, StackAlias> stack_aliases_;  // keyed by the borrowed source address
    std::optional<Range> heap_;
    std::optional<Range> alias_;
    std::uint64_t physical_bytes_ = 0;
    std::uint64_t address_limit_ = 0;  // Exclusive upper bound. Zero represents the full 64-bit range.
    std::unique_ptr<std::uint8_t[], WindowDeleter> window_{nullptr, {}};
    BiwaFastmem fastmem_{};
    struct Reservation {
        std::uint64_t address;
        std::size_t size;
        std::array<std::uint64_t, 2> bits;
    };
    std::array<std::uint64_t, 2> serial_expected_{};
    std::map<const BiwaCpu*, Reservation> reservations_;
    std::unique_ptr<std::mutex> mutex_;
};

}  // namespace biwa::runtime
