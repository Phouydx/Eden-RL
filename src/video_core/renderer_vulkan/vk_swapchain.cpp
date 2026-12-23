// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

#ifdef __ANDROID__
#include <android/api-level.h>
#endif

#include "common/logging.h"
#include "common/redline.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"
#include "vulkan/vulkan_core.h"

namespace Vulkan {

namespace {

VkSurfaceFormatKHR ChooseSwapSurfaceFormat(vk::Span<VkSurfaceFormatKHR> formats) {
    if (formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED) {
        VkSurfaceFormatKHR format;
        format.format = VK_FORMAT_B8G8R8A8_UNORM;
        format.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        return format;
    }
    const auto& found = std::find_if(formats.begin(), formats.end(), [](const auto& format) {
        return format.format == VK_FORMAT_B8G8R8A8_UNORM &&
               format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    });
    return found != formats.end() ? *found : formats[0];
}

static VkPresentModeKHR ChooseSwapPresentMode(bool has_imm, bool has_mailbox,
                                              bool has_fifo_relaxed) {
    // Mailbox doesn't lock the application like FIFO (vsync)
    // FIFO present mode locks the framerate to the monitor's refresh rate
    Settings::VSyncMode setting = [has_imm, has_mailbox]() {
        // Choose Mailbox or Immediate if unlocked and those modes are supported
        const auto mode = Settings::values.vsync_mode.GetValue();
        if (Settings::values.use_speed_limit.GetValue() &&
            Settings::values.current_speed_mode.GetValue() != Settings::SpeedMode::Turbo) {
            return mode;
        }
        switch (mode) {
        case Settings::VSyncMode::Fifo:
        case Settings::VSyncMode::FifoRelaxed:
            if (has_mailbox) {
                return Settings::VSyncMode::Mailbox;
            } else if (has_imm) {
                return Settings::VSyncMode::Immediate;
            }
            [[fallthrough]];
        default:
            return mode;
        }
    }();
    if (Settings::LowLatencyActive() && (setting == Settings::VSyncMode::Fifo ||
                                         setting == Settings::VSyncMode::FifoRelaxed)) {
        // FIFO shows every queued image in turn, so each waiting image adds a whole refresh.
        if (has_mailbox) {
            setting = Settings::VSyncMode::Mailbox;
        } else if (has_imm) {
            setting = Settings::VSyncMode::Immediate;
        }
    }
    if (setting == Settings::VSyncMode::Immediate && !has_imm) {
        setting = Settings::VSyncMode::Mailbox;
    }
    if ((setting == Settings::VSyncMode::Mailbox && !has_mailbox) ||
        (setting == Settings::VSyncMode::FifoRelaxed && !has_fifo_relaxed)) {
        setting = Settings::VSyncMode::Fifo;
    }

    switch (setting) {
    case Settings::VSyncMode::Immediate:
        return VK_PRESENT_MODE_IMMEDIATE_KHR;
    case Settings::VSyncMode::Mailbox:
        return VK_PRESENT_MODE_MAILBOX_KHR;
    case Settings::VSyncMode::Fifo:
        return VK_PRESENT_MODE_FIFO_KHR;
    case Settings::VSyncMode::FifoRelaxed:
        return VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    default:
        return VK_PRESENT_MODE_FIFO_KHR;
    }
}

VkExtent2D ChooseSwapExtent(const VkSurfaceCapabilitiesKHR& capabilities, u32 width, u32 height) {
    constexpr auto undefined_size{(std::numeric_limits<u32>::max)()};
    if (capabilities.currentExtent.width != undefined_size) {
        return capabilities.currentExtent;
    }
    VkExtent2D extent;
    extent.width = (std::max)(capabilities.minImageExtent.width,
                            (std::min)(capabilities.maxImageExtent.width, width));
    extent.height = (std::max)(capabilities.minImageExtent.height,
                             (std::min)(capabilities.maxImageExtent.height, height));
    return extent;
}

bool IsDriverPacingResponse() {
    const auto response = Settings::ActiveResponse();
    return response == Settings::RLResponse::LowLatency || response == Settings::RLResponse::Boost;
}

bool IsRetriableDriverPacingCreationError(VkResult result) {
    return result == VK_ERROR_EXTENSION_NOT_PRESENT || result == VK_ERROR_FEATURE_NOT_PRESENT ||
           result == VK_ERROR_INITIALIZATION_FAILED;
}

VkCompositeAlphaFlagBitsKHR ChooseAlphaFlags(const VkSurfaceCapabilitiesKHR& capabilities) {
    if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    } else if (capabilities.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) {
        return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    } else {
        LOG_ERROR(Render_Vulkan, "Unknown composite alpha flags value {:#x}",
                  capabilities.supportedCompositeAlpha);
        return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    }
}

} // Anonymous namespace

