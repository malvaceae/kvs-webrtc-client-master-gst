#include "media.hpp"

#include <gst/app/gstappsink.h>
#include <gst/video/video-event.h>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <regex>
#include <span>
#include <stdexcept>
#include <sys/stat.h>
#include <utility>

namespace kvs_master {
using namespace std::chrono_literals;
namespace {
std::size_t start_code_size(std::span<const std::uint8_t> data) {
    if (data.size() < 4 || data[0] != 0 || data[1] != 0)
        return 0;
    if (data[2] == 1)
        return 3;
    return data.size() >= 5 && data[2] == 0 && data[3] == 1 ? 4 : 0;
}

std::size_t leading_aud_size(GstBuffer *buffer) {
    // 先頭にAUDがあるとAndroidエミュレータで解像度を誤る。フレーム境界はRTPで伝わる。
    std::uint8_t head[11]; // 開始コード2個 (各最大4バイト)、AUDの2バイト、次のNALヘッダー
    const std::span data(head, gst_buffer_extract(buffer, 0, head, sizeof head));
    const auto pos = start_code_size(data);
    if (!pos || data.size() < pos + 2 || data[pos] != 0x09 || (data[pos + 1] & 0x1f) != 0x10)
        return 0;
    return start_code_size(data.subspan(pos + 2)) ? pos + 2 : 0;
}

std::string pipeline(const MediaConfig &cfg, Kind kind) {
    const bool test = cfg.input == Input::Test;
    std::string steps;
    if (kind == Kind::Audio) {
        steps = test ? "audiotestsrc is-live=true wave=sine freq=517 volume=0.1 ! " : "alsasrc name=input ! ";
        steps += "audioconvert ! audioresample ! audio/x-raw,format=S16LE,rate=48000,channels=1 ! "
                 "opusenc bitrate=32000 frame-size=20 audio-type=voice ! ";
    } else {
        steps =
            test ? "videotestsrc is-live=true pattern=ball ! " : "v4l2src name=input do-timestamp=true ! ";
        switch (cfg.input) {
        case Input::H264:
            steps += "video/x-h264,width=1280,height=720,framerate=15/1 ! ";
            break;
        case Input::Mjpeg:
            steps += "image/jpeg,width=1280,height=720,framerate=15/1 ! jpegdec ! ";
            break;
        case Input::Yuyv:
            steps += "video/x-raw,format=YUY2,width=1280,height=720,framerate=15/1 ! ";
            break;
        case Input::Test:
            steps += "video/x-raw,width=1280,height=720,framerate=15/1 ! ";
            break;
        }
        if (cfg.input != Input::H264) {
            steps += "videoconvert ! video/x-raw,format=I420 ! ";
            steps += cfg.encoder == Encoder::Software
                         ? "x264enc tune=zerolatency speed-preset=ultrafast bitrate=1500 bframes=0 "
                           "key-int-max=30 ! "
                         : "v4l2h264enc "
                           "extra-controls=\"controls,video_bitrate=1500000,h264_i_frame_period=30\" ! ";
            steps += "video/x-h264,profile=constrained-baseline,level=(string)3.1 ! ";
        }
        steps += "h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream,alignment=au ! ";
    }
    // エンコード済みの差分フレームを捨てると、次のキーフレームまで復号できない。
    return steps + "appsink name=out sync=false max-buffers=4 wait-on-eos=false";
}
}

struct Capture::Pipeline {
    MediaConfig config;
    GstElement *graph = nullptr;
    GstAppSink *sink = nullptr;
    GstBus *bus = nullptr;
    struct stat mic{};

    std::string microphone() {
        std::error_code ec;
        const auto target = std::filesystem::canonical(config.microphone, ec).string();
        std::smatch card;
        if (ec || !std::regex_match(target, card, std::regex(R"(/dev/snd/controlC([0-9]+))")) ||
            ::stat(target.c_str(), &mic) != 0 || !S_ISCHR(mic.st_mode))
            throw std::runtime_error("マイクを確認できません");
        return "hw:" + card[1].str() + ",0";
    }

