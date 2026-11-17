// video_core built on the host layer (src/shadps4_host): the renderer's objects come up on lavapipe
// without a window and go down again cleanly (under AddressSanitizer in the debug preset). Skips
// where there is no Vulkan loader or device.

#include <dlfcn.h>
#include <unistd.h>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <imgui.h>

#include "core/memory.h"
#include "hle/video/video_core_presenter.hpp"
#include "imgui/renderer/imgui_impl_vulkan.h"
#include "imgui/renderer/texture_manager.h"
#include "sdl_window.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/cache_storage.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_pipeline_serialization.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"

namespace {

// These tests run without the on-disk pipeline cache, so they never read or write the user's
// cache directory. The cache's own test (video_core_test.cpp) opens a directory of its own.
[[maybe_unused]] const bool no_disk_cache = (Storage::pipeline_cache_enabled = false);

// Selects lavapipe unless the caller chose drivers, and returns why video_core can't run, or an
// empty string. Asks the plain loader first, so that a missing loader or device skips instead of
// failing an assertion inside video_core.
std::string no_vulkan_reason() {
    ::setenv("VK_LOADER_DRIVERS_SELECT", "*lvp*", 0);
    void* loader = ::dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (loader == nullptr) {
        return "no Vulkan loader";
    }
    std::string reason;
    const auto get_proc =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(::dlsym(loader, "vkGetInstanceProcAddr"));
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(
        get_proc != nullptr ? get_proc(nullptr, "vkCreateInstance") : nullptr);
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create == nullptr || create(&info, nullptr, &instance) != VK_SUCCESS) {
        reason = "no Vulkan instance";
    } else {
        const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
            get_proc(instance, "vkEnumeratePhysicalDevices"));
        uint32_t count = 0;
        enumerate(instance, &count, nullptr);
        if (count == 0) {
            reason = "no Vulkan device";
        }
        reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"))(instance,
                                                                                         nullptr);
    }
    ::dlclose(loader);
    return reason;
}

// What ImGui::Core::Initialize sets up and ~Instance tears down (ImGui::Core::Shutdown), without
// the window parts: the context, the Vulkan backend and the texture worker.
void start_imgui(const Vulkan::Instance& instance) {
    ImGui::CreateContext();
    // Shutdown frees both names with delete[], as Initialize allocates them. No files here.
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().LogFilename = nullptr;
    static constexpr vk::Format format = vk::Format::eB8G8R8A8Unorm;
    ImGui::Vulkan::InitInfo info{};
    info.instance = instance.GetInstance();
    info.physical_device = instance.GetPhysicalDevice();
    info.device = instance.GetDevice();
    info.queue_family = instance.GetPresentQueueFamilyIndex();
    info.queue = instance.GetPresentQueue();
    info.image_count = 2;
    info.min_allocation_size = 1024 * 1024;
    info.pipeline_rendering_create_info.colorAttachmentCount = 1;
    info.pipeline_rendering_create_info.pColorAttachmentFormats = &format;
    ASSERT_TRUE(ImGui::Vulkan::Init(info));
}

vk::ArrayWrapper1D<std::uint8_t, VK_UUID_SIZE> device_uuid(vk::PhysicalDevice device) {
    const auto chain =
        device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
    return chain.get<vk::PhysicalDeviceIDProperties>().deviceUUID;
}

}  // namespace

TEST(VideoCore, CreatesAndDestroysRendererOnLavapipe) {
    if (const std::string reason = no_vulkan_reason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }
    // In the order the presenter (vk_presenter.cpp) and the GNM driver create them, and destroyed
    // in reverse. The GPU thread starts with Liverpool and stops with it.
    Core::MemoryManager memory;
    auto liverpool = std::make_unique<AmdGpu::Liverpool>(memory);
    Frontend::WindowSDL window;
    {
        Vulkan::Instance instance{window, -1};
        EXPECT_TRUE(instance.GetDevice());
        if (std::string(std::getenv("VK_LOADER_DRIVERS_SELECT")) == "*lvp*") {
            EXPECT_EQ(instance.GetDriverID(), vk::DriverId::eMesaLlvmpipe);
        }
        start_imgui(instance);
        {
            Vulkan::Scheduler draw_scheduler{instance};
            Vulkan::Scheduler present_scheduler{instance};
            Vulkan::Scheduler flip_scheduler{instance};
            Vulkan::Runtime runtime{instance, draw_scheduler};
            Vulkan::Rasterizer rasterizer{instance, draw_scheduler, runtime, liverpool.get()};

            // A submission goes through the device and completes.
            const u64 tick = draw_scheduler.CurrentTick();
            draw_scheduler.Finish();
            EXPECT_GT(draw_scheduler.CurrentTick(), tick);
            EXPECT_TRUE(draw_scheduler.IsFree(tick));
        }
    }
    liverpool.reset();
}

