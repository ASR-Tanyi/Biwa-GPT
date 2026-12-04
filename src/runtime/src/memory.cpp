// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/memory.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace biwa::runtime {
namespace {

constexpr std::uint64_t kPageSize = 4096;

std::uint64_t PageDown(std::uint64_t address) { return address & ~(kPageSize - 1); }
std::uint64_t PageUp(std::uint64_t address) { return PageDown(address + kPageSize - 1); }

}  // namespace

void GuestMemory::WindowDeleter::operator()(std::uint8_t* base) const {
#ifdef _WIN32
    VirtualFree(base, 0, MEM_RELEASE);
#else
    munmap(base, size);
#endif
}

Status GuestMemory::ReserveFastmem() {
    if (window_ || !regions_.empty() || heap_ || address_limit_ == 0 || address_limit_ % kPageSize != 0 ||
        address_limit_ > std::numeric_limits<std::size_t>::max()) {
        return Fail(Errc::kInvalidArgument, "Fastmem needs an empty, bounded page-aligned address space");
    }
#ifdef _WIN32
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const auto host_page_size = info.dwPageSize;
#else
    const auto host_page_size = sysconf(_SC_PAGESIZE);
#endif
    if (host_page_size != kPageSize) {
        return Fail(Errc::kUnsupported, "Fastmem needs 4 KiB host pages");
    }
#ifdef _WIN32
    auto* base = VirtualAlloc(nullptr, address_limit_, MEM_RESERVE, PAGE_NOACCESS);
#else
    auto* base = mmap(nullptr, address_limit_, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        base = nullptr;
    }
#endif
    if (!base) {
        return Failf(Errc::kIo, "could not reserve the {:#x}-byte Fastmem window", address_limit_);
    }
    window_ = decltype(window_)(static_cast<std::uint8_t*>(base), {address_limit_});
    fastmem_.base = window_.get();
    return {};
}

