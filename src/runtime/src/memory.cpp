// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/memory.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <utility>

namespace biwa::runtime {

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
    if (size == 0 || !ContainsRange(address, size) || size > std::numeric_limits<std::size_t>::max() ||
        initial.size() > size) {
        return Failf(Errc::kInvalidArgument, "invalid mapping of {:#x} bytes at {:#x}", size, address);
    }
    const auto end = address + size;
    if (OverlapsMappings(address, end) || (heap_ && address < heap_->end && heap_->address < end)) {
        return Failf(Errc::kInvalidArgument, "overlapping mapping at {:#x}", address);
    }
    Region region{.end = end, .access = access, .type = type};
    if (type != GuestMemoryType::kReserved || access != GuestAccess::kNone || !initial.empty()) {
        region.bytes.resize(static_cast<std::size_t>(size));
        std::ranges::copy(initial, region.bytes.begin());
    }
    regions_.emplace(address, std::move(region));
    return {};
}

bool GuestMemory::Unmap(std::uint64_t address, std::uint64_t size, GuestMemoryType type) {
    const auto region = regions_.find(address);
    if (region == regions_.end() || region->second.type != type || region->second.end - address != size) {
        return false;
    }
    InvalidateReservation(address, size);
    regions_.erase(region);
    return true;
}

Status GuestMemory::ReserveHeap(std::uint64_t address, std::uint64_t capacity) {
    if (heap_ || capacity == 0 || !ContainsRange(address, capacity) ||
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
    const auto region = regions_.find(base);
    const auto old_end = region == regions_.end() ? base : region->second.end;
    const auto new_end = base + size;
    if (old_end == new_end) {
        return base;
    }
    try {
        if (size == 0) {
            regions_.erase(region);
        } else if (region == regions_.end()) {
            regions_.emplace(base, Region{.end = new_end, .access = GuestAccess::kRead | GuestAccess::kWrite,
                                          .type = GuestMemoryType::kHeap,
                                          .bytes = std::vector<std::byte>(static_cast<std::size_t>(size))});
        } else {
            region->second.bytes.resize(static_cast<std::size_t>(size));
            region->second.end = new_end;
        }
    } catch (const std::bad_alloc&) {
        return std::nullopt;
    }
    if (new_end < old_end) {
        InvalidateReservation(new_end, old_end - new_end);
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
                    .bytes = std::vector(current.bytes.begin() + (first - begin), current.bytes.begin() + (last - begin)),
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
    InvalidateReservation(address, size);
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

bool GuestMemory::Read(std::uint64_t address, std::span<std::byte> out) const {
    const auto region = Find(address, out.size(), GuestAccess::kRead);
    if (region == regions_.end()) {
        return false;
    }
    if (!out.empty()) {
        std::memcpy(out.data(), region->second.bytes.data() + (address - region->first), out.size());
    }
    return true;
}

bool GuestMemory::Write(std::uint64_t address, std::span<const std::byte> data) {
    const auto region = Find(address, data.size(), GuestAccess::kWrite);
    if (region == regions_.end()) {
        return false;
    }
    if (!data.empty()) {
        auto& bytes = regions_.find(region->first)->second.bytes;
        std::memcpy(bytes.data() + (address - region->first), data.data(), data.size());
        InvalidateReservation(address, data.size());
    }
    return true;
}

void GuestMemory::InvalidateReservation(std::uint64_t address, std::uint64_t size) {
    if (reservation_ && address < reservation_->address + reservation_->size &&
        reservation_->address < address + size) {
        reservation_.reset();
    }
}

bool GuestMemory::ReadExclusive(std::uint64_t address, std::span<std::byte> out) {
    reservation_.reset();
    if (out.empty() || !Read(address, out)) {
        return false;
    }
    reservation_.emplace(address, out.size());
    return true;
}

bool GuestMemory::WriteExclusive(std::uint64_t address, std::span<const std::byte> data, bool& stored) {
    const auto reservation = std::exchange(reservation_, std::nullopt);
    stored = false;
    if (!reservation || reservation->address != address || reservation->size != data.size()) {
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
    std::memcpy(&word, region->second.bytes.data() + (pc - region->first), sizeof(word));
    return true;
}

}  // namespace biwa::runtime
