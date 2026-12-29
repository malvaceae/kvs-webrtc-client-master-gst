#include "config.hpp"

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <regex>
#include <stdexcept>
#include <unistd.h>

namespace kvs_master {
namespace {
std::string required(const char *name) {
    const char *value = std::getenv(name);
    if (value == nullptr || !*value)
        throw std::invalid_argument(std::string(name) + " が未設定です");
    return value;
}

std::string path(const char *name) {
    auto value = required(name);
    if (!std::filesystem::path(value).is_absolute() || !std::filesystem::is_regular_file(value) ||
        ::access(value.c_str(), R_OK) != 0)
        throw std::invalid_argument(std::string(name) + " に読み込めるファイルの絶対パスを指定してください");
    return value;
}
}

MediaConfig MediaConfig::from_environment() {
    const auto mode = required("KVS_MASTER_INPUT");
    if (mode == "test")
        return {Input::Test, Encoder::Software, {}, {}};
    MediaConfig media{Input::H264, Encoder::V4l2, required("KVS_MASTER_VIDEO_DEVICE"),
                      required("KVS_MASTER_AUDIO_DEVICE")};
    if (mode == "mjpeg")
        media.input = Input::Mjpeg;
    else if (mode == "yuyv")
        media.input = Input::Yuyv;
    else if (mode != "h264")
        throw std::invalid_argument("KVS_MASTER_INPUT は test、h264、mjpeg、yuyv から選んでください");

    if (media.input != Input::H264) {
        if (auto value = std::getenv("KVS_MASTER_ENCODER")) {
            if (std::string_view(value) == "x264")
                media.encoder = Encoder::Software;
            else if (std::string_view(value) != "v4l2")
                throw std::invalid_argument("KVS_MASTER_ENCODER は v4l2 または x264 を指定してください");
        }
    }
    if (auto value = std::getenv("KVS_MASTER_SPEAKER_DEVICE"))
        media.speaker = value;
    if (auto value = std::getenv("KVS_MASTER_SPEAKER_PCM")) {
        const auto end = value + std::string_view(value).size();
        auto result = std::from_chars(value, end, media.playback_device);
        if (media.speaker.empty() || result.ec != std::errc{} || result.ptr != end)
            throw std::invalid_argument("USBスピーカーとALSAの再生デバイス番号を確認してください");
    }
    // USBの挿し直しで変わる番号を使うと、指定していない機器に切り替わる危険がある。
    const std::regex sound(R"(/dev/snd/by-(id|path)/[^./][^/]*)");
    if (!std::regex_match(media.camera, std::regex(R"(/dev/v4l/by-(id|path)/[^./][^/]*)")) ||
        !std::regex_match(media.microphone, sound) ||
        (!media.speaker.empty() && !std::regex_match(media.speaker, sound)))
        throw std::invalid_argument("USB機器はby-idまたはby-pathの固定パスで指定してください");
    return media;
}

DeviceConfig DeviceConfig::from_environment() {
    DeviceConfig cfg{required("AWS_DEFAULT_REGION"),
                     required("KVS_CHANNEL_NAME"),
                     required("AWS_IOT_CORE_CREDENTIAL_ENDPOINT"),
                     required("AWS_IOT_CORE_THING_NAME"),
                     required("AWS_IOT_CORE_ROLE_ALIAS"),
                     path("AWS_IOT_CORE_CERT"),
                     path("AWS_IOT_CORE_PRIVATE_KEY"),
                     path("AWS_KVS_CACERT_PATH")};
    if (cfg.region != "ap-northeast-1" || !std::regex_match(cfg.thing, std::regex("[A-Za-z0-9:_-]{1,128}")) ||
        !std::regex_match(cfg.alias, std::regex("[A-Za-z0-9_=,@.-]{1,128}")) ||
        !std::regex_match(cfg.channel, std::regex("[A-Za-z0-9_.-]{1,256}")) ||
        !std::regex_match(cfg.endpoint, std::regex("[A-Za-z0-9-]+[.]credentials[.]iot[.]" + cfg.region +
                                                   "[.]amazonaws[.]com")))
        throw std::invalid_argument("リージョン、チャネル名、IoT認証設定を確認してください");
    return cfg;
}
}