Swapchain::Swapchain(
    VkSurfaceKHR_T* surface_,
    const Device& device_,
    Scheduler& scheduler_,
    u32 width_,
    u32 height_)
    : surface(surface_)
    , device{device_}
    , scheduler{scheduler_}
{
    Create(surface, width_, height_);
}

Swapchain::~Swapchain() = default;

bool Swapchain::LoadDriverPacingFunctions() {
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    vkSetLatencySleepModeNV = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(
        dld.vkGetDeviceProcAddr(logical, "vkSetLatencySleepModeNV"));
    vkLatencySleepNV = reinterpret_cast<PFN_vkLatencySleepNV>(
        dld.vkGetDeviceProcAddr(logical, "vkLatencySleepNV"));
    vkSetLatencyMarkerNV = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(
        dld.vkGetDeviceProcAddr(logical, "vkSetLatencyMarkerNV"));
    const auto get_timings = reinterpret_cast<PFN_vkGetLatencyTimingsNV>(
        dld.vkGetDeviceProcAddr(logical, "vkGetLatencyTimingsNV"));
    const auto notify_out_of_band = reinterpret_cast<PFN_vkQueueNotifyOutOfBandNV>(
        dld.vkGetDeviceProcAddr(logical, "vkQueueNotifyOutOfBandNV"));
    return vkSetLatencySleepModeNV && vkLatencySleepNV && vkSetLatencyMarkerNV && get_timings &&
           notify_out_of_band;
}

void Swapchain::CreateDriverPacingSemaphore() {
    if (latency_semaphore) {
        return;
    }
    const VkSemaphoreTypeCreateInfo semaphore_type{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = nullptr,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    const VkSemaphoreCreateInfo semaphore_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &semaphore_type,
        .flags = 0,
    };
    latency_semaphore = device.GetLogical().CreateSemaphore(semaphore_ci);
}

void Swapchain::ConfigureDriverPacing() {
    try {
        CreateDriverPacingSemaphore();
    } catch (const vk::Exception& error) {
        if (error.GetResult() == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
            throw;
        }
        if (!latency_fallback_logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Driver pacing unavailable during semaphore initialization: {}; using existing presentation",
                        error.what());
        }
        DisableDriverPacing();
        return;
    }

    const auto response = Settings::ActiveResponse();
    const VkLatencySleepModeInfoNV sleep_mode{
        .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV,
        .pNext = nullptr,
        .lowLatencyMode = VK_TRUE,
        .lowLatencyBoost = response == Settings::RLResponse::Boost ? VK_TRUE : VK_FALSE,
        .minimumIntervalUs = 0,
    };
    const VkResult result =
        vkSetLatencySleepModeNV(*device.GetLogical(), *swapchain, &sleep_mode);
    if (result == VK_ERROR_DEVICE_LOST) {
        device.ReportLoss();
        vk::Check(result);
    }
    if (result != VK_SUCCESS) {
        if (!latency_fallback_logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Driver pacing initialization failed with {}; using existing presentation",
                        string_VkResult(result));
        }
        DisableDriverPacing();
        return;
    }

    latency_state.Activate();
    if (!latency_state.DriverPacing()) {
        DisableDriverPacing();
        return;
    }
    driver_pacing.store(true);
    if (!latency_activation_logged.exchange(true)) {
        LOG_INFO(Render_Vulkan, "Driver pacing activated in {} mode",
                 response == Settings::RLResponse::Boost ? "boost" : "low latency");
    }
}

