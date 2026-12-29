#pragma once

#include "calls.hpp"
#include "config.hpp"

#include <gst/app/gstappsrc.h>
#include <opus.h>
#include <sys/stat.h>

namespace kvs_master {
class SoundDevice {
  public:
    std::string open(const std::string &link, unsigned device = 0);
    void verify() const;

  private:
    std::string link_;
    struct stat identity_{};
};

class Speaker {
  public:
    Speaker(GstElement *pipeline, const MediaConfig &config);
    ~Speaker();
    Speaker(const Speaker &) = delete;
    Speaker &operator=(const Speaker &) = delete;
    bool contains(GstObject *element) const;
    void start();
    void stop();
    [[nodiscard]] bool play(const Packet &packet);

  private:
    struct Decoder {
        std::unique_ptr<GstAppSrc, decltype(&gst_object_unref)> source{nullptr, gst_object_unref};
        std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder{nullptr, opus_decoder_destroy};
        std::shared_ptr<const Voice> voice;
        std::uint64_t first = 0;
        GstClockTime start = 0;
    };

    const MediaConfig &config_;
    GstBin *pipeline_;
    SoundDevice device_;
    std::unique_ptr<GstElement, decltype(&gst_object_unref)> bin_{nullptr, gst_object_unref};
    std::array<Decoder, max_speakers> inputs_;
    bool running_ = false;
};
}
