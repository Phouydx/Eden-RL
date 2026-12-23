// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: Copyright 2012 The Android Open Source Project
// SPDX-License-Identifier: GPL-3.0-or-later
// Parts of this implementation were based on:
// https://cs.android.com/android/platform/superproject/+/android-5.1.1_r38:frameworks/native/include/gui/BufferItemConsumer.h

#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

#include "common/common_types.h"
#include "core/hle/service/nvnflinger/consumer_base.h"
#include "core/hle/service/nvnflinger/status.h"

namespace Service::android {

class BufferItem;

/// Lets the compositor learn about new frames. Shared, because a game thread can still be queueing
/// a frame while the compositor shuts down.
class FrameAvailableHook {
public:
    void Set(std::function<void()> callback_) {
        std::scoped_lock lock{mutex};
        callback = std::move(callback_);
    }

    void Notify() {
        std::scoped_lock lock{mutex};
        if (callback) {
            callback();
        }
    }

private:
    std::mutex mutex;
    std::function<void()> callback;
};

class BufferItemConsumer final : public ConsumerBase {
public:
    explicit BufferItemConsumer(std::shared_ptr<BufferQueueConsumer> consumer,
                                std::shared_ptr<FrameAvailableHook> hook = {});
    Status AcquireBuffer(BufferItem* item, std::chrono::nanoseconds present_when,
                         bool wait_for_fence = true);
    Status ReleaseBuffer(const BufferItem& item, const Fence& release_fence);

protected:
    void OnFrameAvailable(const BufferItem& item) override;
    void OnFrameReplaced(const BufferItem& item) override;

private:
    std::shared_ptr<FrameAvailableHook> frame_available_hook;
};

} // namespace Service::android
