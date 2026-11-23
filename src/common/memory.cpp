#include "common/memory.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <format>
#include <string>
#include <system_error>

namespace bb::common {

std::size_t page_size() {
    static const auto size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
    return size;
}

// errno is saved right after the failing call, before formatting the message can change it.
void* map_anonymous(std::size_t size, int prot, std::string_view what, void* addr, int flags) {
    void* p = mmap(addr, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    if (p == MAP_FAILED) {
        const int err = errno;
        throw std::system_error(err, std::generic_category(), std::string(what));
    }
    return p;
}

void protect(void* addr, std::size_t size, int prot, std::string_view context) {
    if (mprotect(addr, size, prot) != 0) {
        const int err = errno;
        const auto start = reinterpret_cast<std::uintptr_t>(addr);
        throw std::system_error(
            err, std::generic_category(),
            std::format("{}mprotect of {:#x}..{:#x}", context, start, start + size));
    }
}

void split_mapping(void* addr, std::size_t size) {
    const auto start = reinterpret_cast<std::uintptr_t>(addr);
    const std::uintptr_t end = start + size;
    // The top piece of the address space is never user memory; skipping it keeps the loop
    // arithmetic from wrapping.
    if (end <= start || end > UINTPTR_MAX - mapping_piece) {
        return;
    }
    // The odd pieces, counted from address 0, so that mappings split apart line up.
    for (std::uintptr_t piece = start & ~(mapping_piece - 1); piece < end;
         piece += mapping_piece) {
        if ((piece / mapping_piece) % 2 == 0) {
            continue;
        }
        const std::uintptr_t low = std::max(piece, start);
        const std::uintptr_t high = std::min<std::uintptr_t>(piece + mapping_piece, end);
        ::madvise(reinterpret_cast<void*>(low), high - low, MADV_NOHUGEPAGE);
    }
}

}  // namespace bb::common
