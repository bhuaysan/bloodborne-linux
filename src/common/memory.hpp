// Pages and checked mmap/mprotect.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace bb::common {

// The size of a page of this process, a power of two.
std::size_t page_size();

inline std::uint64_t page_down(std::uint64_t value) {
    return value & ~(std::uint64_t{page_size()} - 1);
}

inline std::uint64_t page_up(std::uint64_t value) {
    return page_down(value + page_size() - 1);
}

// mmap of `size` bytes of private anonymous memory, with `flags` added, at the hint `addr`.
// Throws std::system_error with `what` when it fails. A hint that is not honoured is no failure.
void* map_anonymous(std::size_t size, int prot, std::string_view what, void* addr = nullptr,
                    int flags = 0);

// mprotect of `size` bytes at `addr`. Throws std::system_error with the message
// "<context>mprotect of <start>..<end>" when it fails.
void protect(void* addr, std::size_t size, int prot, std::string_view context = {});

// The size of the pieces split_mapping() cuts, and the most one of its mappings can grow to.
inline constexpr std::uint64_t mapping_piece = std::uint64_t{4} << 20;

// Cuts the mapping [addr, addr + size) into kernel mappings (VMAs) of at most mapping_piece
// bytes: every other mapping_piece-aligned piece gets MADV_NOHUGEPAGE, so neighbours differ in
// their flags and the kernel never merges them again, also not with neighbouring mappings that
// were split the same way. Reading /proc/PID/smaps_rollup holds the process's mmap lock for a
// whole VMA, and only lets a waiting mprotect or mmap in between two VMAs; desktop programs read
// it for every process once a minute. On one VMA of several GiB of guest memory that blocked
// write tracking for 60-130 ms (#792). Best effort: a failed madvise only leaves a larger VMA.
void split_mapping(void* addr, std::size_t size);

}  // namespace bb::common
