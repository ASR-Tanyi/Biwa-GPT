// SPDX-License-Identifier: GPL-3.0-or-later

#include "biwa/runtime/memory.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <utility>

#include "biwa/a64/a64_sem.h"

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
constexpr auto kReadWrite = GuestAccess::kRead | GuestAccess::kWrite;
// CTR_EL0.ERG on Cortex-A57 encodes 16 words per reservation granule.
constexpr std::uint64_t kReservationGranule = 64;

std::size_t BackingPrefix(std::uint64_t address) { return address % 16; }

std::uint64_t PageDown(std::uint64_t address) { return address & ~(kPageSize - 1); }
std::uint64_t PageUp(std::uint64_t address) { return PageDown(address + kPageSize - 1); }

std::array<std::uint64_t, 2> ReadAtomic(const std::byte* p, std::size_t size) {
    const auto address = reinterpret_cast<std::uintptr_t>(p);
    std::array<std::uint64_t, 2> value{};
    if (size == 16) {
        sem_read16_acquire(address, &value[0], &value[1]);
    } else {
        value[0] = sem_read_acquire(address, static_cast<unsigned>(size));
    }
    return value;
}

}  // namespace

std::unique_lock<std::mutex> GuestMemory::Lock() const {
    return mutex_ ? std::unique_lock(*mutex_) : std::unique_lock<std::mutex>{};
}

void GuestMemory::EnableConcurrency() { mutex_ = std::make_unique<std::mutex>(); }

void GuestMemory::EnterFastmem() { mutex_->lock(); }

void GuestMemory::LeaveFastmem(std::uint64_t address, std::size_t written) {
    InvalidateReservations(address, written);
    mutex_->unlock();
}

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
    const auto lock = Lock();
    return MapLocked(address, size, access, initial, type);
}

