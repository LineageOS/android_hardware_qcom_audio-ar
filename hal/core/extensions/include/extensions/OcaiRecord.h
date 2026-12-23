/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#pragma once

#include <PalDefs.h>
#include <aidl/android/media/audio/common/AudioDevice.h>
#include <aidl/android/media/audio/common/AudioPortConfig.h>
#include <aidl/android/media/audio/common/AudioSource.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace qti::audio::core {

struct OcaiContext;
struct OcaiLibrary;

struct OcaiMediaFormat {
    uint32_t sampleRate;
    uint32_t format;
    uint32_t channels;

    bool operator==(const OcaiMediaFormat&) const = default;
};

struct OcaiOps {
    int (*init)(OcaiContext* context);
    int (*process)(OcaiContext* context, void* output, size_t outputBytes, void* input,
                   size_t inputBytes);
    int (*setParam)(OcaiContext* context, int id, const void* data, uint32_t size);
    int (*getParam)(OcaiContext* context, int id, void* data, uint32_t size);
    int (*deinit)(OcaiContext* context);
};

struct OcaiContext {
    const OcaiOps* ops;
    void* callback;
    void* priv;
    OcaiMediaFormat output;
    OcaiMediaFormat input;
    uint32_t flags;
};

class OcaiRecord {
  public:
    static size_t getFrameCount(
            const ::aidl::android::media::audio::common::AudioPortConfig& mixPortConfig,
            const ::aidl::android::media::audio::common::AudioDevice& device, size_t frameCount);

    static std::unique_ptr<OcaiRecord> create(
            const ::aidl::android::media::audio::common::AudioPortConfig& mixPortConfig,
            const std::vector<::aidl::android::media::audio::common::AudioDevice>& devices,
            size_t transferSizeBytes, pal_stream_attributes* attributes);
    ~OcaiRecord();

    size_t getPalBufferSize() const { return mPalBufferSize; }

    void setDevices(
            const std::vector<::aidl::android::media::audio::common::AudioDevice>& devices);

    bool prepareTransfer(pal_buffer* palBuffer);

    size_t process(void* buffer, size_t bytesRead);

  private:
    enum class Device { BUILTIN_MIC, WIRED_HEADSET, USB, BLUETOOTH, OTHER };

    OcaiRecord(const OcaiLibrary& library,
               ::aidl::android::media::audio::common::AudioSource source, Device device,
               const OcaiMediaFormat& output, const OcaiMediaFormat& input,
               size_t outputBufferSize, bool lowLatency);

    static Device getDevice(
            const std::vector<::aidl::android::media::audio::common::AudioDevice>& devices);

    int getProfile_l() const;
    uint32_t getAlgoChannels_l() const;
    void start_l();
    void stop_l();
    size_t dropChannels_l(size_t bytes);

    const OcaiLibrary& mLibrary;
    const ::aidl::android::media::audio::common::AudioSource mSource;
    const OcaiMediaFormat mOutput;
    const OcaiMediaFormat mInput;
    const size_t mOutputBufferSize;
    const bool mLowLatency;

    size_t mInputBufferSize{0};
    size_t mPalBufferSize{0};
    std::mutex mLock;
    std::vector<uint8_t> mBuffer;
    OcaiContext mContext{};
    Device mDevice;
    int mProfile{0};
    bool mStarted{false};
};

} // namespace qti::audio::core