void Swapchain::DisableDriverPacing() {
    driver_pacing.store(false);
    latency_state.Deactivate();
    if (swapchain && vkSetLatencySleepModeNV) {
        const VkResult result =
            vkSetLatencySleepModeNV(*device.GetLogical(), *swapchain, nullptr);
        if (result != VK_SUCCESS) {
            LOG_DEBUG(Render_Vulkan, "Failed to disable driver pacing cleanly: {}",
                      string_VkResult(result));
        }
    }
}

void Swapchain::BeginLowLatencyFrame() {
    if (!driver_pacing.load() || !latency_state.DriverPacing()) {
        return;
    }

    std::uint64_t frame_id = 0;
    try {
        frame_id = latency_state.BeginFrame(
            [this](std::uint64_t value) {
                const VkLatencySleepInfoNV sleep_info{
                    .sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV,
                    .pNext = nullptr,
                    .signalSemaphore = *latency_semaphore,
                    .value = value,
                };
                const VkResult result =
                    vkLatencySleepNV(*device.GetLogical(), *swapchain, &sleep_info);
                if (result != VK_SUCCESS) {
                    throw vk::Exception(result);
                }
                return true;
            },
            [this](std::uint64_t value) {
                return latency_semaphore.Wait(value, 50'000'000);
            });
    } catch (const vk::Exception& error) {
        if (!latency_error_logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Driver pacing disabled after latency sleep error {}; using existing presentation",
                        string_VkResult(error.GetResult()));
        }
        DisableDriverPacing();
        if (error.GetResult() == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
            throw;
        }
        return;
    }

    if (frame_id == 0) {
        if (!latency_error_logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Driver pacing disabled after latency wait timeout; using existing presentation");
        }
        DisableDriverPacing();
        return;
    }
    Mark(VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
}

void Swapchain::Mark(VkLatencyMarkerNV marker) {
    if (!driver_pacing.load() || !swapchain || !vkSetLatencyMarkerNV) {
        return;
    }
    const std::uint64_t frame_id = latency_state.ActiveFrameId();
    if (!latency_state.CanMark(frame_id)) {
        return;
    }
    const VkSetLatencyMarkerInfoNV marker_info{
        .sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV,
        .pNext = nullptr,
        .presentID = frame_id,
        .marker = marker,
    };
    vkSetLatencyMarkerNV(*device.GetLogical(), *swapchain, &marker_info);
}

void Swapchain::Create(
    VkSurfaceKHR_T* surface_,
    u32 width_,
    u32 height_)
{
    is_outdated = false;
    is_suboptimal = false;
    width = width_;
    height = height_;
    surface = surface_;

    const auto physical_device = device.GetPhysical();
    const auto capabilities{physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface))};
    if (capabilities.maxImageExtent.width == 0 || capabilities.maxImageExtent.height == 0) {
        return;
    }

    Destroy();

    CreateSwapchain(capabilities);
    CreateSemaphores();

    resource_ticks.clear();
    resource_ticks.resize(image_count);
}

bool Swapchain::AcquireNextImage() {
    const VkResult result = device.GetLogical().AcquireNextImageKHR(
        *swapchain, (std::numeric_limits<u64>::max)(), *present_semaphores[frame_index],
        VK_NULL_HANDLE, &image_index);
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        is_suboptimal = true;
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        vk::Check(result);
        break;
    default:
        LOG_ERROR(Render_Vulkan, "vkAcquireNextImageKHR returned {}", string_VkResult(result));
        break;
    }

    const auto wait_with_frame_pacing = [this] {
    if (Settings::LowLatencyActive()) {
        scheduler.Wait(resource_ticks[image_index]);
        return;
    }
    switch (Settings::values.frame_pacing_mode.GetValue()) {
    case Settings::FramePacingMode::Target_Auto:
        scheduler.Wait(resource_ticks[image_index]);
        break;
    case Settings::FramePacingMode::Target_30:
        scheduler.Wait(resource_ticks[image_index], 30.0);
        break;
    case Settings::FramePacingMode::Target_60:
        scheduler.Wait(resource_ticks[image_index], 60.0);
        break;
    case Settings::FramePacingMode::Target_90:
        scheduler.Wait(resource_ticks[image_index], 90.0);
        break;
    case Settings::FramePacingMode::Target_120:
        scheduler.Wait(resource_ticks[image_index], 120.0);
        break;
    }
    };

