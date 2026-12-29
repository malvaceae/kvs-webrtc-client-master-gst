#pragma once

#include <string>

namespace kvs_master {
enum class Input { Test, H264, Mjpeg, Yuyv };
enum class Encoder { Software, V4l2 };

struct MediaConfig {
    Input input;
    Encoder encoder;
    std::string camera;
    std::string microphone;
    std::string speaker{};
    unsigned playback_device = 0;
    bool has_output() const {
        return input == Input::Test || !speaker.empty();
    }
    static MediaConfig from_environment();
};

struct DeviceConfig {
    std::string region, channel, endpoint, thing, alias;
    std::string certificate, key, ca;
    static DeviceConfig from_environment();
};
}
