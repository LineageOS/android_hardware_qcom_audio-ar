/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#define LOG_TAG "AHAL_StreamIn_QTI"

#include <aidl/android/hardware/audio/effect/IEffect.h>
#include <android-base/logging.h>
#include <audio_utils/clock.h>
#include <hardware/audio.h>
#include <qti-audio-core/Module.h>
#include <qti-audio-core/ModulePrimary.h>
#include <qti-audio-core/Parameters.h>
#include <qti-audio-core/StreamInPrimary.h>
#include <system/audio.h>

#include <cmath>

using aidl::android::hardware::audio::common::AudioOffloadMetadata;
using aidl::android::hardware::audio::common::SinkMetadata;
using aidl::android::hardware::audio::common::SourceMetadata;
using aidl::android::media::audio::common::AudioDevice;
using aidl::android::media::audio::common::AudioDualMonoMode;
using aidl::android::media::audio::common::AudioLatencyMode;
using aidl::android::media::audio::common::AudioOffloadInfo;
using aidl::android::media::audio::common::AudioPortExt;
using aidl::android::media::audio::common::AudioSource;
using aidl::android::media::audio::common::MicrophoneDynamicInfo;
using aidl::android::media::audio::common::MicrophoneInfo;

using ::aidl::android::hardware::audio::core::IStreamCallback;
using ::aidl::android::hardware::audio::core::IStreamCommon;
using aidl::android::hardware::audio::core::MmapBufferDescriptor;
using ::aidl::android::hardware::audio::core::StreamDescriptor;
using ::aidl::android::hardware::audio::core::VendorParameter;
using ::aidl::android::hardware::audio::effect::Descriptor;
using ::aidl::android::hardware::audio::effect::IEffect;
using ::aidl::android::media::audio::common::AudioDeviceDescription;
using ::aidl::android::media::audio::common::AudioDeviceType;

// uncomment this to enable logging of very verbose logs like burst commands.
// #define VERY_VERBOSE_LOGGING 1

#ifdef AUDIO_FEATURE_ENABLED_GCOV
extern "C" void __gcov_dump(void);
#define GCOV_DUMP() \
    do { \
        LOG(DEBUG) << __func__ << mLogPrefix << "start dump gcov"; \
        __gcov_dump(); \
        LOG(DEBUG) << __func__ << mLogPrefix << "end dump gcov";\
    } while(0)
#else
#define GCOV_DUMP()
#endif