// The staging ring keeps its first 12 blocks of 16 MiB however long they are idle (#531): a
// fresh block costs a page fault per page on its first write. The blocks after those go once
// they have been idle for 300 frames.
TEST(VideoCore, StagingRingKeepsItsFirstBlocks) {
    if (const std::string reason = no_vulkan_reason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }
    Core::MemoryManager memory;
    auto liverpool = std::make_unique<AmdGpu::Liverpool>(memory);
    Frontend::WindowSDL window;
    Vulkan::Instance instance{window, -1};
    start_imgui(instance);
    {
        Vulkan::Scheduler scheduler{instance};
        Vulkan::StagingBufferPool pool{instance, scheduler};
        constexpr u64 block = u64{16} << 20;
        constexpr auto type = VideoCore::MemoryType::HostUncached;
        // Whole blocks in one tick that has not completed: each takes a new block.
        for (int i = 0; i < 14; ++i) {
            const auto ref = pool.Request(block, type);
            ASSERT_NE(ref.mapped, nullptr);
            ref.mapped[block - 1] = 1;
        }
        EXPECT_EQ(pool.RingBlocks(type), 14u);
        scheduler.Finish();
        for (int frame = 0; frame < 299; ++frame) {
            pool.TickFrame();
        }
        EXPECT_EQ(pool.RingBlocks(type), 14u);
        pool.TickFrame();
        EXPECT_EQ(pool.RingBlocks(type), 12u);
        for (int frame = 0; frame < 1000; ++frame) {
            pool.TickFrame();
        }
        EXPECT_EQ(pool.RingBlocks(type), 12u);
    }
    liverpool.reset();
}

// --device: a name part, in any case, gives the index under which the Presenter's own instance,
// created for the window's system type, holds the named device; no match gives nothing and names
// the devices; no selector leaves the choice to the instance.
TEST(VideoCore, ResolvesTheDeviceSelectorToTheIndexInThePresentersInstance) {
    if (const std::string reason = no_vulkan_reason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }
    Frontend::WindowSDL window;
    const Frontend::WindowSystemType type = window.GetWindowInfo().type;
    std::string why;
    EXPECT_EQ(bb::hle::video::resolve_gpu_id("", type, why), -1);
    // The last device, so that the index is not 0 where there are several.
    vk::PhysicalDeviceProperties last;
    vk::ArrayWrapper1D<std::uint8_t, VK_UUID_SIZE> last_uuid;
    {
        const vk::UniqueInstance instance = Vulkan::CreateInstance(type, {});
        const auto [result, devices] = instance->enumeratePhysicalDevices();
        ASSERT_EQ(result, vk::Result::eSuccess);
        ASSERT_FALSE(devices.empty());
        last = devices.back().getProperties();
        last_uuid = device_uuid(devices.back());
    }
    std::string name = last.deviceName.data();
    for (char& c : name) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    const std::optional<std::int32_t> id = bb::hle::video::resolve_gpu_id(name, type, why);
    ASSERT_TRUE(id.has_value()) << why;
    {
        // The instance the Presenter creates with that index (vk_presenter.cpp) uses this device.
        Vulkan::Instance instance{window, *id};
        start_imgui(instance);  // ~Instance shuts ImGui down
        const vk::PhysicalDeviceProperties chosen = instance.GetPhysicalDevice().getProperties();
        EXPECT_STRCASEEQ(chosen.deviceName.data(), last.deviceName.data());
        EXPECT_EQ(device_uuid(instance.GetPhysicalDevice()), last_uuid);
    }

    EXPECT_EQ(bb::hle::video::resolve_gpu_id("no such device 0x5ca1ab1e", type, why),
              std::nullopt);
    EXPECT_NE(why.find(last.deviceName.data()), std::string::npos) << why;
}

