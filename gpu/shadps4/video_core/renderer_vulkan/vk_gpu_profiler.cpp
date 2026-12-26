// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>

#include "video_core/renderer_vulkan/vk_backend_device.h"
#include "video_core/renderer_vulkan/vk_gpu_profiler.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

namespace Vulkan {

void GpuProfiler::Init(const Instance& instance, Scheduler& scheduler) {
    const char* env = std::getenv("BB_GPU_PROFILE");
    if (!env || env[0] != '1' || instance_ptr) {
        return;
    }
    // The native Metal frame (the default on macOS and iOS) installs no query functions: calling
    // them jumped to 0 (bloodborne-ios#1). The profile needs Vulkan (BB_METAL_FRAME=0 on macOS).
    const auto& d = VULKAN_HPP_DEFAULT_DISPATCHER;
    const char* missing = !d.vkCreateQueryPool       ? "vkCreateQueryPool"
                          : !d.vkResetQueryPool      ? "vkResetQueryPool"
                          : !d.vkGetQueryPoolResults ? "vkGetQueryPoolResults"
                          : !d.vkCmdResetQueryPool   ? "vkCmdResetQueryPool"
                          : !d.vkCmdWriteTimestamp2  ? "vkCmdWriteTimestamp2"
                                                     : nullptr;
    if (missing) {
        std::printf("GPU profile: off (this backend has no %s)\n", missing);
        return;
    }
    instance_ptr = new GpuProfiler(instance, scheduler);
}

GpuProfiler::GpuProfiler(const Instance& instance, Scheduler& scheduler_)
    : device{BackendDevice::From(instance)}, scheduler{scheduler_},
      recorder{scheduler_, BackendDevice::From(instance).GetDescriptorHeap(),
               instance.GetDevice()} {
    pool = device.CreateTimestampQueries(NumSlices * SliceQueries, "GPU profile");
    device.ResetQueries(pool.handle, 0, NumSlices * SliceQueries);
    period_ns = device.GetCapabilities().timestamp_period_ns;
    for (auto& k : keys) {
        k.reserve(SliceQueries);
    }
    std::printf("GPU profile: on (timestamp period %.2f ns)\n", period_ns);
}

void GpuProfiler::WriteTimestamp(u64 key) {
    if (used[slice] + 1 >= SliceQueries) {
        return; // the frame's slice is full: the rest of the frame goes to the last label
    }
    // Outside render passes: radv_CmdWriteTimestamp2 crashed inside some. Marks sit where a
    // pass, dispatch or submission ends anyway.
    recorder.EndPass();
    const u32 query = slice * SliceQueries + used[slice]++;
    keys[slice].push_back(key);
    current = key;
    recorder.WriteTimestamp(pool.native, query, true);
}

void GpuProfiler::BeginFrame() {
    // Close the frame: one more timestamp without a label.
    if (used[slice] > 0 && used[slice] < SliceQueries) {
        recorder.EndPass();
        const u32 query = slice * SliceQueries + used[slice]++;
        recorder.WriteTimestamp(pool.native, query, true);
        pending[slice] = true;
    }
    slice = (slice + 1) % NumSlices;
    // The oldest slice: its frame was submitted four frames ago.
    if (pending[slice]) {
        Collect(slice);
    }
    if (used[slice]) {
        device.ResetQueries(pool.handle, slice * SliceQueries, used[slice]);
    }
    used[slice] = 0;
    keys[slice].clear();
    pending[slice] = false;
    Print();
}

void GpuProfiler::Collect(u32 which) {
    const u32 count = used[which];
    std::vector<u64> stamps(count);
    // Four frames on this is complete unless the GPU lags that far: then wait for it.
    if (!device.ReadQueryResults(pool.handle, which * SliceQueries, stamps, true)) {
        return;
    }
    for (u32 i = 0; i + 1 < count; ++i) {
        const double ms = double(stamps[i + 1] - stamps[i]) * period_ns / 1e6;
        auto& total = totals[keys[which][i]];
        total.ms += ms;
        ++total.segments;
    }
    ++frames;
}

void GpuProfiler::Print() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds(5) || frames == 0) {
        return;
    }
    window = now;
    std::vector<std::pair<u64, Total>> sorted(totals.begin(), totals.end());
    std::ranges::sort(sorted, [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
    double sum = 0;
    for (const auto& [key, total] : sorted) {
        sum += total.ms;
    }
    std::printf("GPU profile: %.2f ms/frame over %llu frames, %zu labels\n", sum / frames,
                static_cast<unsigned long long>(frames), sorted.size());
    for (size_t i = 0; i < std::min<size_t>(sorted.size(), 30); ++i) {
        const auto& [key, total] = sorted[i];
        std::printf("  %6.3f ms/frame %5.1f/frame  %s\n", total.ms / frames,
                    double(total.segments) / frames, described[key].c_str());
    }
    totals.clear();
    frames = 0;
}

} // namespace Vulkan