namespace qti::audio::core {

#define READ_RETRY_COUNT 10

std::mutex StreamInPrimary::sinkMetadata_mutex_;

StreamInPrimary::StreamInPrimary(StreamContext&& context, const SinkMetadata& sinkMetadata,
                                 const std::vector<MicrophoneInfo>& microphones)
    : StreamIn(std::move(context), microphones),
      StreamCommonImpl(&(StreamIn::mContext), sinkMetadata),
      mTag(getUsecaseTag(getContext().getMixPortConfig())),
      mTagName(getName(mTag)),
      mFrameSizeBytes(getContext().getFrameSize()),
      mMixPortConfig(getContext().getMixPortConfig()) {
    if (mTag == Usecase::PCM_RECORD) {
        mExt.emplace<PcmRecord>();
    } else if (mTag == Usecase::COMPRESS_CAPTURE) {
        mExt.emplace<CompressCapture>(mMixPortConfig.format.value(),
                                      mMixPortConfig.sampleRate.value().value,
                                      mMixPortConfig.channelMask.value());
    } else if (mTag == Usecase::VOIP_RECORD) {
        mExt.emplace<VoipRecord>();
    } else if (mTag == Usecase::MMAP_RECORD) {
        mExt.emplace<MMapRecord>(this, mMixPortConfig);
    } else if (mTag == Usecase::VOICE_CALL_RECORD) {
        mExt.emplace<VoiceCallRecord>();
    } else if (mTag == Usecase::FAST_RECORD) {
        mExt.emplace<FastRecord>();
    } else if (mTag == Usecase::ULTRA_FAST_RECORD) {
        mExt.emplace<UltraFastRecord>();
    } else if (mTag == Usecase::HOTWORD_RECORD) {
        mExt.emplace<HotwordRecord>();
    }

    /**
     * In HIDL after open input stream there is subsequent call to
     *  update metadata, in AIDL its not present , so doing here.
     */
    updateMetadata(sinkMetadata);

    std::ostringstream os;
    os << " : usecase: " << mTagName;
    os << ", mix port config id:" << mMixPortConfig.id;
    os << ", IoHandle:" << mMixPortConfig.ext.get<AudioPortExt::Tag::mix>().handle << " ";
    mLogPrefix = os.str();

    LOG(DEBUG) << __func__ << mLogPrefix;
}

StreamInPrimary::~StreamInPrimary() {
    cleanupWorker();
    LOG(DEBUG) << __func__ << mLogPrefix;
}

ndk::ScopedAStatus StreamInPrimary::getActiveMicrophones(
        std::vector<MicrophoneDynamicInfo>* _aidl_return) {
    *_aidl_return = mPlatform.getMicrophoneDynamicInfo(mConnectedDevices);
    LOG(VERBOSE) << __func__ << mLogPrefix << " " << ::android::internal::ToString(*_aidl_return);
    return ndk::ScopedAStatus::ok();
}

// start of methods called from IModule
ndk::ScopedAStatus StreamInPrimary::setConnectedDevices(
        const std::vector<::aidl::android::media::audio::common::AudioDevice>& devices) {
    mWorker->setIsConnected(!devices.empty());
    mConnectedDevices = devices;
    std::lock_guard l(mSyncLock);
    return configureConnectedDevices_I();
}

ndk::ScopedAStatus StreamInPrimary::reconfigureConnectedDevices() {
    std::lock_guard l(mSyncLock);
    return configureConnectedDevices_I();
}

ndk::ScopedAStatus StreamInPrimary::configureConnectedDevices_I() {
    auto connectedPalDevices =
            mPlatform.configureAndFetchPalDevices(mMixPortConfig, mTag, mConnectedDevices);
    if (mTag == Usecase::PCM_RECORD || mTag == Usecase::COMPRESS_CAPTURE) {
        mPlatform.configurePalDevices(mMixPortConfig, connectedPalDevices);
        if (mPlatform.getTranslationRecordState()) {
            mPlatform.configurePalDevicesCustomKey(connectedPalDevices, "translate_record");
            LOG(INFO) << __func__ << "setting custom key as translate_record";
        }
    } else if (mTag == Usecase::ULTRA_FAST_RECORD) {
        auto countProxyDevices = std::count_if(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                                               isInputAFEProxyDevice);
        if (countProxyDevices > 0) {
            std::get<UltraFastRecord>(mExt).mIsWFDCapture = true;
            LOG(INFO) << __func__ << mLogPrefix
                      << ": ultra fast record on input AFE proxy (WFD client AHAL CAPTURE)";
        } else {
            std::get<UltraFastRecord>(mExt).mIsWFDCapture = false;
            auto channelCount = getChannelCount(mMixPortConfig.channelMask.value());
            if (channelCount == 2) {
                mPlatform.configurePalDevicesCustomKey(connectedPalDevices, "dual-mic");
            }
        }
    } else if (mTag == Usecase::FAST_RECORD) {
        auto countProxyDevices = std::count_if(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                                               isInputAFEProxyDevice);
        if (countProxyDevices > 0) {
            std::get<FastRecord>(mExt).mIsWFDCapture = true;
            LOG(INFO) << __func__ << mLogPrefix
                      << ": ultra fast record on input AFE proxy (WFD client AHAL CAPTURE)";
        } else {
            std::get<FastRecord>(mExt).mIsWFDCapture = false;
            auto channelCount = getChannelCount(mMixPortConfig.channelMask.value());
            if (channelCount == 2) {
                mPlatform.configurePalDevicesCustomKey(connectedPalDevices, "dual-mic");
            }
        }
    }

    if (this->mPalHandle != nullptr && connectedPalDevices.size() > 0) {
        if (int32_t ret = ::pal_stream_set_device(this->mPalHandle, connectedPalDevices.size(),
                                                  connectedPalDevices.data());
            ret) {
            LOG(ERROR) << __func__ << mLogPrefix << " failed pal_stream_set_device, ret:" << ret;
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
#ifdef OPLUS_OCAI_RECORD
        if (mOcaiRecord) {
            mOcaiRecord->setDevices(mConnectedDevices);
        }
#endif
    }

    auto devicesString = [](std::string prev, const auto& device) {
        return std::move(prev) + ';' + device.toString();
    };

    LOG(DEBUG) << __func__ << mLogPrefix << " stream is connected to devices:"
               << std::accumulate(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                                  std::string(""), devicesString);

    return ndk::ScopedAStatus::ok();
}

void StreamInPrimary::setStreamMicMute(const bool muted) {
    if (mPalHandle == nullptr) {
        return;
    }
    if (!mPlatform.setStreamMicMute(mPalHandle, muted)) {
        LOG(ERROR) << __func__ << mLogPrefix << " failed";
        return;
    }
}

struct BufferConfig StreamInPrimary::getBufferConfig() {
    return mPlatform.getBufferConfig(mMixPortConfig, mTag);
}

ndk::ScopedAStatus StreamInPrimary::createMmapBuffer(MmapBufferDescriptor* desc) {
    if (mTag == Usecase::MMAP_RECORD) {
        return std::get<MMapRecord>(mExt).createOrGetMmapBuffer(desc);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus StreamInPrimary::configureMMapStream(MmapBufferDescriptor* desc,
                                                        int32_t* bufferSizeFrames) {
    std::lock_guard l(mSyncLock);
    if (mTag != Usecase::MMAP_RECORD) {
        LOG(ERROR) << __func__ << mLogPrefix << " cannot call on non-MMAP stream types";
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    auto attr = mPlatform.getPalStreamAttributes(mMixPortConfig, true);
    if (!attr) {
        LOG(ERROR) << __func__ << mLogPrefix << " no pal attributes";
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }
    attr->type = PAL_STREAM_ULTRA_LOW_LATENCY;
    auto palDevices = mPlatform.configureAndFetchPalDevices(mMixPortConfig, mTag, mConnectedDevices,
                                                            true /*dummyDevice*/);

    uint64_t cookie = reinterpret_cast<uint64_t>(this);
    pal_stream_callback palFn = nullptr;
    attr->flags = static_cast<pal_stream_flags_t>(PAL_STREAM_FLAG_MMAP_NO_IRQ);

    if (int32_t ret = ::pal_stream_open(attr.get(), palDevices.size(), palDevices.data(), 0,
                                        nullptr, palFn, cookie, &(this->mPalHandle));
        ret) {
        LOG(ERROR) << __func__ << mLogPrefix
                   << " pal_stream_open failed, ret:" << std::to_string(ret);
        mPalHandle = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    auto bufConfig = getBufferConfig();
    const size_t ringBufSizeInBytes = bufConfig.bufferSize;
    const size_t ringBufCount = bufConfig.bufferCount;

    auto palBufferConfig = mPlatform.getPalBufferConfig(ringBufSizeInBytes, ringBufCount);
    LOG(DEBUG) << __func__ << mLogPrefix << " set pal_stream_set_buffer_size to "
               << std::to_string(ringBufSizeInBytes) << " with count "
               << std::to_string(ringBufCount);
    if (int32_t ret =
                ::pal_stream_set_buffer_size(this->mPalHandle, palBufferConfig.get(), nullptr);
        ret) {
        LOG(ERROR) << __func__ << mLogPrefix
                   << " pal_stream_set_buffer_size failed, ret:" << std::to_string(ret);
        ::pal_stream_close(mPalHandle);
        mPalHandle = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
    }

    std::get<MMapRecord>(mExt).setPalHandle(mPalHandle);

    const auto frameSize = getFrameSizeInBytes(mMixPortConfig.format.value(),
                                mMixPortConfig.channelMask.value());
    auto ret = std::get<MMapRecord>(mExt).createMMapBuffer(frameSize, desc, bufferSizeFrames);
    if (!ret.isOk()) {
        LOG(ERROR) << __func__ << mLogPrefix << " createMMapBuffer failed";
        ::pal_stream_close(mPalHandle);
        mPalHandle = nullptr;
        return ret;
    }

    if (mPlatform.getMicMuteStatus()) {
        setStreamMicMute(true);
    }

    LOG(INFO) << __func__ << mLogPrefix << ": stream is configured with " << mConnectedDevices;

    return ndk::ScopedAStatus::ok();
}

// end of methods called from IModule

// start of driverInterface methods

::android::status_t StreamInPrimary::init() {
    return ::android::OK;
}

::android::status_t StreamInPrimary::drain(StreamDescriptor::DrainMode mode) {
    if (!mPalHandle) {
        LOG(WARNING) << __func__ << mLogPrefix << " stream is not configured";
        return ::android::OK;
    }

    if (mTag == Usecase::MMAP_RECORD) {
        // drain in MMAP is stop
        return stopMMAP();
    }

    return ::android::OK;
}

::android::status_t StreamInPrimary::flush() {
    if (!mPalHandle) {
        LOG(WARNING) << __func__ << mLogPrefix << " stream is not configured";
        return ::android::OK;
    }

    if (mTag == Usecase::MMAP_RECORD) {
        // flush in MMAP is stop
        return stopMMAP();
    }

    return ::android::OK;
}

::android::status_t StreamInPrimary::pause() {
    if (mTag == Usecase::MMAP_RECORD) {
        // pause in MMAP is stop
        return stopMMAP();
    }

    // Todo check whether pause is possible in PAL
    shutdown_I();
    return ::android::OK;
}

void StreamInPrimary::resume() {
    // No op
}

::android::status_t StreamInPrimary::standby() {
    std::lock_guard l(mSyncLock);
    if (!mPalHandle) {
        LOG(WARNING) << __func__ << mLogPrefix << ": stream is not configured ";
        return ::android::OK;
    }

    shutdown_I();
    return ::android::OK;
}

::android::status_t StreamInPrimary::start() {
    LOG(DEBUG) << __func__ << mLogPrefix;
    return ::android::OK;
}

::android::status_t StreamInPrimary::onReadError(const size_t sleepFrameCount) {
    {
        std::lock_guard l(mSyncLock);
        shutdown_I();
    }
    if (mTag == Usecase::COMPRESS_CAPTURE) {
        LOG(ERROR) << __func__ << mLogPrefix << ": cannot afford read failure for compress";
        return ::android::UNEXPECTED_NULL;
    }
    auto& sampleRate = mMixPortConfig.sampleRate.value().value;
    if (sampleRate == 0) {
        LOG(ERROR) << __func__ << mLogPrefix << ": cannot afford read failure, sampleRate is zero";
        return ::android::UNEXPECTED_NULL;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds((sleepFrameCount * 1000) / sampleRate));
    return ::android::OK;
}

::android::status_t StreamInPrimary::transfer(void* buffer, size_t frameCount,
                                              size_t* actualFrameCount, int32_t* latencyMs) {
    int32_t bytesRead = 0;

    if (!mPalHandle) {
        configure();
        if (!mPalHandle) {
            LOG(ERROR) << __func__ << mLogPrefix << ": failed to configure";
            memset(buffer, 0, frameCount * mFrameSizeBytes);
            *actualFrameCount = frameCount;
            return onReadError(frameCount);
        }
    }

    if (frameCount == 0) {
        *actualFrameCount = 0;
        return burstZero();
    }

    pal_buffer palBuffer{};
    palBuffer.buffer = static_cast<uint8_t*>(buffer);
    palBuffer.size = frameCount * mFrameSizeBytes;
#ifdef VERY_VERBOSE_LOGGING
    LOG(VERBOSE) << __func__ << mLogPrefix << ": framecount " << frameCount << " mFrameSizeBytes "
                 << mFrameSizeBytes;
#endif
#ifdef OPLUS_OCAI_RECORD
    mTransferSizeBytes = palBuffer.size;
    if (mOcaiRecord && !mOcaiRecord->prepareTransfer(&palBuffer)) {
        LOG(ERROR) << __func__ << mLogPrefix << ": no record algorithm block in "
                   << mTransferSizeBytes << " bytes";
        memset(buffer, 0, mTransferSizeBytes);
        *actualFrameCount = frameCount;
        return onReadError(frameCount);
    }
#endif
    if (mTag == Usecase::HOTWORD_RECORD &&
        std::get<HotwordRecord>(mExt).isStRecord()) {
        if (std::get<HotwordRecord>(mExt).getPalHandle(mMixPortConfig) != mPalHandle) {
            LOG(DEBUG) << __func__ << mLogPrefix << ": invalid sound trigger stream handle";
        } else {
            int32_t retryCnt = 0;
            do {
                bytesRead = ::pal_stream_read(mPalHandle, &palBuffer);
            } while (bytesRead == 0 && ++retryCnt < READ_RETRY_COUNT);
        }

        if (bytesRead <= 0) {
            /* Send silence buffer to let app know to stop capture session.
             * This would avoid continous read from Audioflinger to HAL.
             */
            memset(palBuffer.buffer, 0, palBuffer.size);
            bytesRead = palBuffer.size;
        }
    } else {
        bytesRead = ::pal_stream_read(mPalHandle, &palBuffer);
    }

    if (mTag == Usecase::COMPRESS_CAPTURE) {
        auto& compressCapture = std::get<CompressCapture>(mExt);
        compressCapture.advanceReadCount();
        *latencyMs = compressCapture.getLatencyMs();
    } else if (mTag == Usecase::PCM_RECORD || mTag == Usecase::HOTWORD_RECORD) {
        *latencyMs = PcmRecord::kCaptureDurationMs;
    }

    if (bytesRead < 0) {
        LOG(ERROR) << __func__ << mLogPrefix << " read failed, ret:" << std::to_string(bytesRead);
        //reset the palBuffer if read error happened to avoid unexpectced noise.
        memset(palBuffer.buffer, 0, palBuffer.size);
#ifdef OPLUS_OCAI_RECORD
        if (mOcaiRecord) {
            memset(buffer, 0, mTransferSizeBytes);
        }
#endif
        *actualFrameCount = frameCount;
         return onReadError(frameCount);
    }
    else {
        *actualFrameCount = static_cast<size_t>(bytesRead) / mFrameSizeBytes;
#ifdef OPLUS_OCAI_RECORD
        if (mOcaiRecord) {
            *actualFrameCount = mOcaiRecord->process(buffer, bytesRead);
        }
#endif
    }

#ifdef VERY_VERBOSE_LOGGING
    LOG(VERBOSE) << __func__ << mLogPrefix << ": bytes read " << bytesRead << ", return frame count "
                 << *actualFrameCount;
#endif

    return ::android::OK;
}

::android::status_t StreamInPrimary::refinePosition(
        ::aidl::android::hardware::audio::core::StreamDescriptor::Reply* reply) {
    if (mTag == Usecase::COMPRESS_CAPTURE) {
        auto& compressCapture = std::get<CompressCapture>(mExt);
        reply->observable.frames = compressCapture.getPositionInFrames();
    } else if (mTag == Usecase::MMAP_RECORD) {
        return std::get<MMapRecord>(mExt).getMMapPosition(reply);
    }
    /* Adjustment accounts for A2dp decoder latency
     * Note: Decoder latency is returned in ms, while platform_source_latency in us.
     */
    pal_param_bta2dp_t* param_bt_a2dp_ptr, param_bt_a2dp;
    param_bt_a2dp_ptr = &param_bt_a2dp;
    size_t size = 0;
    int32_t ret;
    auto countBluetoothA2dpTXDevices =
        std::count_if(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                        isBluetoothA2dpTXDevice);
    auto countBluetoothLETXDevices =
        std::count_if(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                        isBluetoothLETXDevice);
    if (countBluetoothA2dpTXDevices > 0) {
        param_bt_a2dp_ptr->dev_id = PAL_DEVICE_IN_BLUETOOTH_A2DP;
    } else if (countBluetoothLETXDevices > 0) {
        param_bt_a2dp_ptr->dev_id = PAL_DEVICE_IN_BLUETOOTH_BLE;
    } else {
        return ::android::OK;
    }
    ret = pal_get_param(PAL_PARAM_ID_BT_A2DP_DECODER_LATENCY,
        (void**)&param_bt_a2dp_ptr, &size, nullptr);
    if (!ret && size && param_bt_a2dp_ptr && param_bt_a2dp_ptr->latency) {
        reply->observable.timeNs -= param_bt_a2dp_ptr->latency * 1000000LL;
    }
    return ::android::OK;
}

#ifdef PAL_OPLUS_SPEAKER_PROTECTION
static void setVoiceRx(bool aec, bool ns) {
    pal_param_oplus_voice_rx_t voiceRx{
            .effect = aec == ns ? PAL_AUDIO_EFFECT_ECNS
                                : (aec ? PAL_AUDIO_EFFECT_EC : PAL_AUDIO_EFFECT_NS),
            .enable = aec || ns};
    if (::pal_set_param(PAL_PARAM_ID_OPLUS_VOICE_RX, &voiceRx, sizeof(voiceRx))) {
        LOG(ERROR) << __func__ << ": PAL_PARAM_ID_OPLUS_VOICE_RX failed";
    }
}
#endif

void StreamInPrimary::shutdown() {
    std::lock_guard l(mSyncLock);
#ifdef PAL_OPLUS_SPEAKER_PROTECTION
    if (getAudioSource(mMixPortConfig) == AudioSource::VOICE_COMMUNICATION) {
        setVoiceRx(false, false);
    }
#endif
    return shutdown_I();
}

// end of driverInterface methods

// start of StreamCommonInterface methods

void StreamInPrimary::checkHearingAidRoutingForVoice(const Metadata& metadata, bool voiceActive) {

    if (!voiceActive) {
        return;
    }

    std::vector<AudioDevice> devices;
    AudioDevice device;

    device.type.type = AudioDeviceType::OUT_HEARING_AID;
    device.type.connection = AudioDeviceDescription::CONNECTION_WIRELESS;
    devices.push_back(device);

    ::aidl::android::hardware::audio::common::SinkMetadata sinkMetadata =
            std::get<::aidl::android::hardware::audio::common::SinkMetadata>(metadata);

    for (auto& item : sinkMetadata.tracks) {
         if (item.destinationDevice.has_value()) {
             if (item.destinationDevice.value().type.type == AudioDeviceType::OUT_HEARING_AID) {
                 if (auto telephony = mContext.getTelephony().lock()) {
                     LOG(DEBUG) << __func__ << " Hearing aid device , calling voice routing";
                     telephony->setDevices(devices, true);
                 }
                 break;
             }
         }
    }
}

ndk::ScopedAStatus StreamInPrimary::updateMetadataCommon(const Metadata& metadata) {
    if (!isClosed()) {
        if (metadata.index() != mMetadata.index()) {
            LOG(FATAL) << __func__ << mLogPrefix << ": changing metadata variant is not allowed";
        }
        StreamInPrimary::sinkMetadata_mutex_.lock();
        mMetadata = metadata;
        StreamInPrimary::sinkMetadata_mutex_.unlock();
    }
    int callState = mPlatform.getCallState();
    int callMode = mPlatform.getCallMode();
    bool voiceActive = ((callState == 2) || (callMode == 2));

    /**
      * Based on sink metadata of recording session, we might need
      * to update the voice routing if dest device in metadata is
      * hearing aid.
      */
    checkHearingAidRoutingForVoice(metadata, voiceActive);

    StreamInPrimary::sinkMetadata_mutex_.lock();
    setAggregateSinkMetadata(voiceActive);
    StreamInPrimary::sinkMetadata_mutex_.unlock();
    LOG(DEBUG) << __func__ << mLogPrefix;
    return ndk::ScopedAStatus::ok();
}

int32_t StreamInPrimary::setAggregateSinkMetadata(bool voiceActive) {
    ssize_t track_count_total = 0;

    std::vector<record_track_metadata_t> total_tracks;
    sink_metadata_t btSinkMetadata;

    ModulePrimary::inListMutex.lock();
    std::vector<std::weak_ptr<StreamIn>>& inStreams = ModulePrimary::getInStreams();
    // Dont send metadata if voice is active
    if (voiceActive || inStreams.empty()) {
        ModulePrimary::inListMutex.unlock();
        return 0;
    }
    auto removeStreams = [&](std::weak_ptr<StreamIn> streamIn) -> bool {
         if (auto sharedStream = streamIn.lock()) {
            return sharedStream->isClosed();
         }
         return true;
    };

    inStreams.erase(std::remove_if(inStreams.begin(), inStreams.end(), removeStreams),
                    inStreams.end());

    for (auto it = inStreams.begin(); it < inStreams.end(); it++) {
        if (it->lock() && !it->lock()->isClosed()) {
            ::aidl::android::hardware::audio::common::SinkMetadata sinkMetadata;
            it->lock()->getMetadata(sinkMetadata);
            track_count_total += sinkMetadata.tracks.size();
        } else {
        }
    }
    LOG(VERBOSE) << __func__ << mLogPrefix << " trackCount " << track_count_total <<
                " IN streams size " << inStreams.size();
    if (track_count_total == 0) {
        ModulePrimary::inListMutex.unlock();
        return 0;
    }

    total_tracks.resize(track_count_total);
    btSinkMetadata.track_count = track_count_total;
    btSinkMetadata.tracks = total_tracks.data();

    for (auto it = inStreams.begin(); it != inStreams.end(); it++) {
        ::aidl::android::hardware::audio::common::SinkMetadata sinkMetadata;
        if (it->lock()) {
            it->lock()->getMetadata(sinkMetadata);
            for (auto& item : sinkMetadata.tracks) {
                btSinkMetadata.tracks->source = static_cast<audio_source_t>(item.source);
                ++btSinkMetadata.tracks;
            }
        }
    }

    btSinkMetadata.tracks = total_tracks.data();
    pal_set_param(PAL_PARAM_ID_SET_SINK_METADATA, (void*)&btSinkMetadata, 0);
    ModulePrimary::inListMutex.unlock();
    return 0;
}

ndk::ScopedAStatus StreamInPrimary::getVendorParameters(
        const std::vector<std::string>& in_ids, std::vector<VendorParameter>* _aidl_return) {
    if (mTag == Usecase::COMPRESS_CAPTURE) {
        auto& compressCapture = std::get<CompressCapture>(mExt);
        return compressCapture.getVendorParameters(in_ids, _aidl_return);
    }
    if (mTag == Usecase::MMAP_RECORD) {
        auto& mmapRecord = std::get<MMapRecord>(mExt);
        return mmapRecord.getVendorParameters(in_ids, _aidl_return);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus StreamInPrimary::setVendorParameters(
        const std::vector<VendorParameter>& in_parameters, bool in_async) {
    if (mTag == Usecase::COMPRESS_CAPTURE) {
        auto& compressCapture = std::get<CompressCapture>(mExt);
        return compressCapture.setVendorParameters(in_parameters, in_async);
    } else if (mTag == Usecase::MMAP_RECORD) {
        auto& usecase = std::get<MMapRecord>(mExt);
        return usecase.setVendorParameters(in_parameters, in_async);
    }
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus StreamInPrimary::addEffect(const std::shared_ptr<IEffect>& in_effect) {
    if (in_effect == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    Descriptor desc;
    auto status = in_effect->getDescriptor(&desc);
    if (!status.isOk()) {
        LOG(ERROR) << __func__ << mLogPrefix << "error fetching descriptor";
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    const auto& typeUUID = desc.common.id.type;

    if (typeUUID == stringToUuid(Descriptor::EFFECT_TYPE_UUID_AEC)) {
        if (!mAECEnabled) {
            mAECEnabled = true;
            applyEffects();
#ifdef PAL_OPLUS_SPEAKER_PROTECTION
            setVoiceRx(mAECEnabled, mNSEnabled);
#endif
        }
        isECEnabledCount++;
        LOG(VERBOSE) << __func__ << mLogPrefix << " isECEnabledCount:" << isECEnabledCount;
    } else if (typeUUID == stringToUuid(Descriptor::EFFECT_TYPE_UUID_NS)) {
        if (!mNSEnabled) {
            mNSEnabled = true;
            applyEffects();
#ifdef PAL_OPLUS_SPEAKER_PROTECTION
            setVoiceRx(mAECEnabled, mNSEnabled);
#endif
        }
        isNSEnabledCount++;
        LOG(VERBOSE) << __func__ << mLogPrefix << " isNSEnabledCount:" << isNSEnabledCount;
    }

    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus StreamInPrimary::removeEffect(const std::shared_ptr<IEffect>& in_effect) {
    if (in_effect == nullptr) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    Descriptor desc;
    auto status = in_effect->getDescriptor(&desc);
    if (!status.isOk()) {
        LOG(ERROR) << __func__ << mLogPrefix << "error fetching descriptor";
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    const auto& typeUUID = desc.common.id.type;

    if (typeUUID == stringToUuid(Descriptor::EFFECT_TYPE_UUID_AEC)) {
        isECEnabledCount--;
        LOG(VERBOSE) << __func__ << mLogPrefix << " isECEnabledCount:" << isECEnabledCount;
        if (mAECEnabled && !isECEnabledCount) {
            LOG(VERBOSE) << __func__ << mLogPrefix << " removing EC effect";
            mAECEnabled = false;
            applyEffects();
#ifdef PAL_OPLUS_SPEAKER_PROTECTION
            setVoiceRx(mAECEnabled, mNSEnabled);
#endif
        }
    } else if (typeUUID == stringToUuid(Descriptor::EFFECT_TYPE_UUID_NS)) {
        isNSEnabledCount--;
        LOG(VERBOSE) << __func__ << mLogPrefix << " isNSEnabledCount:" << isNSEnabledCount;
        if (mNSEnabled && !isNSEnabledCount) {
            LOG(VERBOSE) << __func__ << mLogPrefix << " removing NS effect";
            mNSEnabled = false;
            applyEffects();
#ifdef PAL_OPLUS_SPEAKER_PROTECTION
            setVoiceRx(mAECEnabled, mNSEnabled);
#endif
        }
    }

    return ndk::ScopedAStatus::ok();
}

// end of StreamCommonInterface methods

size_t StreamInPrimary::getPlatformDelay() const noexcept {
    return 0;
}

void StreamInPrimary::configure() {
    if (hasInputMMapFlag(mMixPortConfig.flags.value())) {
        // this API doesn't handle for MMAP
        return;
    }

    const auto startTime = std::chrono::steady_clock::now();
    auto attr = mPlatform.getPalStreamAttributes(mMixPortConfig, true);
    LOG(INFO) << __func__ << " : configure : Enter";
    std::lock_guard l(mSyncLock);
    auto palDevices = mPlatform.configureAndFetchPalDevices(mMixPortConfig, mTag, mConnectedDevices);
    if (!attr) {
        LOG(ERROR) << __func__ << mLogPrefix << " no pal attributes";
        return;
    }
    if (mTag == Usecase::PCM_RECORD) {
        LOG(DEBUG) << __func__ << " : PCM_RECORD usecase";
        attr->type = PAL_STREAM_DEEP_BUFFER;
        const auto& source = getAudioSource(mMixPortConfig);
        if (source) {
            if (source.value() == AudioSource::ECHO_REFERENCE) {
                attr->type = PAL_STREAM_RAW;
                LOG(INFO) << __func__ << mLogPrefix << ": echo reference capture";
            } else if (source.value() == AudioSource::UNPROCESSED) {
                attr->type = PAL_STREAM_RAW;
                LOG(INFO) << __func__ << mLogPrefix << ": unprocessed capture";
            } else if (source.value() == AudioSource::VOICE_RECOGNITION) {
                attr->type = PAL_STREAM_VOICE_RECOGNITION;
                LOG(INFO) << __func__ << mLogPrefix << ": voice recognition capture";
            } else {
                auto countTelephonyRxDevices =
                     std::count_if(mConnectedDevices.cbegin(), mConnectedDevices.cend(),
                                   isTelephonyRXDevice);
                if (countTelephonyRxDevices > 0) {
                    attr->type = PAL_STREAM_PROXY;
                    attr->info.opt_stream_info.tx_proxy_type = PAL_STREAM_PROXY_TX_TELEPHONY_RX;
                    LOG(DEBUG) << __func__ << mLogPrefix << ": proxy capture for telephony rx";
                }
           }
        }
        if (mPlatform.getTranslationRecordState()) {
            mPlatform.configurePalDevicesCustomKey(palDevices, "translate_record");
            LOG(INFO) << __func__ << ": setting custom key as translate_record";
        }
    } else if (mTag == Usecase::COMPRESS_CAPTURE) {
        attr->type = PAL_STREAM_COMPRESSED;
    } else if (mTag == Usecase::VOIP_RECORD) {
        attr->type = PAL_STREAM_VOIP_TX;
    } else if (mTag == Usecase::VOICE_CALL_RECORD) {
        attr->type = PAL_STREAM_VOICE_CALL_RECORD;
        attr->info.voice_rec_info.record_direction =
                std::get<VoiceCallRecord>(mExt).getRecordDirection(mMixPortConfig);
    } else if (mTag == Usecase::FAST_RECORD) {
        if (std::get<FastRecord>(mExt).mIsWFDCapture) {
            attr->type = PAL_STREAM_PROXY;
            attr->info.opt_stream_info.tx_proxy_type = PAL_STREAM_PROXY_TX_WFD;
        } else {
            attr->type = PAL_STREAM_LOW_LATENCY;
        }
    } else if (mTag == Usecase::ULTRA_FAST_RECORD) {
        if (std::get<UltraFastRecord>(mExt).mIsWFDCapture) {
            attr->type = PAL_STREAM_PROXY;
            attr->info.opt_stream_info.tx_proxy_type = PAL_STREAM_PROXY_TX_WFD;
        } else {
            attr->type = PAL_STREAM_ULTRA_LOW_LATENCY;
            attr->flags = PAL_STREAM_FLAG_MMAP;
        }
    } else if (mTag == Usecase::HOTWORD_RECORD) {
        mPalHandle = std::get<HotwordRecord>(mExt).getPalHandle(mMixPortConfig);
        if (!mPalHandle)
            attr->type = PAL_STREAM_DEEP_BUFFER;
        else
            return;
    } else {
        LOG(ERROR) << __func__ << mLogPrefix << " invalid usecase to configure";
        return;
    }

    LOG(VERBOSE) << __func__ << mLogPrefix << " assigned pal stream type:" << attr->type;

    if (!palDevices.size()) {
        LOG(ERROR) << __func__ << mLogPrefix << " no connected devices on stream!!";
        return;
    }

    if (mTag == Usecase::PCM_RECORD || mTag == Usecase::COMPRESS_CAPTURE) {
        LOG(DEBUG) << __func__ << mLogPrefix << " PalDevices is config";
        mPlatform.configurePalDevices(mMixPortConfig, palDevices);
    }

#ifdef OPLUS_OCAI_RECORD
    if (mTag == Usecase::PCM_RECORD) {
        mOcaiRecord = OcaiRecord::create(mMixPortConfig, mConnectedDevices, mTransferSizeBytes,
                                         attr.get());
    }
#endif

    uint64_t cookie = reinterpret_cast<uint64_t>(this);
    pal_stream_callback palFn = nullptr;

    const auto palOpenApiStartTime = std::chrono::steady_clock::now();
    if (int32_t ret = ::pal_stream_open(attr.get(), palDevices.size(), palDevices.data(), 0,
                                        nullptr, palFn, cookie, &(mPalHandle));
        ret) {
        LOG(ERROR) << __func__ << mLogPrefix << " pal_stream_open failed!!! ret:" << ret;
        mPalHandle = nullptr;
        return;
    }
    const auto palOpenApiEndTime = std::chrono::steady_clock::now();

    auto bufConfig = getBufferConfig();
    if (mTag == Usecase::ULTRA_FAST_RECORD) {
        const size_t durationMs = 1;
        size_t frameSizeInBytes = getFrameSizeInBytes(
                mMixPortConfig.format.value(), mMixPortConfig.channelMask.value());
        bufConfig.bufferSize = durationMs *
                    (mMixPortConfig.sampleRate.value().value /1000) * frameSizeInBytes;
    }
#ifdef OPLUS_OCAI_RECORD
    if (mOcaiRecord) {
        bufConfig.bufferSize = mOcaiRecord->getInputBufferSize();
    }
#endif
    const size_t ringBufSizeInBytes = bufConfig.bufferSize;
    const size_t ringBufCount = bufConfig.bufferCount;
    auto palBufferConfig = mPlatform.getPalBufferConfig(ringBufSizeInBytes, ringBufCount);
    LOG(DEBUG) << __func__ << mLogPrefix << " set pal_stream_set_buffer_size to " << ringBufSizeInBytes
                 << " with count " << ringBufCount;
    if (int32_t ret = ::pal_stream_set_buffer_size(mPalHandle, palBufferConfig.get(), nullptr);
        ret) {
        LOG(ERROR) << __func__ << mLogPrefix << " pal_stream_set_buffer_size failed!!! ret:" << ret;
        ::pal_stream_close(mPalHandle);
        mPalHandle = nullptr;
        return;
    }
    LOG(VERBOSE) << __func__ << mLogPrefix << " pal_stream_set_buffer_size successful";

    if (mTag == Usecase::COMPRESS_CAPTURE) {
        std::get<CompressCapture>(mExt).setPalHandle(mPalHandle);
        if (bool isConfigured = std::get<CompressCapture>(mExt).configureCodecInfo();
            !isConfigured) {
            ::pal_stream_close(mPalHandle);
            mPalHandle = nullptr;
            return;
        }
    }

    const auto palStartApiStartTime = std::chrono::steady_clock::now();
    if (int32_t ret = ::pal_stream_start(this->mPalHandle); ret) {
        LOG(ERROR) << __func__ << mLogPrefix << " pal_stream_start failed!! ret:" << ret;
        ::pal_stream_close(mPalHandle);
        mPalHandle = nullptr;
        return;
    }
    if (attr->type == PAL_STREAM_VOIP_TX && mPlatform.getCallTranslationState()) {
        if (auto telephony = mContext.getTelephony().lock()) {
            telephony->CallTranslationManager("",CALL_TRANSLATION_DIR_TX);
        }
    }
    if (mPlatform.getMicMuteStatus() && !(mPlatform.getTranslationRecordState())) {
        setStreamMicMute(true);
    }
    if (attr->type == PAL_STREAM_VOIP_TX && mPlatform.getTranslationRecordState()) {
        // stream started after the mute state was already updated : mostly to handle audioserver restart cases.
        setStreamMicMute(mPlatform.getTranslationTxMuteState());
    }
    const auto palStartApiEndTime = std::chrono::steady_clock::now();

    if (!mEffectsApplied)
        applyEffects();

    LOG(DEBUG) << __func__ << mLogPrefix << " : stream is configured with " << mConnectedDevices;

    const auto endTime = std::chrono::steady_clock::now();
    using FloatMillis = std::chrono::duration<float, std::milli>;
    const float palStreamOpenTimeTaken =
            std::chrono::duration_cast<FloatMillis>(palOpenApiEndTime - palOpenApiStartTime)
                    .count();
    const float palStreamStartTimeTaken =
            std::chrono::duration_cast<FloatMillis>(palStartApiEndTime - palStartApiStartTime)
                    .count();
    const float timeTaken = std::chrono::duration_cast<FloatMillis>(endTime - startTime).count();
    LOG(INFO) << __func__ << mLogPrefix << ": completed in " << timeTaken
              << " ms [pal_stream_open: " << palStreamOpenTimeTaken
              << ", ms pal_stream_start: " << palStreamStartTimeTaken << " ms]";
}

void StreamInPrimary::applyEffects() {
    if (mPalHandle == nullptr) {
        // try to applyEffects after pal_stream_start
        mEffectsApplied = false;
        return;
    }

    /*
     * While enabling/ disabling AEC or NS check the other effect is enabled or not.
     * Take action accordingly. In case AEC is disabled, but NS is still
     * enabled then NS has to be enabled alone, otherwise disable both ECNS
     * This can be decided based on the state of other effect.
     */

    pal_audio_effect_t type = PAL_AUDIO_EFFECT_ECNS;
    bool enable = mAECEnabled || mNSEnabled;

    if (mAECEnabled && mNSEnabled) {
        type = PAL_AUDIO_EFFECT_ECNS;
    } else if (mAECEnabled) {
        type = PAL_AUDIO_EFFECT_EC;
    } else if (mNSEnabled) {
        type = PAL_AUDIO_EFFECT_NS;
    }

    LOG(DEBUG) << __func__ << mLogPrefix << " apply effects aec " << mAECEnabled << " ns "
               << mNSEnabled << " type " << type << " enable " << enable;
    int ret = pal_add_remove_effect(mPalHandle, type, enable);
    mEffectsApplied = (ret == 0);
}

void StreamInPrimary::shutdown_I() {
    LOG(DEBUG) << __func__ << mLogPrefix;

    if (mTag == Usecase::MMAP_RECORD) {
        std::get<MMapRecord>(mExt).setPalHandle(nullptr);
    }

    mEffectsApplied = true;
    if (mPalHandle != nullptr) {
        if (mTag == Usecase::HOTWORD_RECORD && std::get<HotwordRecord>(mExt).isStRecord()) {
            if (std::get<HotwordRecord>(mExt).getPalHandle(mMixPortConfig) == mPalHandle)
                ::pal_stream_set_param(mPalHandle, PAL_PARAM_ID_STOP_BUFFERING, nullptr);
        } else {
            ::pal_stream_stop(mPalHandle);
            ::pal_stream_close(mPalHandle);
        }
    }
    if (mTag == Usecase::COMPRESS_CAPTURE) {
        std::get<CompressCapture>(mExt).setPalHandle(nullptr);
    }
    mPalHandle = nullptr;
#ifdef OPLUS_OCAI_RECORD
    mOcaiRecord.reset();
#endif
    GCOV_DUMP();
}

::android::status_t StreamInPrimary::burstZero() {
    LOG(VERBOSE) << __func__ << mLogPrefix;
    if (mTag == Usecase::MMAP_RECORD) {
        return startMMAP();
    }

    return ::android::OK;
}

::android::status_t StreamInPrimary::startMMAP() {
    auto& mmap = std::get<MMapRecord>(mExt);
    if (auto ret = mmap.start(); ret) {
        LOG(ERROR) << __func__ << mLogPrefix << ": failed";
        return ret;
    }
    return ::android::OK;
}

::android::status_t StreamInPrimary::stopMMAP() {
    auto& mmap = std::get<MMapRecord>(mExt);
    if (auto ret = mmap.stop(); ret) {
        LOG(ERROR) << __func__ << mLogPrefix << ": failed";
        return ret;
    }
    return ::android::OK;
}

} // namespace qti::audio::core