// The disk cache across runs: the first run writes it, the next loads it, and a cache that is
// truncated, damaged, of an older schema or from another driver is dropped and rebuilt without a
// crash, with one warning, and the run after that loads clean again.
TEST(VideoCore, PipelineCacheSurvivesDamageAndOldVersions) {
    if (const std::string reason = no_vulkan_reason(); !reason.empty()) {
        GTEST_SKIP() << reason;
    }
    namespace fs = std::filesystem;
    const fs::path dir =
        fs::temp_directory_path() / ("bb-pipeline-cache-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    Core::MemoryManager memory;
    auto liverpool = std::make_unique<AmdGpu::Liverpool>(memory);
    Frontend::WindowSDL window;
    Vulkan::Instance instance{window, -1};
    start_imgui(instance);

    // One run: opens the store on `dir` under `schema`, creates the renderer's PipelineCache and
    // destroys it. Returns how many files the store dropped.
    const auto run = [&](u32 schema) {
        auto& db = Storage::DataBase::Instance();
        EXPECT_TRUE(db.Open(dir, schema));
        u32 dropped = 0;
        {
            Vulkan::Scheduler scheduler{instance};
            Vulkan::PipelineCache cache{instance, scheduler, liverpool.get()};
            dropped = db.DroppedBlobs();
        }
        EXPECT_FALSE(db.IsOpened()); // the destructor saved and closed it
        return dropped;
    };
    const u32 schema = Vulkan::CacheSchema();

    EXPECT_EQ(run(schema), 0u); // cold
    ASSERT_TRUE(fs::exists(dir / "profile.bin"));
    ASSERT_TRUE(fs::exists(dir / "vk_pipeline_cache.vkc"));
    EXPECT_EQ(run(schema), 0u); // warm: everything loads

    // A cache written under another schema (an older ShaderMetaVersion): dropped, then rebuilt.
    EXPECT_EQ(run(schema + 1), 2u); // the driver cache and the profile
    EXPECT_EQ(run(schema + 1), 0u);

    // Truncated and damaged files.
    fs::resize_file(dir / "vk_pipeline_cache.vkc", fs::file_size(dir / "vk_pipeline_cache.vkc") / 2);
    {
        std::fstream f{dir / "profile.bin", std::ios::in | std::ios::out | std::ios::binary};
        f.seekp(-1, std::ios::end);
        f.put('\x7f');
    }
    EXPECT_EQ(run(schema + 1), 2u);
    EXPECT_EQ(run(schema + 1), 0u);

    // A driver cache of another device is not handed to this one: the file is valid, the key
    // inside it is not.
    {
        auto& db = Storage::DataBase::Instance();
        ASSERT_TRUE(db.Open(dir, schema + 1));
        db.Save(Storage::BlobType::DriverCache, "vk_pipeline_cache",
                std::vector<u8>(256, 0xab));
        db.Close();
    }
    {
        auto& db = Storage::DataBase::Instance();
        ASSERT_TRUE(db.Open(dir, schema + 1));
        {
            Vulkan::Scheduler scheduler{instance};
            Vulkan::PipelineCache cache{instance, scheduler, liverpool.get()};
            EXPECT_TRUE(cache.LoadDriverCache().empty());
        }
    }
    EXPECT_EQ(run(schema + 1), 0u);
    fs::remove_all(dir);
}

// The vertex binding syncs only the vertices a direct draw fetches (#531). The index scan gives
// the lowest and highest index that fetches a vertex: Vulkan's restart index (all ones of the
// type) fetches none while primitive restart is on, and is an index like any other otherwise.
TEST(VideoCore, IndexScanSkipsOnlyTheRestartIndex) {
    using Bounds = std::pair<s64, s64>;
    const std::vector<u16> short_indices = {7, 0xffff, 3, 9, 0xffff};
    const auto* shorts = reinterpret_cast<const u8*>(short_indices.data());
    EXPECT_EQ(Vulkan::ScanIndexBounds(shorts, 5, true, true), Bounds(3, 9));
    EXPECT_EQ(Vulkan::ScanIndexBounds(shorts, 5, true, false), Bounds(3, 0xffff));
    EXPECT_EQ(Vulkan::ScanIndexBounds(shorts, 1, true, true), Bounds(7, 7));

    // 0xffff is no restart index for 32-bit indices.
    const std::vector<u32> long_indices = {0xffff, 0xffffffff, 0x10000};
    const auto* longs = reinterpret_cast<const u8*>(long_indices.data());
    EXPECT_EQ(Vulkan::ScanIndexBounds(longs, 3, false, true), Bounds(0xffff, 0x10000));
    EXPECT_EQ(Vulkan::ScanIndexBounds(longs, 3, false, false),
              Bounds(0xffff, 0xffffffff));

    // Only restarts, or no index at all: no vertex (low above high).
    const std::vector<u16> restarts = {0xffff, 0xffff};
    const auto none = Vulkan::ScanIndexBounds(reinterpret_cast<const u8*>(restarts.data()), 2,
                                              true, true);
    EXPECT_GT(none.first, none.second);
    const auto empty = Vulkan::ScanIndexBounds(shorts, 0, true, false);
    EXPECT_GT(empty.first, empty.second);
}

// The bytes of a vertex buffer that the fetch indices first..last read: from first * stride to
// 16 bytes (the largest attribute) or a stride past last * stride, inside the buffer.
TEST(VideoCore, FetchedBytesCoverTheIndicesInsideTheBuffer) {
    using Range = std::pair<u64, u64>;
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, 10, 19), Range(320, 640));
    EXPECT_EQ(Vulkan::FetchedBytes(12, 12 * 100, 10, 19), Range(120, 12 * 19 + 16));
    // Clamped to the buffer, and a first index below 0 (a negative vertexOffset) starts at 0.
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, 90, 200), Range(32 * 90, 32 * 100));
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, -5, 1), Range(0, 64));
    EXPECT_EQ(Vulkan::FetchedBytes(12, 12 * 100, 99, 99), Range(12 * 99, 12 * 100));
    // Stride 0 reads the same element for every index: the buffer whole.
    EXPECT_EQ(Vulkan::FetchedBytes(0, 48, 1000, 2000), Range(0, 48));
    // No index, or every index past the end: no byte.
    const auto none = Range(0, 0);
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, 5, 4), none);
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, 100, 120), none);
    EXPECT_EQ(Vulkan::FetchedBytes(32, 32 * 100, -10, -1), none);
}