    void check_microphone() const {
        // 機器の開閉中にカード番号が再利用されても、別のマイクの音声を送信しない。
        struct stat current{};
        if (::stat(config.microphone.c_str(), &current) != 0 || mic.st_dev != current.st_dev ||
            mic.st_ino != current.st_ino || mic.st_rdev != current.st_rdev)
            throw std::runtime_error("マイクの接続が変わりました");
    }

    void reset() {
        if (graph)
            gst_element_set_state(graph, GST_STATE_NULL);
        if (sink)
            gst_object_unref(std::exchange(sink, nullptr));
        if (bus)
            gst_object_unref(std::exchange(bus, nullptr));
        if (graph)
            gst_object_unref(std::exchange(graph, nullptr));
    }
    ~Pipeline() {
        reset();
    }
};

Capture::Capture(const MediaConfig &config, Kind kind)
    : pipeline_(std::make_unique<Pipeline>()), kind_(kind) {
    pipeline_->config = config;
}
Capture::~Capture() = default;

void Capture::open() {
    auto &p = *pipeline_;
    GError *error = nullptr;
    p.graph = gst_parse_launch(pipeline(p.config, kind_).c_str(), &error);
    if (error || !p.graph) {
        g_clear_error(&error);
        throw std::runtime_error("GStreamerのプラグインと形式を確認してください");
    }
    // ALSAが提供する時計はマイクの再接続でリセットされるため、映像と同じ時計を使う。
    auto clock = gst_system_clock_obtain();
    gst_pipeline_use_clock(GST_PIPELINE(p.graph), clock);
    gst_object_unref(clock);
    if (p.config.input != Input::Test) {
        const auto device = kind_ == Kind::Video ? p.config.camera : p.microphone();
        auto source = gst_bin_get_by_name(GST_BIN(p.graph), "input");
        if (!source)
            throw std::runtime_error("入力元を初期化できません");
        g_object_set(source, "device", device.c_str(), nullptr);
        gst_object_unref(source);
    }
    p.sink = GST_APP_SINK(gst_bin_get_by_name(GST_BIN(p.graph), "out"));
    p.bus = gst_element_get_bus(p.graph);
    if (!p.sink || !p.bus || gst_element_set_state(p.graph, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
        throw std::runtime_error("入力を開始できません");
    last_ = Clock::now();
}

SharedPacket Capture::read() {
    auto &p = *pipeline_;
    const auto now = Clock::now();
    if (now < retry_)
        return {};
    try {
        if (!p.graph)
            open();
        if (auto message = gst_bus_pop_filtered(p.bus, GstMessageType(GST_MESSAGE_ERROR | GST_MESSAGE_EOS))) {
            gst_message_unref(message);
            throw std::runtime_error("入力が終了しました");
        }
        if (now - last_ > 6s)
            throw std::runtime_error("入力が停止しました");
        std::unique_ptr<GstSample, decltype(&gst_sample_unref)> sample(
            gst_app_sink_try_pull_sample(p.sink, 0), gst_sample_unref);
        if (!sample)
            return {};
        if (kind_ == Kind::Audio && p.config.input != Input::Test)
            p.check_microphone();
        if (kind_ == Kind::Video) {
            // SDKがSDPで提示する42e01fと実際のビットストリームを一致させる。
            const auto *caps = gst_sample_get_caps(sample.get());
            const auto *info = caps ? gst_caps_get_structure(caps, 0) : nullptr;
            if (!info || g_strcmp0(gst_structure_get_string(info, "profile"), "constrained-baseline") ||
                g_strcmp0(gst_structure_get_string(info, "level"), "3.1"))
                throw std::runtime_error("H.264はConstrained Baseline Level 3.1で入力してください");
        }
        auto buffer = gst_sample_get_buffer(sample.get());
        if (!buffer || !GST_BUFFER_PTS_IS_VALID(buffer) ||
            GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_CORRUPTED))
            return {};
        const auto time = gst_segment_to_running_time(gst_sample_get_segment(sample.get()), GST_FORMAT_TIME,
                                                      GST_BUFFER_PTS(buffer));
        if (!GST_CLOCK_TIME_IS_VALID(time))
            return {};
        const auto size = gst_buffer_get_size(buffer);
        if (!size || size > 4 * 1024 * 1024)
            throw std::runtime_error("フレームサイズが不正です");
        auto packet = std::make_shared<Packet>();
        packet->kind = kind_;
        packet->key = kind_ == Kind::Video && !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
        // 別パイプラインから届くPTSを共通のクロックに合わせ、nsをSDKの100ns単位に直す。
        packet->timestamp = (gst_element_get_base_time(p.graph) + time) / 100;
        packet->duration = (GST_BUFFER_DURATION_IS_VALID(buffer) ? GST_BUFFER_DURATION(buffer)
                            : kind_ == Kind::Video               ? GST_SECOND / 15
                                                                 : 20 * GST_MSECOND) /
                           100;
        const auto offset = kind_ == Kind::Video ? leading_aud_size(buffer) : 0;
        const auto payload = size - offset;
        packet->bytes.resize(payload);
        if (gst_buffer_extract(buffer, offset, packet->bytes.data(), payload) != payload)
            throw std::runtime_error("フレームの取り出しに失敗しました");
        last_ = now;
        failures_ = 0;
        return packet;
    } catch (const std::runtime_error &error) {
        p.reset();
        if (!failures_)
            std::cerr << (kind_ == Kind::Video ? "映像 " : "音声 ") << error.what() << '\n';
        retry_ = now + 1s * (1 << std::min(failures_, 4u));
        ++failures_;
        return {};
    }
}

void Capture::request_keyframe() {
    auto now = Clock::now();
    if (kind_ == Kind::Video && pipeline_->sink && now - requested_ >= 500ms) {
        gst_element_send_event(GST_ELEMENT(pipeline_->sink),
                               gst_video_event_new_upstream_force_key_unit(GST_CLOCK_TIME_NONE, TRUE, 0));
        requested_ = now;
    }
}

void Feed::push(const SharedPacket &packet) {
    std::lock_guard lock(mutex_);
    if (packets_.size() >= 32) {
        packets_.clear();
        waiting_for_key_ = true;
        request_key = true;
    }
    if (packet->key)
        waiting_for_key_ = false;
    if (packet->kind == Kind::Video && waiting_for_key_)
        return;
    packets_.push_back(packet);
    ready_.notify_one();
}

SharedPacket Feed::next(std::stop_token stop) {
    std::unique_lock lock(mutex_);
    if (!ready_.wait(lock, stop, [&] { return !packets_.empty(); }))
        return {};
    auto packet = std::move(packets_.front());
    packets_.pop_front();
    return packet;
}

void Feed::reset() {
    std::lock_guard lock(mutex_);
    packets_.clear();
    waiting_for_key_ = true;
    request_key = true;
}

Publisher::Publisher(MediaConfig config)
    : worker_([this, config = std::move(config)](std::stop_token stop) {
          while (!stop.stop_requested()) {
              std::unique_lock lock(mutex_);
              if (!ready_.wait(lock, stop, [this] { return !feeds_.empty(); }))
                  return;
              lock.unlock();
              streaming_ = true;
              capture(config, stop);
              streaming_ = false;
          }
      }) {}

void Publisher::attach(Feed &feed) {
    std::lock_guard lock(mutex_);
    feeds_.insert(&feed);
    ready_.notify_one();
}

void Publisher::detach(Feed &feed) {
    std::lock_guard lock(mutex_);
    feeds_.erase(&feed);
    feed.reset();
}

void Publisher::capture(const MediaConfig &config, std::stop_token stop) {
    // 参加・退出時のDNS解決やTURNの解放で、ほかの視聴者の配信を止めない。
    Capture video(config, Kind::Video), audio(config, Kind::Audio);
    auto last_active = Clock::now();
    while (!stop.stop_requested()) {
        auto picture = video.read();
        auto sound = audio.read();
        bool key = false;
        {
            std::lock_guard lock(mutex_);
            if (!feeds_.empty())
                last_active = Clock::now();
            else if (Clock::now() - last_active >= 1s)
                return;
            for (auto *feed : feeds_) {
                key |= feed->request_key.exchange(false);
                if (picture)
                    feed->push(picture);
                if (sound)
                    feed->push(sound);
            }
        }
        if (key)
            video.request_keyframe();
        std::this_thread::sleep_for(4ms);
    }
}
}
