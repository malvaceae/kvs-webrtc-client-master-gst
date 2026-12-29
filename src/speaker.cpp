#include "speaker.hpp"

#include <filesystem>
#include <regex>
#include <stdexcept>

namespace kvs_master {
std::string SoundDevice::open(const std::string &link, unsigned device) {
    std::error_code ec;
    const auto target = std::filesystem::canonical(link, ec).string();
    std::smatch card;
    if (ec || !std::regex_match(target, card, std::regex(R"(/dev/snd/controlC([0-9]+))")) ||
        ::stat(target.c_str(), &identity_) != 0 || !S_ISCHR(identity_.st_mode))
        throw std::runtime_error("USB音声機器を確認できません");
    link_ = link;
    return "hw:" + card[1].str() + "," + std::to_string(device);
}

void SoundDevice::verify() const {
    // 開閉中にカード番号が再利用されても、別の機器に音声を渡さない。
    struct stat current{};
    if (::stat(link_.c_str(), &current) != 0 || identity_.st_dev != current.st_dev ||
        identity_.st_ino != current.st_ino || identity_.st_rdev != current.st_rdev)
        throw std::runtime_error("USB音声機器の接続が変わりました");
}

Speaker::Speaker(GstElement *pipeline, const MediaConfig &config)
    : config_(config), pipeline_(GST_BIN(pipeline)) {
    // Opusを復号した後も合成と音量制限が済むまで浮動小数点で扱う。
    std::string graph =
        "audiomixer name=mix ignore-inactive-pads=true start-time-selection=first latency=20000000 ! "
        "audio/x-raw,format=F32LE,rate=48000,channels=1 ! "
        "audiodynamic mode=compressor threshold=0.85 ratio=0 ! audioconvert ! "
        "audio/x-raw,format=S16LE,rate=48000,channels=1 ! webrtcechoprobe name=playback_echo ! ";
    graph += config.input == Input::Test
                 ? "fakesink name=output async=false sync=true "
                 : "audioconvert ! audioresample ! alsasink name=output provide-clock=false async=false "
                   "latency-time=10000 buffer-time=60000 ";
    graph += "audiotestsrc wave=silence is-live=true samplesperbuffer=480 ! "
             "audio/x-raw,format=F32LE,rate=48000,channels=1 ! mix. ";
    for (unsigned i = 0; i < inputs_.size(); ++i) {
        // 有効な入力だけで合成を続けられるよう、無音源の10msを含む遅延幅を通知する。
        graph += "appsrc name=voice" + std::to_string(i) +
                 " is-live=true format=time min-latency=0 max-latency=120000000 max-buffers=6 "
                 "leaky-type=downstream "
                 "caps=audio/x-raw,format=F32LE,rate=48000,channels=1,layout=interleaved ! mix. ";
    }
    GError *error = nullptr;
    bin_.reset(gst_parse_bin_from_description(graph.c_str(), FALSE, &error));
    if (error || !bin_) {
        g_clear_error(&error);
        throw std::runtime_error("スピーカーのプラグインを確認してください");
    }
    gst_object_ref_sink(bin_.get());
    for (unsigned i = 0; i < inputs_.size(); ++i) {
        auto name = "voice" + std::to_string(i);
        inputs_[i].source.reset(GST_APP_SRC(gst_bin_get_by_name(GST_BIN(bin_.get()), name.c_str())));
        if (!inputs_[i].source)
            throw std::runtime_error("スピーカーの入力を設定できません");
    }
    // エコー参照はマイクより先に作成し、出力機器だけを通話中に開く。
    gst_element_set_locked_state(bin_.get(), TRUE);
    if (!gst_bin_add(pipeline_, bin_.get()))
        throw std::runtime_error("スピーカーを追加できません");
}

Speaker::~Speaker() {
    stop();
}

bool Speaker::contains(GstObject *element) const {
    return element == GST_OBJECT(bin_.get()) || gst_object_has_as_ancestor(element, GST_OBJECT(bin_.get()));
}

void Speaker::start() {
    if (!running_) {
        if (config_.input != Input::Test) {
            const auto address = device_.open(config_.speaker, config_.playback_device);
            auto sink = gst_bin_get_by_name(GST_BIN(bin_.get()), "output");
            if (!sink)
                throw std::runtime_error("再生先を確認できません");
            g_object_set(sink, "device", address.c_str(), nullptr);
            gst_object_unref(sink);
        }
        running_ = true;
        if (!gst_element_sync_state_with_parent(bin_.get()))
            throw std::runtime_error("スピーカーを開けません");
        // 親が既に再生中なら、出力を開き直しても初期の遅延設定は再送されない。
        if (!gst_bin_recalculate_latency(pipeline_))
            throw std::runtime_error("スピーカーの再生遅延を設定できません");
    }
    if (config_.input != Input::Test)
        device_.verify();
}

void Speaker::stop() {
    if (!running_)
        return;
    gst_element_set_state(bin_.get(), GST_STATE_NULL);
    running_ = false;
    for (auto &input : inputs_) {
        input.decoder.reset();
        input.voice.reset();
    }
}

bool Speaker::play(const Packet &packet) {
    if (!running_ || !packet.voice || !packet.voice->valid)
        return false;
    auto &input = inputs_.at(packet.voice->slot);
    if (input.voice != packet.voice) {
        input.decoder.reset(opus_decoder_create(48000, 1, nullptr));
        if (!input.decoder)
            throw std::runtime_error("Opusを復号できません");
        input.voice = packet.voice;
        input.start = gst_element_get_current_running_time(bin_.get());
        input.first = packet.timestamp;
    }
    // Opusの1パケットは最大120ms。古い話者の復号状態は引き継がない。
    std::array<float, 5760> pcm;
    const auto count = opus_decode_float(input.decoder.get(), packet.bytes.data(), packet.bytes.size(),
                                         pcm.data(), pcm.size(), 0);
    if (count <= 0 || !packet.voice->valid)
        return false;
    auto *buffer = gst_buffer_new_allocate(nullptr, count * sizeof(float), nullptr);
    if (!buffer)
        throw std::runtime_error("スピーカーのバッファを確保できません");
    gst_buffer_fill(buffer, 0, pcm.data(), count * sizeof(float));
    GST_BUFFER_PTS(buffer) = input.start + (packet.timestamp - input.first) * 100;
    GST_BUFFER_DURATION(buffer) = packet.duration * 100;
    if (gst_app_src_push_buffer(input.source.get(), buffer) != GST_FLOW_OK)
        throw std::runtime_error("スピーカーへ音声を送れません");
    return true;
}
}