#ifdef __ANDROID__
    if (android_get_device_api_level() >= 30) {
        scheduler.Wait(resource_ticks[image_index]);
    } else {
        wait_with_frame_pacing();
    }
#else
    wait_with_frame_pacing();
#endif

    resource_ticks[image_index] = scheduler.CurrentTick();

    return is_suboptimal || is_outdated;
}

void Swapchain::Present(VkSemaphore render_semaphore) {
    const auto present_queue{device.GetPresentQueue()};
    const VkPresentInfoKHR present_info{
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .pNext = nullptr,
        .waitSemaphoreCount = render_semaphore ? 1U : 0U,
        .pWaitSemaphores = &render_semaphore,
        .swapchainCount = 1,
        .pSwapchains = swapchain.address(),
        .pImageIndices = &image_index,
        .pResults = nullptr,
    };
    std::scoped_lock lock{scheduler.submit_mutex};
    Mark(VK_LATENCY_MARKER_PRESENT_START_NV);
    const VkResult result = present_queue.Present(present_info);
    Mark(VK_LATENCY_MARKER_PRESENT_END_NV);
    switch (result) {
    case VK_SUCCESS:
        break;
    case VK_SUBOPTIMAL_KHR:
        LOG_DEBUG(Render_Vulkan, "Suboptimal swapchain");
        break;
    case VK_ERROR_OUT_OF_DATE_KHR:
        is_outdated = true;
        break;
    case VK_ERROR_SURFACE_LOST_KHR:
        vk::Check(result);
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Failed to present with error {}", string_VkResult(result));
        break;
    }
    ++frame_index;
    if (frame_index >= image_count) {
        frame_index = 0;
    }
}

