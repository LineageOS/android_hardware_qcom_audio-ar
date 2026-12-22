/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

#define LOG_TAG "AHAL_OcaiRecord"

#include <extensions/OcaiRecord.h>

#include <android-base/logging.h>
#include <dlfcn.h>
#include <libxml/parser.h>
#include <qti-audio-core/AudioUsecase.h>
#include <qti-audio-core/Utils.h>
#include <qti-audio/PlatformConverter.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

using ::aidl::android::media::audio::common::AudioDevice;
using ::aidl::android::media::audio::common::AudioDeviceDescription;
using ::aidl::android::media::audio::common::AudioDeviceType;
using ::aidl::android::media::audio::common::AudioFormatDescription;
using ::aidl::android::media::audio::common::AudioFormatType;
using ::aidl::android::media::audio::common::AudioPortConfig;
using ::aidl::android::media::audio::common::AudioSource;
using ::aidl::android::media::audio::common::PcmType;
using ::qti::audio::PlatformConverter;

namespace qti::audio::core {

namespace {

constexpr char kConfigPath[] = "/odm/etc/audio/OcaiConfig.xml";
constexpr char kLibraryDir[] = "/odm/lib64/";
#define OCAI_PARAMS_PATH "/odm/etc/audio/oprec_audrec_params"
constexpr char kParamsPath[] = OCAI_PARAMS_PATH;

struct AlgoVersion {
    std::string_view prefix;
    std::span<const char* const> calibrationFiles;
    bool undersizesFastBlocks;
};

constexpr const char* kV2CalibrationFiles[] = {
        OCAI_PARAMS_PATH "/2mic/oprec_audrec_2mic_calibration.bin",
};
constexpr const char* kV4CalibrationFiles[] = {
        OCAI_PARAMS_PATH "/oprec_camback_calibration.bin",
        OCAI_PARAMS_PATH "/oprec_record_calibration.bin",
};
constexpr AlgoVersion kAlgoVersions[] = {
        {"OPREC_V2", kV2CalibrationFiles, true},
        {"OPREC_V4", kV4CalibrationFiles, false},
};

constexpr uint32_t kInputSampleRate = 48000;
constexpr uint32_t kUltraLowLatencyPalBufferMs = 1;

constexpr uint32_t kFormatS16 = 0;
constexpr uint32_t kFormatS32 = 1;
constexpr uint32_t kFormatS24 = 3;
constexpr uint32_t kFormatS24Packed = 4;

constexpr int kQueryVersion = 1;
constexpr int kQueryInputFormat = 2;
constexpr int kQueryOutputBufferSize = 3;

constexpr int kParamParamsPath = 0;
constexpr int kParamInstanceConfig = 1;

constexpr int32_t kRecordTypeNormal = 0;
constexpr int32_t kRecordTypeLowLatency = 1;

struct OcaiBufferSize {
    OcaiMediaFormat format;
    uint32_t size;
    uint32_t lowLatency;
};

struct OcaiInstanceConfig {
    int32_t profile;
    int32_t foldAngle;
    int32_t recordType;
    uint8_t fanSpeed;
};

struct Profile {
    const char* name;
    int id;
};

constexpr size_t kProfileNormal = 0;
constexpr size_t kProfileCamcorder = 1;
constexpr size_t kProfileUnprocessed = 2;
constexpr size_t kProfileVoicePerformance = 3;
constexpr size_t kProfileVoiceRecognition = 4;
constexpr size_t kProfilesPerDevice = 5;

constexpr std::array<Profile, 4 * kProfilesPerDevice + 1> kDefaultProfiles = {{
        {"RECORD_PROFILE_MIC_NORMAL", 1},
        {"RECORD_PROFILE_MIC_CAM", 4},
        {"RECORD_PROFILE_MIC_UNPROCESS", 8},
        {"RECORD_PROFILE_MIC_VOICE", 1},
        {"RECORD_PROFILE_MIC_VR", 10},
        {"RECORD_PROFILE_HS_NORMAL", 11},
        {"RECORD_PROFILE_HS_CAM", 14},
        {"RECORD_PROFILE_HS_UNPROCESS", 18},
        {"RECORD_PROFILE_HS_VOICE", 11},
        {"RECORD_PROFILE_HS_VR", 20},
        {"RECORD_PROFILE_USB_NORMAL", 21},
        {"RECORD_PROFILE_USB_CAM", 14},
        {"RECORD_PROFILE_USB_UNPROCESS", 18},
        {"RECORD_PROFILE_USB_VOICE", 11},
        {"RECORD_PROFILE_USB_VR", 20},
        {"RECORD_PROFILE_BT_NORMAL", 23},
        {"RECORD_PROFILE_BT_CAM", 14},
        {"RECORD_PROFILE_BT_UNPROCESS", 18},
        {"RECORD_PROFILE_BT_VOICE", 11},
        {"RECORD_PROFILE_BT_VR", 20},
        {"RECORD_PROFILE_BYPASS", 99},
}};

struct OcaiConfig {
    std::string libraryName;
    uint32_t inputFormat{kFormatS24};
    uint32_t extMicMaxChannels{0};
    std::array<Profile, kDefaultProfiles.size()> profiles{kDefaultProfiles};
};

std::string getAttribute(xmlNodePtr node, const char* name) {
    xmlChar* value = xmlGetProp(node, BAD_CAST name);
    if (value == nullptr) {
        return {};
    }
    std::string attribute(reinterpret_cast<const char*>(value));
    xmlFree(value);
    return attribute;
}

std::optional<uint32_t> getFormat(const std::string& name) {
    if (name == "PCM_FORMAT_S16_LE") {
        return kFormatS16;
    } else if (name == "PCM_FORMAT_S32_LE") {
        return kFormatS32;
    } else if (name == "PCM_FORMAT_S24_LE") {
        return kFormatS24;
    } else if (name == "PCM_FORMAT_S24_3LE") {
        return kFormatS24Packed;
    }
    return std::nullopt;
}

OcaiConfig parseConfig() {
    OcaiConfig config;
    if (access(kConfigPath, R_OK) != 0) {
        return config;
    }
    xmlDocPtr doc = xmlReadFile(kConfigPath, nullptr, 0);
    if (doc == nullptr) {
        LOG(ERROR) << __func__ << ": failed to parse " << kConfigPath;
        return config;
    }
    xmlNodePtr root = xmlDocGetRootElement(doc);
    for (xmlNodePtr node = root ? root->children : nullptr; node != nullptr; node = node->next) {
        if (!xmlStrcmp(node->name, BAD_CAST "recordLibname")) {
            xmlChar* name = xmlNodeGetContent(node);
            if (name != nullptr) {
                config.libraryName = reinterpret_cast<const char*>(name);
                xmlFree(name);
            }
        } else if (!xmlStrcmp(node->name, BAD_CAST "param")) {
            const std::string key = getAttribute(node, "key");
            const std::string value = getAttribute(node, "value");
            if (key == "record_input_format") {
                config.inputFormat = getFormat(value).value_or(config.inputFormat);
            } else if (key == "external_mic_max_channals") {
                config.extMicMaxChannels = std::max(atoi(value.c_str()), 0);
            }
        } else if (!xmlStrcmp(node->name, BAD_CAST "profileID")) {
            const std::string name = getAttribute(node, "name");
            const auto profile =
                    std::find_if(config.profiles.begin(), config.profiles.end(),
                                 [&](const Profile& profile) { return name == profile.name; });
            if (profile != config.profiles.end()) {
                profile->id = atoi(getAttribute(node, "id").c_str());
            }
        }
    }
    xmlFreeDoc(doc);
    return config;
}

size_t getSampleSizeInBytes(uint32_t format) {
    switch (format) {
        case kFormatS16:
            return 2;
        case kFormatS24Packed:
            return 3;
        default:
            return 4;
    }
}

std::optional<PcmType> getPcmType(uint32_t format) {
    switch (format) {
        case kFormatS16:
            return PcmType::INT_16_BIT;
        case kFormatS32:
            return PcmType::INT_32_BIT;
        case kFormatS24:
            return PcmType::FIXED_Q_8_24;
        case kFormatS24Packed:
            return PcmType::INT_24_BIT;
        default:
            return std::nullopt;
    }
}

std::optional<OcaiMediaFormat> getOutputFormat(const AudioPortConfig& mixPortConfig) {
    switch (getUsecaseTag(mixPortConfig)) {
        case Usecase::PCM_RECORD:
        case Usecase::FAST_RECORD:
        case Usecase::ULTRA_FAST_RECORD:
            break;
        default:
            return std::nullopt;
    }

    switch (getAudioSource(mixPortConfig).value_or(AudioSource::DEFAULT)) {
        case AudioSource::DEFAULT:
        case AudioSource::MIC:
        case AudioSource::CAMCORDER:
        case AudioSource::VOICE_RECOGNITION:
        case AudioSource::UNPROCESSED:
        case AudioSource::VOICE_PERFORMANCE:
            break;
        default:
            return std::nullopt;
    }

    OcaiMediaFormat output{};
    output.sampleRate = mixPortConfig.sampleRate.value().value;
    switch (output.sampleRate) {
        case 8000:
        case 11025:
        case 12000:
        case 16000:
        case 22050:
        case 24000:
        case 32000:
        case 44100:
        case 48000:
        case 64000:
        case 88200:
        case 96000:
        case 128000:
        case 176400:
        case 192000:
            break;
        default:
            return std::nullopt;
    }

    const auto& format = mixPortConfig.format.value();
    if (format.type != AudioFormatType::PCM) {
        return std::nullopt;
    }
    switch (format.pcm) {
        case PcmType::INT_16_BIT:
            output.format = kFormatS16;
            break;
        case PcmType::INT_32_BIT:
            output.format = kFormatS32;
            break;
        case PcmType::FIXED_Q_8_24:
            output.format = kFormatS24;
            break;
        case PcmType::INT_24_BIT:
            output.format = kFormatS24Packed;
            break;
        default:
            return std::nullopt;
    }

    output.channels = getChannelCount(mixPortConfig.channelMask.value());
    if (output.channels == 0 || output.channels > 2) {
        return std::nullopt;
    }
    return output;
}

} // namespace

struct OcaiLibrary {
    OcaiConfig config;
    const AlgoVersion* algoVersion;
    int (*create)(OcaiContext* context);
    int (*query)(int command, void* data, uint32_t size);
    int (*destroy)(OcaiContext* context);
};

namespace {

const AlgoVersion* findAlgoVersion(std::string_view version) {
    const auto algoVersion =
            std::find_if(std::begin(kAlgoVersions), std::end(kAlgoVersions),
                         [&](const AlgoVersion& algo) { return version.starts_with(algo.prefix); });
    if (algoVersion == std::end(kAlgoVersions)) {
        LOG(ERROR) << __func__ << ": unsupported version " << version;
        return nullptr;
    }
    for (const char* file : algoVersion->calibrationFiles) {
        if (access(file, R_OK)) {
            LOG(ERROR) << __func__ << ": no " << file;
            return nullptr;
        }
    }
    return algoVersion;
}

std::unique_ptr<const OcaiLibrary> loadLibrary() {
    auto library = std::make_unique<OcaiLibrary>();
    library->config = parseConfig();
    if (library->config.libraryName.empty()) {
        return nullptr;
    }

    const std::string path = kLibraryDir + library->config.libraryName;
    void* handle = dlopen(path.c_str(), RTLD_LAZY);
    if (handle == nullptr) {
        LOG(ERROR) << __func__ << ": failed to load " << path << ": " << dlerror();
        return nullptr;
    }
    library->create = reinterpret_cast<decltype(library->create)>(dlsym(handle, "ocai_create"));
    library->query = reinterpret_cast<decltype(library->query)>(dlsym(handle, "ocai_query"));
    library->destroy =
            reinterpret_cast<decltype(library->destroy)>(dlsym(handle, "ocai_destroy"));

    char version[64] = {};
    if (!library->create || !library->query || !library->destroy ||
        library->query(kQueryVersion, version, sizeof(version)) ||
        !(library->algoVersion = findAlgoVersion(version))) {
        LOG(ERROR) << __func__ << ": unusable library " << path << " " << version;
        dlclose(handle);
        return nullptr;
    }
    LOG(INFO) << __func__ << ": loaded " << path << " " << version;
    return library;
}

const OcaiLibrary* getLibrary() {
    static const std::unique_ptr<const OcaiLibrary> library = loadLibrary();
    return library.get();
}

size_t getOutputBufferSize(const OcaiLibrary& library, const OcaiMediaFormat& output,
                           bool lowLatency) {
    // OPREC V2 sizes these blocks for multiples of 11000 Hz but writes past them.
    if (lowLatency && library.algoVersion->undersizesFastBlocks &&
        output.sampleRate > kInputSampleRate && output.sampleRate % 11025 == 0) {
        return 0;
    }
    OcaiBufferSize bufferSize{};
    bufferSize.format = output;
    bufferSize.lowLatency = lowLatency;
    if (library.query(kQueryOutputBufferSize, &bufferSize, sizeof(bufferSize))) {
        return 0;
    }
    return bufferSize.size;
}

} // namespace

size_t OcaiRecord::getFrameCount(const AudioPortConfig& mixPortConfig, const AudioDevice& device,
                                 size_t frameCount) {
    const auto output = getOutputFormat(mixPortConfig);
    if (!output) {
        return frameCount;
    }
    const bool lowLatency = getUsecaseTag(mixPortConfig) != Usecase::PCM_RECORD;
    if (lowLatency && isInputAFEProxyDevice(device)) {
        return frameCount;
    }
    const OcaiLibrary* library = getLibrary();
    if (library == nullptr) {
        return frameCount;
    }
    const size_t outputBufferSize = getOutputBufferSize(*library, *output, lowLatency);
    if (outputBufferSize == 0) {
        return frameCount;
    }
    return outputBufferSize / (getSampleSizeInBytes(output->format) * output->channels);
}

std::unique_ptr<OcaiRecord> OcaiRecord::create(const AudioPortConfig& mixPortConfig,
                                               const std::vector<AudioDevice>& devices,
                                               size_t transferSizeBytes,
                                               pal_stream_attributes* attributes) {
    const auto output = getOutputFormat(mixPortConfig);
    if (!output || attributes->type == PAL_STREAM_PROXY) {
        return nullptr;
    }
    const OcaiLibrary* library = getLibrary();
    if (library == nullptr) {
        return nullptr;
    }

    const bool lowLatency = attributes->type == PAL_STREAM_LOW_LATENCY ||
                            attributes->type == PAL_STREAM_ULTRA_LOW_LATENCY;
    const size_t outputBufferSize = getOutputBufferSize(*library, *output, lowLatency);
    if (outputBufferSize == 0) {
        LOG(ERROR) << __func__ << ": no output buffer size";
        return nullptr;
    }
    if (transferSizeBytes < outputBufferSize) {
        LOG(WARNING) << __func__ << ": transfer size " << transferSizeBytes
                     << " can't hold a block of " << outputBufferSize;
        return nullptr;
    }

    OcaiMediaFormat input = *output;
    if (getSampleSizeInBytes(input.format) < getSampleSizeInBytes(library->config.inputFormat)) {
        input.format = library->config.inputFormat;
    }
    if (library->query(kQueryInputFormat, &input, sizeof(input))) {
        LOG(ERROR) << __func__ << ": no input format";
        return nullptr;
    }
    const auto inputPcmType = getPcmType(input.format);
    if (!inputPcmType || input.sampleRate != kInputSampleRate ||
        input.channels != output->channels) {
        LOG(ERROR) << __func__ << ": unsupported input format " << input.format << " rate "
                   << input.sampleRate << " channels " << input.channels;
        return nullptr;
    }

    std::unique_ptr<OcaiRecord> record(new OcaiRecord(*library,
            getAudioSource(mixPortConfig).value_or(AudioSource::DEFAULT), getDevice(devices),
            *output, input, outputBufferSize, lowLatency));
    if (library->create(&record->mContext) || record->mContext.ops == nullptr) {
        LOG(ERROR) << __func__ << ": failed to create the algorithm context";
        return nullptr;
    }
    if (attributes->type == PAL_STREAM_ULTRA_LOW_LATENCY) {
        record->mPalBufferSize = kUltraLowLatencyPalBufferMs * input.sampleRate / 1000 *
                                 getSampleSizeInBytes(input.format) * input.channels;
    }
    {
        std::lock_guard l(record->mLock);
        record->start_l();
        if (!record->mStarted) {
            return nullptr;
        }
    }

    auto& mediaConfig = attributes->in_media_config;
    mediaConfig.sample_rate = input.sampleRate;
    if (input.format != output->format) {
        AudioFormatDescription format;
        format.type = AudioFormatType::PCM;
        format.pcm = *inputPcmType;
        mediaConfig.aud_fmt_id = PlatformConverter::getPalFormatId(format);
        mediaConfig.bit_width = PlatformConverter::getBitWidthForAidlPCM(format);
    }
    LOG(INFO) << __func__ << ": low latency " << lowLatency << ", output rate "
              << output->sampleRate << " format " << output->format << " channels "
              << output->channels << " size " << outputBufferSize << ", input rate "
              << input.sampleRate << " format " << input.format << " size "
              << record->mInputBufferSize << ", PAL buffer size " << record->mPalBufferSize;
    return record;
}

OcaiRecord::OcaiRecord(const OcaiLibrary& library, AudioSource source, Device device,
                       const OcaiMediaFormat& output, const OcaiMediaFormat& input,
                       size_t outputBufferSize, bool lowLatency)
    : mLibrary(library),
      mSource(source),
      mOutput(output),
      mInput(input),
      mOutputBufferSize(outputBufferSize),
      mLowLatency(lowLatency),
      mDevice(device) {
    const size_t outputSampleRate =
            (lowLatency || output.sampleRate == 11025) && output.sampleRate % 11025 == 0
                    ? output.sampleRate / 11025 * 11000
                    : output.sampleRate;
    const size_t outputFrames =
            outputBufferSize / (getSampleSizeInBytes(output.format) * output.channels);
    mInputBufferSize = outputFrames * input.sampleRate * input.channels *
                       getSampleSizeInBytes(input.format) / outputSampleRate;
    mPalBufferSize = mInputBufferSize;
    mBuffer.resize(std::max(mInputBufferSize, outputBufferSize));
}

OcaiRecord::~OcaiRecord() {
    std::lock_guard l(mLock);
    stop_l();
    if (mContext.ops != nullptr) {
        mLibrary.destroy(&mContext);
    }
}

OcaiRecord::Device OcaiRecord::getDevice(const std::vector<AudioDevice>& devices) {
    if (devices.size() != 1) {
        return Device::OTHER;
    }
    const auto& type = devices.front().type.type;
    const auto& connection = devices.front().type.connection;
    if (connection.empty()) {
        return type == AudioDeviceType::IN_MICROPHONE ||
                               type == AudioDeviceType::IN_MICROPHONE_BACK
                       ? Device::BUILTIN_MIC
                       : Device::OTHER;
    } else if (connection == AudioDeviceDescription::CONNECTION_USB) {
        return type == AudioDeviceType::IN_DEVICE || type == AudioDeviceType::IN_HEADSET ||
                               type == AudioDeviceType::IN_ACCESSORY
                       ? Device::USB
                       : Device::OTHER;
    } else if (type != AudioDeviceType::IN_HEADSET) {
        return Device::OTHER;
    } else if (connection == AudioDeviceDescription::CONNECTION_ANALOG) {
        return Device::WIRED_HEADSET;
    } else if (connection == AudioDeviceDescription::CONNECTION_BT_SCO ||
               connection == AudioDeviceDescription::CONNECTION_BT_LE) {
        return Device::BLUETOOTH;
    }
    return Device::OTHER;
}

int OcaiRecord::getProfile_l() const {
    const auto& profiles = mLibrary.config.profiles;
    if (mDevice == Device::OTHER) {
        return profiles.back().id;
    }
    size_t profile = kProfileNormal;
    if (mSource == AudioSource::CAMCORDER) {
        profile = kProfileCamcorder;
    } else if (mSource == AudioSource::UNPROCESSED) {
        profile = kProfileUnprocessed;
    } else if (mSource == AudioSource::VOICE_PERFORMANCE) {
        profile = kProfileVoicePerformance;
    } else if (mSource == AudioSource::VOICE_RECOGNITION) {
        profile = kProfileVoiceRecognition;
    }
    return profiles[static_cast<size_t>(mDevice) * kProfilesPerDevice + profile].id;
}

uint32_t OcaiRecord::getAlgoChannels_l() const {
    const uint32_t maxChannels = mLibrary.config.extMicMaxChannels;
    if (mDevice == Device::BUILTIN_MIC || maxChannels == 0) {
        return mInput.channels;
    }
    return std::min(mInput.channels, maxChannels);
}

void OcaiRecord::start_l() {
    const OcaiOps* ops = mContext.ops;
    mContext.output = mOutput;
    mContext.input = mInput;
    mContext.input.channels = getAlgoChannels_l();
    mProfile = getProfile_l();

    if (int ret = ops->setParam(&mContext, kParamParamsPath, kParamsPath, strlen(kParamsPath));
        ret) {
        LOG(ERROR) << __func__ << ": failed to set the params path, ret:" << ret;
    }
    OcaiInstanceConfig instanceConfig{};
    instanceConfig.profile = mProfile;
    instanceConfig.recordType = mLowLatency ? kRecordTypeLowLatency : kRecordTypeNormal;
    if (int ret = ops->setParam(&mContext, kParamInstanceConfig, &instanceConfig,
                                sizeof(instanceConfig));
        ret) {
        LOG(ERROR) << __func__ << ": failed to set the instance config, ret:" << ret;
    }
    if (int ret = ops->init(&mContext); ret) {
        LOG(ERROR) << __func__ << ": failed to init profile " << mProfile << ", ret:" << ret;
        return;
    }
    mStarted = true;
    LOG(INFO) << __func__ << ": profile " << mProfile << " algo channels "
              << mContext.input.channels;
}

void OcaiRecord::setDevices(const std::vector<AudioDevice>& devices) {
    std::lock_guard l(mLock);
    const Device device = getDevice(devices);
    if (mStarted && device == mDevice) {
        return;
    }
    mDevice = device;
    if (mStarted) {
        if (getProfile_l() == mProfile && getAlgoChannels_l() == mContext.input.channels) {
            return;
        }
        stop_l();
    }
    start_l();
}

void OcaiRecord::stop_l() {
    if (!mStarted) {
        return;
    }
    if (int ret = mContext.ops->deinit(&mContext); ret) {
        LOG(ERROR) << __func__ << ": failed to deinit, ret:" << ret;
    }
    mStarted = false;
}

bool OcaiRecord::prepareTransfer(pal_buffer* palBuffer) {
    std::lock_guard l(mLock);
    if ((!mStarted && mInput != mOutput) || palBuffer->size < mOutputBufferSize) {
        return false;
    }
    palBuffer->buffer = mBuffer.data();
    palBuffer->size = mInputBufferSize;
    return true;
}

size_t OcaiRecord::dropChannels_l(size_t bytes) {
    const size_t sampleSize = getSampleSizeInBytes(mInput.format);
    const size_t inputFrameSize = sampleSize * mInput.channels;
    const size_t algoFrameSize = sampleSize * mContext.input.channels;
    const size_t frames = bytes / inputFrameSize;
    for (size_t frame = 1; frame < frames; frame++) {
        memmove(&mBuffer[frame * algoFrameSize], &mBuffer[frame * inputFrameSize], algoFrameSize);
    }
    return frames * algoFrameSize;
}

size_t OcaiRecord::process(void* buffer, size_t bytesRead) {
    std::lock_guard l(mLock);
    bool processed = false;
    if (mStarted) {
        const size_t inputBytes =
                mContext.input.channels < mInput.channels ? dropChannels_l(bytesRead) : bytesRead;
        const int ret = mContext.ops->process(&mContext, buffer, mOutputBufferSize,
                                              mBuffer.data(), inputBytes);
        if (ret) {
            LOG(ERROR) << __func__ << ": failed, ret:" << ret;
        }
        processed = ret == 0;
    }
    if (!processed) {
        if (mInput == mOutput) {
            memcpy(buffer, mBuffer.data(), mOutputBufferSize);
        } else {
            memset(buffer, 0, mOutputBufferSize);
        }
    }
    return std::min(bytesRead * mOutput.sampleRate / mInput.sampleRate /
                            (getSampleSizeInBytes(mInput.format) * mInput.channels),
                    mOutputBufferSize / (getSampleSizeInBytes(mOutput.format) * mOutput.channels));
}

} // namespace qti::audio::core
