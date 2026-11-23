#include "common/memory.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

using bb::common::mapping_piece;

// The kernel mappings (VMAs) that overlap [start, end), from /proc/self/maps.
std::vector<std::pair<std::uintptr_t, std::uintptr_t>> vmas_in(std::uintptr_t start,
                                                                std::uintptr_t end) {
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> out;
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        std::istringstream in(line);
        std::uintptr_t low = 0, high = 0;
        char dash = 0;
        in >> std::hex >> low >> dash >> high;
        if (low < end && high > start) {
            out.emplace_back(low, high);
        }
    }
    return out;
}

// A shared memfd mapping like the guest's, over `pieces` pieces, starting off a piece boundary.
class SplitMappingTest : public ::testing::Test {
protected:
    static constexpr std::uint64_t pieces = 8;
    void SetUp() override {
        fd_ = ::memfd_create("bb-split-test", MFD_CLOEXEC);
        ASSERT_GE(fd_, 0);
        ASSERT_EQ(::ftruncate(fd_, static_cast<off_t>(size_)), 0);
        // Reserve room to place the mapping half a piece past a piece boundary.
        reservation_ = ::mmap(nullptr, size_ + 2 * mapping_piece, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        ASSERT_NE(reservation_, MAP_FAILED);
        const auto r = reinterpret_cast<std::uintptr_t>(reservation_);
        start_ = ((r + mapping_piece - 1) & ~(mapping_piece - 1)) + mapping_piece / 2;
        ASSERT_EQ(::mmap(reinterpret_cast<void*>(start_), size_, PROT_READ | PROT_WRITE,
                         MAP_SHARED | MAP_FIXED, fd_, 0),
                  reinterpret_cast<void*>(start_));
        // A kernel without transparent huge pages has no MADV_NOHUGEPAGE: nothing gets split.
        void* const probe = ::mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        ASSERT_NE(probe, MAP_FAILED);
        const bool no_thp = ::madvise(probe, 4096, MADV_NOHUGEPAGE) != 0 && errno == EINVAL;
        ::munmap(probe, 4096);
        if (no_thp) {
            GTEST_SKIP() << "no MADV_NOHUGEPAGE on this kernel";
        }
    }
    void TearDown() override {
        if (reservation_ != MAP_FAILED) {
            ::munmap(reservation_, size_ + 2 * mapping_piece);
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    void expect_split() const {
        const auto vmas = vmas_in(start_, start_ + size_);
        // Half pieces at both ends and the full ones between.
        EXPECT_EQ(vmas.size(), pieces + 1);
        for (const auto& [low, high] : vmas) {
            EXPECT_LE(high - low, mapping_piece) << std::hex << low << "-" << high;
        }
    }
    const std::uint64_t size_ = pieces * mapping_piece;
    int fd_ = -1;
    void* reservation_ = MAP_FAILED;
    std::uintptr_t start_ = 0;
};

TEST_F(SplitMappingTest, OneMappingBecomesPieces) {
    ASSERT_EQ(vmas_in(start_, start_ + size_).size(), 1u);
    bb::common::split_mapping(reinterpret_cast<void*>(start_), size_);
    expect_split();
}

// Write tracking protects ranges and gives the access back: the kernel merges VMAs whose flags
// match again, but never across the pieces.
TEST_F(SplitMappingTest, PiecesStayApartAfterProtect) {
    bb::common::split_mapping(reinterpret_cast<void*>(start_), size_);
    auto* const p = reinterpret_cast<char*>(start_);
    ASSERT_EQ(::mprotect(p, size_, PROT_READ), 0);
    ASSERT_EQ(::mprotect(p + mapping_piece, 3 * mapping_piece, PROT_READ | PROT_WRITE), 0);
    ASSERT_EQ(::mprotect(p, size_, PROT_READ | PROT_WRITE), 0);
    p[0] = 1;
    p[size_ - 1] = 1;
    expect_split();
}

// Two mappings split one after the other line up as if they were one.
TEST_F(SplitMappingTest, NeighboursLineUp) {
    const std::uint64_t first = 3 * mapping_piece + mapping_piece / 4;
    bb::common::split_mapping(reinterpret_cast<void*>(start_), first);
    bb::common::split_mapping(reinterpret_cast<void*>(start_ + first), size_ - first);
    expect_split();
}

// Returns at once, also for a range that ends in the top piece of the address space.
TEST(SplitMapping, EmptyAndWrappingRangesDoNothing) {
    bb::common::split_mapping(nullptr, 0);
    bb::common::split_mapping(reinterpret_cast<void*>(UINTPTR_MAX - 4095), 8192);
    bb::common::split_mapping(reinterpret_cast<void*>(UINTPTR_MAX - 8191), 4096);
}

}  // namespace