void Swapchain::CreateSwapchain(const VkSurfaceCapabilitiesKHR& capabilities) {
    const auto physical_device{device.GetPhysical()};
    const auto formats{physical_device.GetSurfaceFormatsKHR(VkSurfaceKHR(surface))};
    const auto present_modes = physical_device.GetSurfacePresentModesKHR(VkSurfaceKHR(surface));

    has_mailbox = std::find(present_modes.begin(), present_modes.end(), VK_PRESENT_MODE_MAILBOX_KHR)
                  != present_modes.end();
    has_imm = std::find(present_modes.begin(), present_modes.end(),
                        VK_PRESENT_MODE_IMMEDIATE_KHR) != present_modes.end();
    has_fifo_relaxed = std::find(present_modes.begin(), present_modes.end(),
                                 VK_PRESENT_MODE_FIFO_RELAXED_KHR) != present_modes.end();

    const VkCompositeAlphaFlagBitsKHR alpha_flags{ChooseAlphaFlags(capabilities)};
    surface_format = ChooseSwapSurfaceFormat(formats);
    present_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);

    u32 requested_image_count{capabilities.minImageCount + 1};
    // Ensure Triple buffering if possible.
    if (capabilities.maxImageCount > 0) {
        if (requested_image_count > capabilities.maxImageCount) {
            requested_image_count = capabilities.maxImageCount;
        } else {
            requested_image_count =
                (std::max)(requested_image_count, (std::min)(3U, capabilities.maxImageCount));
        }
    } else {
        requested_image_count = (std::max)(requested_image_count, 3U);
    }
    VkSwapchainCreateInfoKHR swapchain_ci{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .pNext = nullptr,
        .flags = 0,
        .surface = VkSurfaceKHR(surface),
        .minImageCount = requested_image_count,
        .imageFormat = surface_format.format,
        .imageColorSpace = surface_format.colorSpace,
        .imageExtent = {},
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
#ifdef ANDROID
        // On Android, do not allow surface rotation to deviate from the frontend.
        .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
#else
        .preTransform = capabilities.currentTransform,
#endif
        .compositeAlpha = alpha_flags,
        .presentMode = present_mode,
        .clipped = VK_FALSE,
        .oldSwapchain = VkSwapchainKHR{},
    };
    const u32 graphics_family{device.GetGraphicsFamily()};
    const u32 present_family{device.GetPresentFamily()};
    const std::array<u32, 2> queue_indices{graphics_family, present_family};
    if (graphics_family != present_family) {
        swapchain_ci.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        swapchain_ci.queueFamilyIndexCount = static_cast<u32>(queue_indices.size());
        swapchain_ci.pQueueFamilyIndices = queue_indices.data();
    }
    // According to Vulkan spec, when using VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR,
    // the base format (imageFormat) MUST be included in pViewFormats
    const std::array view_formats{
        swapchain_ci.imageFormat,  // Base format MUST be first
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_B8G8R8A8_SRGB,
#ifdef ANDROID
        VK_FORMAT_R8G8B8A8_UNORM,  // Android may use RGBA
        VK_FORMAT_R8G8B8A8_SRGB,
#endif
    };
    VkImageFormatListCreateInfo format_list{
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO_KHR,
        .pNext = nullptr,
        .viewFormatCount = static_cast<u32>(view_formats.size()),
        .pViewFormats = view_formats.data(),
    };
    if (device.IsKhrSwapchainMutableFormatEnabled()) {
        format_list.pNext = std::exchange(swapchain_ci.pNext, &format_list);
        swapchain_ci.flags |= VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR;
    }

    VkSwapchainLatencyCreateInfoNV latency_create{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV,
        .pNext = nullptr,
        .latencyModeEnable = VK_TRUE,
    };
    const bool wants_driver_pacing = !latency_state.Failed() && IsDriverPacingResponse() &&
                                     device.SupportsDriverPacing(VkSurfaceKHR(surface),
                                                                 present_mode) &&
                                     LoadDriverPacingFunctions();
    if (wants_driver_pacing) {
        latency_create.pNext = std::exchange(swapchain_ci.pNext, &latency_create);
    } else if (!latency_state.Failed() && IsDriverPacingResponse() &&
               !latency_fallback_logged.exchange(true)) {
        LOG_WARNING(Render_Vulkan,
                    "Driver pacing is unavailable for this surface or present mode; using existing presentation");
    }

    // Request the size again to reduce the possibility of a TOCTOU race condition.
    const auto updated_capabilities = physical_device.GetSurfaceCapabilitiesKHR(VkSurfaceKHR(surface));
    swapchain_ci.imageExtent = ChooseSwapExtent(updated_capabilities, width, height);
    // Don't add code within this and the swapchain creation.
    bool created_with_driver_pacing = false;
    try {
        swapchain = device.GetLogical().CreateSwapchainKHR(swapchain_ci);
        created_with_driver_pacing = wants_driver_pacing;
    } catch (const vk::Exception& error) {
        if (!wants_driver_pacing ||
            !IsRetriableDriverPacingCreationError(error.GetResult())) {
            throw;
        }
        if (!latency_fallback_logged.exchange(true)) {
            LOG_WARNING(Render_Vulkan,
                        "Driver pacing swapchain creation failed with {}; retrying without it",
                        string_VkResult(error.GetResult()));
        }
        swapchain_ci.pNext = latency_create.pNext;
        swapchain = device.GetLogical().CreateSwapchainKHR(swapchain_ci);
    }

    if (created_with_driver_pacing) {
        ConfigureDriverPacing();
    } else {
        driver_pacing.store(false);
        latency_state.Deactivate();
    }

    extent = swapchain_ci.imageExtent;

    images = swapchain.GetImages();
    image_count = static_cast<u32>(images.size());
#ifdef ANDROID
    // Android is already ordered the same as Switch.
    image_view_format = VK_FORMAT_R8G8B8A8_UNORM;
#else
    image_view_format = VK_FORMAT_B8G8R8A8_UNORM;
#endif
}

void Swapchain::CreateSemaphores() {
    present_semaphores.resize(image_count);
    std::ranges::generate(present_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
    render_semaphores.resize(image_count);
    std::ranges::generate(render_semaphores,
                          [this] { return device.GetLogical().CreateSemaphore(); });
}

void Swapchain::Destroy() {
    frame_index = 0;
    latency_state.ResetForRecreation();
    DisableDriverPacing();
    present_semaphores.clear();
    render_semaphores.clear();
    swapchain.reset();
}

bool Swapchain::NeedsPresentModeUpdate() const {
    const auto requested_mode = ChooseSwapPresentMode(has_imm, has_mailbox, has_fifo_relaxed);
    return present_mode != requested_mode;
}

} // namespace Vulkan