bool GuestMemory::Commit(std::uint64_t begin, std::uint64_t end) {
    const auto page = PageDown(begin);
    const auto size = PageUp(end) - page;
    // Guest permissions stay in the map because adjacent NSO segments can share a host page.
#ifdef _WIN32
    return VirtualAlloc(window_.get() + page, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    return mprotect(window_.get() + page, size, PROT_READ | PROT_WRITE) == 0;
#endif
}

void GuestMemory::DiscardPages(std::uint64_t begin, std::uint64_t end) {
    if (begin >= end) {
        return;
    }
    auto* const page = window_.get() + begin;
    const auto size = end - begin;
#ifdef _WIN32
    if (VirtualFree(page, size, MEM_DECOMMIT)) {
        return;
    }
#else
    if (madvise(page, size, MADV_DONTNEED) == 0) {
        mprotect(page, size, PROT_NONE);
        return;
    }
#endif
    // A subsequent heap grow still has to expose zeroes if the OS could not discard the pages.
    std::memset(page, 0, size);
}

void GuestMemory::ClearFastmemCache() {
    fastmem_.readable = {};
    fastmem_.writable = {};
}

bool GuestMemory::ContainsRange(std::uint64_t address, std::uint64_t size) const {
    return size <= UINT64_MAX - address && (address_limit_ == 0 || address + size <= address_limit_);
}

bool GuestMemory::OverlapsMappings(std::uint64_t begin, std::uint64_t end) const {
    const auto next = regions_.lower_bound(begin);
    return (next != regions_.end() && end > next->first) ||
           (next != regions_.begin() && std::prev(next)->second.end > begin);
}

Status GuestMemory::Map(std::uint64_t address, std::uint64_t size, GuestAccess access,
                        std::span<const std::byte> initial, GuestMemoryType type) {
    if (size == 0 || !ContainsRange(address, size) || size > std::vector<std::byte>{}.max_size() ||
        initial.size() > size) {
        return Failf(Errc::kInvalidArgument, "invalid mapping of {:#x} bytes at {:#x}", size, address);
    }
    const auto end = address + size;
    if (OverlapsMappings(address, end) || (heap_ && address < heap_->end && heap_->address < end)) {
        return Failf(Errc::kInvalidArgument, "overlapping mapping at {:#x}", address);
    }
    const bool backed = type != GuestMemoryType::kReserved || access != GuestAccess::kNone || !initial.empty();
    Region region{.end = end, .access = access, .type = type, .backed = backed};
    try {
        if (backed && !window_) {
            region.bytes.resize(static_cast<std::size_t>(size));
            std::ranges::copy(initial, region.bytes.begin());
        }
        regions_.emplace(address, std::move(region));
    } catch (const std::bad_alloc&) {
        return Fail(Errc::kIo, "could not allocate the guest mapping");
    }
    if (backed && window_) {
        if (!Commit(address, end)) {
            regions_.erase(address);
            return Fail(Errc::kIo, "could not commit the Fastmem mapping");
        }
        auto* const bytes = window_.get() + address;
        if (!initial.empty()) {
            std::memcpy(bytes, initial.data(), initial.size());
        }
        std::memset(bytes + initial.size(), 0, size - initial.size());
    }
    return {};
}

bool GuestMemory::Unmap(std::uint64_t address, std::uint64_t size, GuestMemoryType type) {
    const auto region = regions_.find(address);
    if (region == regions_.end() || region->second.type != type || region->second.end - address != size) {
        return false;
    }
    biwa_invalidate_reservation(&fastmem_.reservation, address, size);
    ClearFastmemCache();
    if (window_ && region->second.backed) {
        const auto end = address + size;
        const auto first_page = std::min(end, PageUp(address));
        const auto after_pages = std::max(first_page, PageDown(end));
        // Preserve neighboring regions sharing the ends of this span.
        std::memset(window_.get() + address, 0, first_page - address);
        DiscardPages(first_page, after_pages);
        std::memset(window_.get() + after_pages, 0, end - after_pages);
    }
    regions_.erase(region);
    return true;
}

Status GuestMemory::ReserveHeap(std::uint64_t address, std::uint64_t capacity) {
    if (heap_ || capacity == 0 || !ContainsRange(address, capacity) ||
        (window_ && (address % kPageSize != 0 || capacity % kPageSize != 0)) ||
        capacity > std::vector<std::byte>{}.max_size() || OverlapsMappings(address, address + capacity)) {
        return Failf(Errc::kInvalidArgument, "cannot reserve a {:#x}-byte heap at {:#x}", capacity, address);
    }
    heap_.emplace(address, address + capacity);
    return {};
}

std::optional<std::uint64_t> GuestMemory::ResizeHeap(std::uint64_t size) {
    if (!heap_ || size > heap_->end - heap_->address) {
        return std::nullopt;
    }
    const auto base = heap_->address;
    auto region = regions_.find(base);
    const auto old_end = region == regions_.end() ? base : region->second.end;
    const auto new_end = base + size;
    if (old_end == new_end) {
        return base;
    }
    const bool inserted = region == regions_.end();
    try {
        if (inserted) {
            region = regions_.emplace(base, Region{.end = base, .access = GuestAccess::kRead | GuestAccess::kWrite,
                                                  .type = GuestMemoryType::kHeap}).first;
        }
        if (!window_) {
            region->second.bytes.resize(static_cast<std::size_t>(size));
        } else if (new_end > old_end) {
            if (!Commit(old_end, new_end)) {
                if (inserted) {
                    regions_.erase(region);
                }
                return std::nullopt;
            }
            // If the old end was not page-aligned, a shrink could have left bytes on that page.
            std::memset(window_.get() + old_end, 0, std::min(new_end, PageUp(old_end)) - old_end);
        }
    } catch (const std::bad_alloc&) {
        if (inserted && region != regions_.end()) {
            regions_.erase(region);
        }
        return std::nullopt;
    }
    if (size == 0) {
        regions_.erase(region);
    } else {
        region->second.end = new_end;
    }
    if (new_end < old_end) {
        biwa_invalidate_reservation(&fastmem_.reservation, new_end, old_end - new_end);
        ClearFastmemCache();
        if (window_) {
            DiscardPages(PageUp(new_end), PageUp(old_end));
        }
    }
    return base;
}

GuestProtectionResult GuestMemory::UpdateCodeDataProtection(
    std::uint64_t address, std::size_t size, std::optional<GuestAccess> access, bool lock) {
    const auto region = Find(address, size, GuestAccess::kNone);
    if (size == 0 || region == regions_.end() || region->second.type != GuestMemoryType::kCodeData ||
        (access && (region->second.attributes & kPermissionLocked) != 0)) {
        return GuestProtectionResult::kInvalidRange;
    }
    const auto& current = region->second;
    const auto begin = region->first;
    const auto end = address + size;
    const auto permissions = access.value_or(current.access);
    const auto attributes = current.attributes | (lock ? kPermissionLocked : 0u);
    if (permissions == current.access && attributes == current.attributes) {
        return GuestProtectionResult::kOk;
    }
    if (begin == address && end == current.end) {
        auto& same_region = regions_.find(begin)->second;
        same_region.access = permissions;
        same_region.attributes = attributes;
    } else {
        // Allocate all pieces before replacing the original mapping.
        Regions replacement;
        const auto add = [&](std::uint64_t first, std::uint64_t last, GuestAccess flags, std::uint32_t attrs) {
            if (first != last) {
                replacement.emplace(first, Region{
                    .end = last, .access = flags, .type = current.type,
                    .bytes = window_ ? std::vector<std::byte>{}
                                     : std::vector(current.bytes.begin() + (first - begin),
                                                   current.bytes.begin() + (last - begin)),
                    .attributes = attrs,
                });
            }
        };
        try {
            add(begin, address, current.access, current.attributes);
            add(address, end, permissions, attributes);
            add(end, current.end, current.access, current.attributes);
        } catch (const std::bad_alloc&) {
            return GuestProtectionResult::kOutOfMemory;
        }
        regions_.erase(region);
        regions_.merge(replacement);
    }
    biwa_invalidate_reservation(&fastmem_.reservation, address, size);
    ClearFastmemCache();
    return GuestProtectionResult::kOk;
}

GuestMapping GuestMemory::Query(std::uint64_t address) const {
    if (address_limit_ != 0 && address >= address_limit_) {
        return {address_limit_, std::uint64_t{0} - address_limit_, GuestAccess::kNone, GuestMemoryType::kReserved};
    }
    const auto next = regions_.upper_bound(address);
    std::uint64_t start = 0;
    if (next != regions_.begin()) {
        const auto region = std::prev(next);
        const auto& info = region->second;
        if (address < info.end) {
            return {region->first, info.end - region->first, info.access, info.type, info.attributes};
        }
        start = info.end;
    }
    // An unmapped tail extends to the end of the guest address space.
    const auto end = next == regions_.end() ? address_limit_ : next->first;
    return {start, end - start, GuestAccess::kNone, GuestMemoryType::kUnmapped};
}

std::uint64_t GuestMemory::AccessibleBytes() const {
    std::uint64_t size = 0;
    for (const auto& [address, region] : regions_) {
        if (region.access != GuestAccess::kNone) {
            size += region.end - address;
        }
    }
    return size;
}

GuestMemory::Regions::const_iterator GuestMemory::Find(std::uint64_t address, std::size_t size,
                                                       GuestAccess access) const {
    const auto after = regions_.upper_bound(address);
    if (after == regions_.begin()) {
        return regions_.end();
    }
    const auto region = std::prev(after);
    const auto& info = region->second;
    if (address >= info.end || size > info.end - address ||
        (static_cast<unsigned>(info.access) & static_cast<unsigned>(access)) != static_cast<unsigned>(access)) {
        return regions_.end();
    }
    return region;
}

const std::byte* GuestMemory::Backing(Regions::const_iterator region) const {
    return window_ ? reinterpret_cast<const std::byte*>(window_.get() + region->first) : region->second.bytes.data();
}

bool GuestMemory::CacheFastmem(std::uint64_t address, std::size_t size, bool writable) {
    const auto region = Find(address, size, writable ? GuestAccess::kWrite : GuestAccess::kRead);
    if (region == regions_.end()) {
        return false;
    }
    (writable ? fastmem_.writable : fastmem_.readable) = {region->first, region->second.end};
    return true;
}

bool GuestMemory::Read(std::uint64_t address, std::span<std::byte> out) const {
    const auto region = Find(address, out.size(), GuestAccess::kRead);
    if (region == regions_.end()) {
        return false;
    }
    if (!out.empty()) {
        std::memcpy(out.data(), Backing(region) + (address - region->first), out.size());
    }
    return true;
}

bool GuestMemory::Write(std::uint64_t address, std::span<const std::byte> data) {
    const auto region = Find(address, data.size(), GuestAccess::kWrite);
    if (region == regions_.end()) {
        return false;
    }
    if (!data.empty()) {
        auto* const bytes = const_cast<std::byte*>(Backing(region));
        std::memcpy(bytes + (address - region->first), data.data(), data.size());
        biwa_invalidate_reservation(&fastmem_.reservation, address, data.size());
    }
    return true;
}

bool GuestMemory::ReadExclusive(std::uint64_t address, std::span<std::byte> out) {
    ClearExclusive();
    if (out.empty() || !Read(address, out)) {
        return false;
    }
    fastmem_.reservation = {address, address + out.size()};
    return true;
}

bool GuestMemory::WriteExclusive(std::uint64_t address, std::span<const std::byte> data, bool& stored) {
    const auto reservation = fastmem_.reservation;
    ClearExclusive();
    stored = false;
    if (reservation.end == 0 || reservation.begin != address || reservation.end - address != data.size()) {
        return true;
    }
    stored = Write(address, data);
    return stored;
}

bool GuestMemory::CanAccess(std::uint64_t address, std::size_t size, GuestAccess access) const {
    return access != GuestAccess::kNone && Find(address, size, access) != regions_.end();
}

bool GuestMemory::Fetch(std::uint64_t pc, std::uint32_t& word) const {
    const auto region = Find(pc, sizeof(word), GuestAccess::kExecute);
    if (pc % 4 != 0 || region == regions_.end()) {
        return false;
    }
    std::memcpy(&word, Backing(region) + (pc - region->first), sizeof(word));
    return true;
}

}  // namespace biwa::runtime