Status GuestMemory::MapLocked(std::uint64_t address, std::uint64_t size, GuestAccess access,
                             std::span<const std::byte> initial, GuestMemoryType type) {
    const auto prefix = BackingPrefix(address);
    if (size == 0 || !ContainsRange(address, size) || size > std::vector<std::byte>{}.max_size() - prefix ||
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
            region.bytes.resize(static_cast<std::size_t>(size) + prefix);
            std::ranges::copy(initial, region.bytes.begin() + prefix);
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
    const auto lock = Lock();
    const auto region = regions_.find(address);
    if (region == regions_.end() || region->second.type != type || region->second.end - address != size ||
        region->second.stack_alias || region->second.physical || Find(address, size, GuestAccess::kNone) == regions_.end()) {
        return false;
    }
    if (type == GuestMemoryType::kHeap && !ChangeCachePolicy(address, address + size, false)) return false;
    UnmapLocked(region);
    return true;
}

void GuestMemory::UnmapLocked(Regions::iterator region) {
    const auto address = region->first;
    const auto end = region->second.end;
    const auto size = end - address;
    InvalidateReservations(address, size);
    ClearFastmemCache();
    if (window_ && region->second.backed) {
        const auto first_page = std::min(end, PageUp(address));
        const auto after_pages = std::max(first_page, PageDown(end));
        // Preserve neighboring regions sharing the ends of this span.
        std::memset(window_.get() + address, 0, first_page - address);
        DiscardPages(first_page, after_pages);
        std::memset(window_.get() + after_pages, 0, end - after_pages);
    }
    regions_.erase(region);
}

Status GuestMemory::ReserveHeap(std::uint64_t address, std::uint64_t capacity) {
    const auto lock = Lock();
    if (heap_ || capacity == 0 || !ContainsRange(address, capacity) ||
        (window_ && (address % kPageSize != 0 || capacity % kPageSize != 0)) ||
        capacity > std::vector<std::byte>{}.max_size() - BackingPrefix(address) ||
        OverlapsMappings(address, address + capacity)) {
        return Failf(Errc::kInvalidArgument, "cannot reserve a {:#x}-byte heap at {:#x}", capacity, address);
    }
    heap_.emplace(address, address + capacity);
    return {};
}

std::optional<std::uint64_t> GuestMemory::ResizeHeap(std::uint64_t size) {
    const auto lock = Lock();
    if (!heap_ || size > heap_->end - heap_->address - physical_bytes_) {
        return std::nullopt;
    }
    const auto base = heap_->address;
    auto region = regions_.find(base);
    const auto old_end = region == regions_.end() ? base : region->second.end;
    const auto new_end = base + size;
    if (old_end == new_end) {
        return base;
    }
    if (new_end < old_end) {
        const auto next_alias = stack_aliases_.lower_bound(old_end);
        if (next_alias != stack_aliases_.begin() && std::prev(next_alias)->second.source_end > new_end) {
            return std::nullopt;
        }
    }
    const bool inserted = region == regions_.end();
    try {
        if (inserted) {
            region = regions_.emplace(base, Region{.end = base, .access = GuestAccess::kRead | GuestAccess::kWrite,
                                                  .type = GuestMemoryType::kHeap}).first;
        }
        if (!window_) {
            region->second.bytes.resize(static_cast<std::size_t>(size) + BackingPrefix(base));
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
    // Trimming a heap tail cannot split a cache-policy range.
    if (new_end < old_end) {
        for (auto& range : uncached_) {
            if (range.address < old_end && range.end > new_end) range.end = new_end;
        }
        std::erase_if(uncached_, [](const Range& range) { return range.address >= range.end; });
    }
    if (size == 0) {
        regions_.erase(region);
    } else {
        region->second.end = new_end;
    }
    if (new_end < old_end) {
        InvalidateReservations(new_end, old_end - new_end);
        ClearFastmemCache();
        if (window_) {
            DiscardPages(PageUp(new_end), PageUp(old_end));
        }
    }
    return base;
}

Status GuestMemory::ReserveAlias(std::uint64_t address, std::uint64_t capacity) {
    const auto lock = Lock();
    if (!heap_ || alias_ || capacity == 0 || (address | capacity) % kPageSize != 0 ||
        !ContainsRange(address, capacity) || (address < heap_->end && heap_->address < address + capacity) ||
        OverlapsMappings(address, address + capacity)) {
        return Failf(Errc::kInvalidArgument, "cannot reserve a {:#x}-byte alias region at {:#x}", capacity, address);
    }
    alias_.emplace(address, address + capacity);
    return {};
}

bool GuestMemory::InAliasRange(std::uint64_t address, std::uint64_t size) const {
    return alias_ && size != 0 && (address | size) % kPageSize == 0 && address >= alias_->address &&
           address < alias_->end && size <= alias_->end - address;
}

std::uint64_t GuestMemory::HeapSize() const {
    const auto mapped = regions_.find(heap_->address);
    return mapped == regions_.end() ? 0 : mapped->second.end - heap_->address;
}

GuestPhysicalResult GuestMemory::MapPhysical(std::uint64_t address, std::uint64_t size) {
    const auto lock = Lock();
    if (!InAliasRange(address, size)) {
        return GuestPhysicalResult::kInvalidRange;
    }
    std::vector<Range> holes;
    std::uint64_t fresh_bytes = 0;
    auto next = regions_.upper_bound(address);
    if (next != regions_.begin() && std::prev(next)->second.end > address) {
        --next;
    }
    const auto end = address + size;
    try {
        for (auto at = address; at < end;) {
            if (next != regions_.end() && next->first <= at) {
                at = next++->second.end;
                continue;
            }
            const auto last = next == regions_.end() ? end : std::min(end, next->first);
            // Only completely free pages may be committed.
            if ((at | last) % kPageSize != 0) {
                return GuestPhysicalResult::kInvalidRange;
            }
            holes.push_back({at, last});
            fresh_bytes += last - at;
            at = last;
        }
    } catch (const std::bad_alloc&) {
        return GuestPhysicalResult::kOutOfMemory;
    }
    if (fresh_bytes > heap_->end - heap_->address - HeapSize() - physical_bytes_) {
        return GuestPhysicalResult::kLimitReached;
    }
    for (auto hole = holes.begin(); hole != holes.end(); ++hole) {
        if (!MapLocked(hole->address, hole->end - hole->address, kReadWrite, {}, GuestMemoryType::kHeap)) {
            for (auto done = holes.begin(); done != hole; ++done) {
                UnmapLocked(regions_.find(done->address));
            }
            return GuestPhysicalResult::kOutOfMemory;
        }
        regions_.find(hole->address)->second.physical = true;
    }
    physical_bytes_ += fresh_bytes;
    return GuestPhysicalResult::kOk;
}

GuestPhysicalResult GuestMemory::UnmapPhysical(std::uint64_t address, std::uint64_t size) {
    const auto lock = Lock();
    if (!InAliasRange(address, size)) {
        return GuestPhysicalResult::kInvalidRange;
    }
    auto first = regions_.lower_bound(address);
    if (first != regions_.begin() && std::prev(first)->second.end > address) {
        --first;
    }
    const auto end = address + size;
    const auto next_alias = stack_aliases_.lower_bound(end);
    if (next_alias != stack_aliases_.begin() && std::prev(next_alias)->second.source_end > address) {
        return GuestPhysicalResult::kInvalidRange;
    }
    const auto after = regions_.lower_bound(end);
    Regions retained;
    const auto keep = [&](Regions::const_iterator origin, std::uint64_t begin, std::uint64_t last) {
        Region region{.end = last, .access = kReadWrite, .type = GuestMemoryType::kHeap, .physical = true};
        if (!window_) {
            const auto* const bytes = Backing(origin) + (begin - origin->first);
            region.bytes.assign(bytes, bytes + (last - begin));
        }
        retained.emplace(begin, std::move(region));
    };
    try {
        for (auto region = first; region != after; ++region) {
            if (!region->second.physical) {
                return GuestPhysicalResult::kInvalidRange;
            }
            if (region->first < address) {
                keep(region, region->first, address);
            }
            if (region->second.end > end) {
                keep(region, end, region->second.end);
            }
        }
    } catch (const std::bad_alloc&) {
        return GuestPhysicalResult::kOutOfMemory;
    }
    if (!ChangeCachePolicy(address, end, false)) return GuestPhysicalResult::kOutOfMemory;
    for (auto region = first; region != after; ++region) {
        const auto begin = std::max(address, region->first);
        const auto last = std::min(end, region->second.end);
        physical_bytes_ -= last - begin;
        if (window_) {
            DiscardPages(begin, last);
        }
    }
    regions_.erase(first, after);
    regions_.merge(retained);
    InvalidateReservations(address, size);
    ClearFastmemCache();
    return GuestPhysicalResult::kOk;
}

bool GuestMemory::ChangeCachePolicy(std::uint64_t start, std::uint64_t end, bool uncached) {
    if (!uncached && uncached_.empty()) return true;
    // Do not split the heap allocation or change host pointers. Preserve the
    // parts outside the request and merge adjacent uncached spans.
    std::vector<Range> replacement;
    try {
        replacement.reserve(uncached_.size() + 1);
        for (const auto& range : uncached_) {
            if (uncached && range.address <= end && range.end >= start) {
                start = std::min(start, range.address);
                end = std::max(end, range.end);
                continue;
            }
            if (uncached && range.address > end) {
                replacement.push_back({start, end});
                uncached = false;
            }
            if (range.end <= start || range.address >= end) {
                replacement.push_back(range);
            } else {
                if (range.address < start) replacement.push_back({range.address, start});
                if (range.end > end) replacement.push_back({end, range.end});
            }
        }
        if (uncached) replacement.push_back({start, end});
    } catch (const std::bad_alloc&) {
        return false;
    }
    uncached_.swap(replacement);
    return true;
}

GuestProtectionResult GuestMemory::SetHeapUncached(std::uint64_t address, std::size_t size, bool enabled) {
    const auto lock = Lock();
    if (!size || (address | size) % kPageSize || !ContainsRange(address, size)) {
        return GuestProtectionResult::kInvalidRange;
    }
    const auto first = Find(address, 1, kReadWrite);
    if (first == regions_.end() || first->second.type != GuestMemoryType::kHeap ||
        (Find(address, size, kReadWrite) == regions_.end() &&
         FindPhysicalEnd(first, address, size, kReadWrite) == regions_.end())) {
        return GuestProtectionResult::kInvalidRange;
    }
    return ChangeCachePolicy(address, address + size, enabled)
        ? GuestProtectionResult::kOk : GuestProtectionResult::kOutOfMemory;
}

GuestProtectionResult GuestMemory::UpdateCodeDataProtection(
    std::uint64_t address, std::size_t size, std::optional<GuestAccess> access, bool lock) {
    const auto guard = Lock();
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
                Region piece{.end = last, .access = flags, .type = current.type, .attributes = attrs};
                if (!window_) {
                    const auto prefix = BackingPrefix(first);
                    piece.bytes.resize(prefix + last - first);
                    std::memcpy(piece.bytes.data() + prefix, Backing(region) + (first - begin), last - first);
                }
                replacement.emplace(first, std::move(piece));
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
    InvalidateReservations(address, size);
    ClearFastmemCache();
    return GuestProtectionResult::kOk;
}

GuestMapping GuestMemory::Query(std::uint64_t address) const {
    const auto lock = Lock();
    if (address_limit_ != 0 && address >= address_limit_) {
        return {address_limit_, std::uint64_t{0} - address_limit_, GuestAccess::kNone, GuestMemoryType::kReserved};
    }
    const auto next = regions_.upper_bound(address);
    std::uint64_t start = 0;
    if (next != regions_.begin()) {
        const auto region = std::prev(next);
        const auto& info = region->second;
        if (address < info.end) {
            auto view = VisibleMapping(region, address);
            if (info.type != GuestMemoryType::kHeap || uncached_.empty()) return view;
            auto end = view.address + view.size;
            const auto next_range = std::ranges::upper_bound(uncached_, address, {}, &Range::address);
            if (next_range != uncached_.begin()) {
                const auto& prior = *std::prev(next_range);
                if (address < prior.end) {
                    view.attributes |= kUncached;
                    view.address = std::max(view.address, prior.address);
                    end = std::min(end, prior.end);
                } else {
                    view.address = std::max(view.address, prior.end);
                }
            }
            if (next_range != uncached_.end()) end = std::min(end, next_range->address);
            view.size = end - view.address;
            return view;
        }
        start = info.end;
    }
    // An unmapped tail extends to the end of the guest address space.
    const auto end = next == regions_.end() ? address_limit_ : next->first;
    return {start, end - start, GuestAccess::kNone, GuestMemoryType::kUnmapped};
}

GuestProtectionResult GuestMemory::MapStack(std::uint64_t destination, std::uint64_t source, std::size_t size) {
    const auto lock = Lock();
    if (size == 0 || (source | destination | size) % kPageSize != 0 || !ContainsRange(destination, size)) {
        return GuestProtectionResult::kInvalidRange;
    }
    // The SDK can borrow a single stack across adjacent MapPhysicalMemory commits.
    // Check every page before hiding any source bytes, including overlapping loans.
    if (!ContainsRange(source, size) || std::ranges::any_of(uncached_, [&](const Range& range) {
            return range.address < source + size && source < range.end;
        })) return GuestProtectionResult::kInvalidRange;
    auto origin = Find(source, 1, kReadWrite);
    if (origin == regions_.end() || origin->second.attributes != 0 ||
        (origin->second.type != GuestMemoryType::kHeap && origin->second.type != GuestMemoryType::kCodeData) ||
        (Find(source, size, kReadWrite) == regions_.end() &&
         FindPhysicalEnd(origin, source, size, kReadWrite) == regions_.end())) {
        return GuestProtectionResult::kInvalidRange;
    }
    const auto first_size = std::min<std::size_t>(size, origin->second.end - source);
    const auto bytes = std::span(Backing(origin) + (source - origin->first), first_size);
    // A borrowed range is inaccessible at its source, so only its stack mapping can modify the bytes.
    try {
        stack_aliases_.emplace(source, StackAlias{source + size, destination});
        if (const auto status = MapLocked(destination, size, kReadWrite, bytes, GuestMemoryType::kStack); !status) {
            stack_aliases_.erase(source);
            return status.error().code() == Errc::kIo ? GuestProtectionResult::kOutOfMemory
                                                     : GuestProtectionResult::kInvalidRange;
        }
    } catch (const std::bad_alloc&) {
        stack_aliases_.erase(source);
        return GuestProtectionResult::kOutOfMemory;
    }
    const auto stack = regions_.find(destination);
    stack->second.stack_alias = true;
    for (auto copied = first_size; copied < size;) {
        ++origin;
        const auto count = std::min<std::size_t>(size - copied, origin->second.end - origin->first);
        std::memcpy(const_cast<std::byte*>(Backing(stack)) + copied, Backing(origin), count);
        copied += count;
    }
    InvalidateReservations(source, size);
    ClearFastmemCache();
    return GuestProtectionResult::kOk;
}

bool GuestMemory::UnmapStack(std::uint64_t destination, std::uint64_t source, std::size_t size) {
    const auto lock = Lock();
    const auto alias = stack_aliases_.find(source);
    if (alias == stack_aliases_.end() || alias->second.destination != destination ||
        alias->second.source_end - source != size) {
        return false;
    }
    const auto stack = regions_.find(destination);
    // UnmapPhysical rejects changes to borrowed pages. Each span remains backed
    // until the last byte has been copied back, even in Checked mode.
    auto original = std::prev(regions_.upper_bound(source));
    for (std::size_t copied = 0; copied < size; ++original) {
        const auto at = source + copied;
        const auto count = std::min<std::size_t>(size - copied, original->second.end - at);
        auto* const restore = const_cast<std::byte*>(Backing(original)) + (at - original->first);
        std::memcpy(restore, Backing(stack) + copied, count);
        copied += count;
    }
    UnmapLocked(stack);
    stack_aliases_.erase(alias);
    return true;
}

GuestMapping GuestMemory::VisibleMapping(Regions::const_iterator region, std::uint64_t address) const {
    const auto& info = region->second;
    auto begin = region->first;
    auto end = info.end;
    if (!stack_aliases_.empty()) {
        const auto next = stack_aliases_.upper_bound(address);
        if (next != stack_aliases_.begin()) {
            const auto previous = std::prev(next);
            const auto borrowed_end = previous->second.source_end;
            if (address < borrowed_end) {
                return {previous->first, borrowed_end - previous->first, GuestAccess::kNone, info.type, kIsBorrowed};
            }
            begin = std::max(begin, borrowed_end);
        }
        if (next != stack_aliases_.end()) {
            end = std::min(end, next->first);
        }
    }
    return {begin, end - begin, info.access, info.type, info.attributes};
}

std::uint64_t GuestMemory::AccessibleBytes() const {
    const auto lock = Lock();
    std::uint64_t size = 0;
    for (const auto& [address, region] : regions_) {
        if (region.access != GuestAccess::kNone) {
            size += region.end - address;
        }
    }
    for (const auto& [source, alias] : stack_aliases_) {
        size -= alias.source_end - source;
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
    if (!stack_aliases_.empty()) {
        const auto view = VisibleMapping(region, address);
        if (view.attributes == kIsBorrowed || size > view.address + view.size - address) {
            return regions_.end();
        }
    }
    return region;
}

GuestMemory::Regions::const_iterator GuestMemory::FindPhysicalEnd(Regions::const_iterator region,
                                                                  std::uint64_t address, std::size_t size,
                                                                  GuestAccess access) const {
    if (size == 0 || !ContainsRange(address, size)) {
        return regions_.end();
    }
    for (; region != regions_.end() && region->second.physical && region->first <= address; ++region) {
        const auto view = VisibleMapping(region, address);
        const auto end = view.address + view.size;
        if (view.attributes != 0 ||
            (static_cast<unsigned>(view.access) & static_cast<unsigned>(access)) != static_cast<unsigned>(access)) {
            break;
        }
        const auto count = end - address;
        if (size <= count) {
            return region;
        }
        if (end != region->second.end) {
            break;
        }
        size -= count;
        address = end;
    }
    return regions_.end();
}

const std::byte* GuestMemory::Backing(Regions::const_iterator region) const {
    return window_ ? reinterpret_cast<const std::byte*>(window_.get() + region->first)
                   : region->second.bytes.data() + BackingPrefix(region->first);
}

const std::byte* GuestMemory::AtomicBacking(std::uint64_t address, std::size_t size, GuestAccess access) const {
    if (!std::has_single_bit(size) || size > 16 || address % size != 0) {
        return nullptr;
    }
    const auto region = Find(address, size, access);
    return region == regions_.end() ? nullptr : Backing(region) + (address - region->first);
}

bool GuestMemory::CacheFastmem(std::uint64_t address, std::size_t size, bool writable) {
    auto& span = writable ? fastmem_.writable : fastmem_.readable;
    const auto access = writable ? GuestAccess::kWrite : GuestAccess::kRead;
    const auto region = Find(address, size, access);
    if (region == regions_.end()) {
        if (FindPhysicalEnd(Find(address, 1, access), address, size, access) == regions_.end()) {
            return false;
        }
        span = {address, address + size};
        return true;
    }
    const auto view = VisibleMapping(region, address);
    span = {view.address, view.address + view.size};
    return true;
}

bool GuestMemory::Read(std::uint64_t address, std::span<std::byte> out) const {
    const auto lock = Lock();
    const auto region = Find(address, out.size(), GuestAccess::kRead);
    if (region == regions_.end()) {
        auto part = Find(address, 1, GuestAccess::kRead);
        if (FindPhysicalEnd(part, address, out.size(), GuestAccess::kRead) == regions_.end()) {
            return false;
        }
        for (; !out.empty(); ++part) {
            const auto count = std::min<std::size_t>(out.size(), part->second.end - address);
            std::memcpy(out.data(), Backing(part) + (address - part->first), count);
            out = out.subspan(count);
            address += count;
        }
        return true;
    }
    if (!out.empty()) {
        std::memcpy(out.data(), Backing(region) + (address - region->first), out.size());
    }
    return true;
}

bool GuestMemory::Write(std::uint64_t address, std::span<const std::byte> data) {
    const auto lock = Lock();
    const auto region = Find(address, data.size(), GuestAccess::kWrite);
    if (region == regions_.end()) {
        auto part = Find(address, 1, GuestAccess::kWrite);
        if (FindPhysicalEnd(part, address, data.size(), GuestAccess::kWrite) == regions_.end()) {
            return false;
        }
        InvalidateReservations(address, data.size());
        for (; !data.empty(); ++part) {
            const auto count = std::min<std::size_t>(data.size(), part->second.end - address);
            auto* const bytes = const_cast<std::byte*>(Backing(part));
            std::memcpy(bytes + (address - part->first), data.data(), count);
            data = data.subspan(count);
            address += count;
        }
        return true;
    }
    if (!data.empty()) {
        auto* const bytes = const_cast<std::byte*>(Backing(region));
        std::memcpy(bytes + (address - region->first), data.data(), data.size());
        InvalidateReservations(address, data.size());
    }
    return true;
}

bool GuestMemory::PublishShared(std::uint64_t address, std::span<const std::byte> data) {
    const auto lock = Lock();
    const auto region = Find(address, data.size(), GuestAccess::kRead);
    if (region == regions_.end() || region->second.type != GuestMemoryType::kShared) {
        return false;
    }
    auto* const destination = const_cast<std::byte*>(Backing(region)) + (address - region->first);
    if (!data.empty()) {
        std::memcpy(destination, data.data(), data.size());
        InvalidateReservations(address, data.size());
    }
    return true;
}

void GuestMemory::InvalidateReservations(std::uint64_t address, std::size_t size) {
    if (size == 0) {
        return;
    }
    biwa_invalidate_reservation(&fastmem_.reservation, address, size);
    const auto first = address / kReservationGranule;
    const auto last = (address + size - 1) / kReservationGranule;
    std::erase_if(reservations_, [first, last](const auto& item) {
        const auto granule = item.second.address / kReservationGranule;
        return first <= granule && granule <= last;
    });
}

void GuestMemory::ClearExclusive(const BiwaCpu* owner) {
    const auto lock = Lock();
    if (owner) {
        reservations_.erase(owner);
    } else {
        fastmem_.reservation.end = 0;
    }
}

bool GuestMemory::ReadOrdered(std::uint64_t address, std::span<std::byte> out) const {
    const auto lock = Lock();
    const auto* p = AtomicBacking(address, out.size(), GuestAccess::kRead);
    if (!p) {
        return false;
    }
    const auto bits = ReadAtomic(p, out.size());
    std::memcpy(out.data(), bits.data(), out.size());
    return true;
}

bool GuestMemory::WriteOrdered(std::uint64_t address, std::span<const std::byte> data) {
    const auto lock = Lock();
    const auto* p = AtomicBacking(address, data.size(), GuestAccess::kWrite);
    if (!p || data.size() > 8) {
        return false;
    }
    std::uint64_t bits = 0;
    std::memcpy(&bits, data.data(), data.size());
    sem_write_release(reinterpret_cast<std::uintptr_t>(p), static_cast<unsigned>(data.size()), bits);
    InvalidateReservations(address, data.size());
    return true;
}

bool GuestMemory::ReadExclusive(std::uint64_t address, std::span<std::byte> out, const BiwaCpu* owner) {
    const auto lock = Lock();
    const auto* p = AtomicBacking(address, out.size(), GuestAccess::kRead);
    if (!p) {
        if (owner) {
            reservations_.erase(owner);
        } else {
            fastmem_.reservation.end = 0;
        }
        return false;
    }
    const auto bits = ReadAtomic(p, out.size());
    if (owner) {
        reservations_.insert_or_assign(owner, Reservation{address, out.size(), bits});
    } else {
        fastmem_.reservation = {address, address + out.size()};
        serial_expected_ = bits;
    }
    std::memcpy(out.data(), bits.data(), out.size());
    return true;
}

bool GuestMemory::WriteExclusive(std::uint64_t address, std::span<const std::byte> data, bool& stored,
                                 const BiwaCpu* owner) {
    const auto lock = Lock();
    Reservation reservation{};
    if (owner) {
        if (const auto entry = reservations_.extract(owner)) {
            reservation = entry.mapped();
        }
    } else if (const auto span = std::exchange(fastmem_.reservation, {}); span.end != 0) {
        reservation = {span.begin, span.end - span.begin, serial_expected_};
    }
    stored = false;
    if (data.empty() || reservation.address != address || reservation.size != data.size()) {
        return true;
    }
    const auto* p = AtomicBacking(address, data.size(), GuestAccess::kWrite);
    if (!p) {
        return false;
    }
    std::array<std::uint64_t, 2> bits{};
    std::memcpy(bits.data(), data.data(), data.size());
    const auto host = reinterpret_cast<std::uintptr_t>(p);
    stored = data.size() == 16 ? sem_cas16(host, reservation.bits[0], reservation.bits[1], bits[0], bits[1])
                               : sem_cas(host, static_cast<unsigned>(data.size()), reservation.bits[0], bits[0]);
    if (stored) {
        InvalidateReservations(address, data.size());
    }
    return true;
}

std::optional<std::uint32_t> GuestMemory::ReadSyncWord(std::uint64_t address) const {
    const auto lock = Lock();
    const auto* p = AtomicBacking(address, 4, GuestAccess::kRead | GuestAccess::kWrite);
    if (!p) {
        return std::nullopt;
    }
    return __atomic_load_n(reinterpret_cast<const std::uint32_t*>(p), __ATOMIC_ACQUIRE);
}

bool GuestMemory::WriteSyncWord(std::uint64_t address, std::uint32_t value) {
    const auto lock = Lock();
    auto* p = const_cast<std::byte*>(AtomicBacking(address, 4, GuestAccess::kRead | GuestAccess::kWrite));
    if (!p) {
        return false;
    }
    __atomic_store_n(reinterpret_cast<std::uint32_t*>(p), value, __ATOMIC_SEQ_CST);
    InvalidateReservations(address, sizeof(value));
    return true;
}

std::optional<bool> GuestMemory::CompareExchangeSyncWord(std::uint64_t address, std::uint32_t& expected,
                                                       std::uint32_t value) {
    const auto lock = Lock();
    auto* p = const_cast<std::byte*>(AtomicBacking(address, 4, GuestAccess::kRead | GuestAccess::kWrite));
    if (!p) {
        return std::nullopt;
    }
    const bool stored = __atomic_compare_exchange_n(reinterpret_cast<std::uint32_t*>(p), &expected, value,
                                                     false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    if (stored) {
        InvalidateReservations(address, sizeof(value));
    }
    return stored;
}

bool GuestMemory::CanAccess(std::uint64_t address, std::size_t size, GuestAccess access) const {
    const auto lock = Lock();
    return access != GuestAccess::kNone &&
           (Find(address, size, access) != regions_.end() ||
            FindPhysicalEnd(Find(address, 1, access), address, size, access) != regions_.end());
}

bool GuestMemory::Fetch(std::uint64_t pc, std::uint32_t& word) const {
    const auto lock = Lock();
    const auto region = Find(pc, sizeof(word), GuestAccess::kExecute);
    if (pc % 4 != 0 || region == regions_.end()) {
        return false;
    }
    std::memcpy(&word, Backing(region) + (pc - region->first), sizeof(word));
    return true;
}

}  // namespace biwa::runtime
