#include "session.hpp"

#include <cstdlib>
#include <gst/gst.h>
#include <iostream>
#include <libwebsockets.h>
#include <thread>

using namespace kvs_master;
using namespace std::chrono_literals;

namespace {
void expect(bool ok, const char *msg) {
    if (!ok)
        throw std::runtime_error(msg);
}

template <class Operation> void rejected(Operation op) {
    try {
        op();
    } catch (const std::exception &) {
        return;
    }
    throw std::runtime_error("不正な入力が受理されました");
}

void config() {
    unsetenv("KVS_MASTER_INPUT");
    rejected([] { MediaConfig::from_environment(); });
    setenv("KVS_MASTER_INPUT", "mjpeg", 1);
    unsetenv("KVS_MASTER_SPEAKER_DEVICE");
    unsetenv("KVS_MASTER_SPEAKER_PCM");
    setenv("KVS_MASTER_ENCODER", "x264", 1);
    setenv("KVS_MASTER_VIDEO_DEVICE", "/dev/video0", 1);
    setenv("KVS_MASTER_AUDIO_DEVICE", "/dev/snd/by-id/test-mic", 1);
    rejected([] { MediaConfig::from_environment(); });
    setenv("KVS_MASTER_VIDEO_DEVICE", "/dev/v4l/by-id/test-camera", 1);
    auto cfg = MediaConfig::from_environment();
    expect(!cfg.has_output(), "スピーカー未指定で再生が有効です");
    setenv("KVS_MASTER_SPEAKER_PCM", "1", 1);
    rejected([] { MediaConfig::from_environment(); });
    setenv("KVS_MASTER_SPEAKER_DEVICE", "/dev/snd/by-id/test-speaker", 1);
    auto audio = MediaConfig::from_environment();
    expect(audio.has_output() && audio.playback_device == 1 && audio.speaker.ends_with("test-speaker"),
           "独立した出力機器を設定できません");
    for (auto *number : {"", "-1", "0,1", "2a", "4294967296"}) {
        setenv("KVS_MASTER_SPEAKER_PCM", number, 1);
        rejected([] { MediaConfig::from_environment(); });
    }
    unsetenv("KVS_MASTER_SPEAKER_PCM");
    for (auto *device : {"default", "hw:1,0", "/dev/snd/controlC0", "/dev/snd/by-id/../controlC2"}) {
        setenv("KVS_MASTER_SPEAKER_DEVICE", device, 1);
        rejected([] { MediaConfig::from_environment(); });
    }
    unsetenv("KVS_MASTER_SPEAKER_DEVICE");
    expect(cfg.input == Input::Mjpeg && cfg.encoder == Encoder::Software, "変換設定が一致しません");
    expect(cfg.camera == "/dev/v4l/by-id/test-camera" && cfg.microphone == "/dev/snd/by-id/test-mic",
           "映像と音声の入力設定が一致しません");
    setenv("KVS_MASTER_INPUT", "h264", 1);
    expect(MediaConfig::from_environment().encoder == Encoder::Software, "H.264入力でx264を選べません");
    setenv("KVS_MASTER_ENCODER", "unknown", 1);
    rejected([] { MediaConfig::from_environment(); });
    unsetenv("KVS_MASTER_ENCODER");
    expect(MediaConfig::from_environment().encoder == Encoder::V4l2, "既定のエンコーダーが不正です");
    setenv("KVS_MASTER_AUDIO_DEVICE", "/dev/snd/by-path/test-usb-port", 1);
    expect(MediaConfig::from_environment().microphone.ends_with("test-usb-port"), "ポート指定を受理しません");
    for (auto *mic : {"default", "hw:0", "hw:CARD=1,DEV=0", "hw:CARD=USB,DEV=0", "/dev/snd/controlC0",
                      "/dev/snd/by-id/../controlC2", "hw:CARD=Test,DEV=0 ! fakesink"}) {
        setenv("KVS_MASTER_AUDIO_DEVICE", mic, 1);
        rejected([] { MediaConfig::from_environment(); });
    }
    setenv("KVS_MASTER_INPUT", "test", 1);
    setenv("KVS_MASTER_SPEAKER_DEVICE", "/dev/snd/by-id/test-speaker", 1);
    auto test = MediaConfig::from_environment();
    expect(test.camera.empty() && test.microphone.empty() && test.speaker.empty(),
           "合成入力に実機が設定されています");
}

void queue() {
    Feed feed;
    auto key = std::make_shared<Packet>(Packet{Kind::Video, true, 1, 1, {1}});
    auto delta = std::make_shared<Packet>(Packet{Kind::Video, false, 2, 1, {2}});
    auto audio = std::make_shared<Packet>(Packet{Kind::Audio, false, 3, 1, {3}});
    feed.push(delta);
    feed.push(audio);
    expect(feed.next({}) == audio, "参加時に差分映像を配信しました");
    feed.push(key);
    feed.push(delta);
    expect(feed.next({}) == key && feed.next({}) == delta, "映像順序が不正です");
    feed.request_key = false;
    for (int i = 0; i < 33; ++i)
        feed.push(delta);
    feed.push(audio);
    expect(feed.next({}) == audio && feed.request_key, "過負荷時にキーフレームを要求しません");
    feed.push(key);
    feed.reset();
    feed.push(delta);
    feed.push(audio);
    expect(feed.next({}) == audio, "再接続時に古い映像を配信しました");
    std::stop_source stop;
    stop.request_stop();
    expect(!feed.next(stop.get_token()), "送信待ちをキャンセルできません");
}

void check_video(const Packet &frame) {
    const auto &data = frame.bytes;
    expect(data.size() > 4 && data[0] == 0 && data[1] == 0 &&
               (data[2] == 1 || (data[2] == 0 && data[3] == 1)),
           "Annex B形式ではありません");
    const auto first = data[data[2] == 1 ? 3 : 4] & 0x1f;
    expect(first != 9, "映像の先頭にAUDが残っています");
    if (!frame.key)
        return;
    expect(first == 7, "合成映像のキーフレームがSPSで始まりません");
    bool pps = false;
    for (std::size_t i = 3; i < data.size(); ++i) {
        if (data[i - 3] != 0 || data[i - 2] != 0 || data[i - 1] != 1)
            continue;
        const auto type = data[i] & 0x1f;
        if (type == 8)
            pps = true;
        if (type == 5) {
            expect(pps, "IDRの前にPPSがありません");
            return;
        }
    }
    throw std::runtime_error("キーフレームにIDRがありません");
}

void media() {
    auto cfg = MediaConfig::from_environment();
    Capture video(cfg, Kind::Video), audio(cfg, Kind::Audio);
    int frames = 0, sound = 0, keys = 0;
    std::uint64_t last_video = 0, last_audio = 0;
    auto deadline = Clock::now() + 6s;
    while (Clock::now() < deadline && (frames < 20 || sound < 50)) {
        if (auto p = video.read()) {
            expect(p->timestamp > last_video && p->duration > 0, "映像の時刻が不正です");
            check_video(*p);
            last_video = p->timestamp;
            keys += p->key;
            if (++frames == 8)
                video.request_keyframe();
        }
        if (auto p = audio.read()) {
            expect(p->timestamp > last_audio && !p->key && !p->bytes.empty(), "音声フレームが不正です");
            if (++sound >= 3)
                expect(p->duration == 200000, "Opusが20ms単位ではありません");
            last_audio = p->timestamp;
        }
        std::this_thread::sleep_for(3ms);
    }
    expect(frames >= 20 && sound >= 50 && keys >= 2, "映像、音声またはキーフレームが不足しています");
}

void signaling() {
    bool sent = false;
    Master master(MediaConfig::from_environment(), [&](Signal) { sent = true; });
    RtcConfiguration rtc{};
    rtc.iceTransportPolicy = ICE_TRANSPORT_POLICY_ALL;
    rejected([&] { master.receive({SignalType::Offer, "viewer", "{}"}, &rtc); });
    rejected([&] { master.receive({SignalType::Candidate, "", "{}"}); });
    rejected([&] {
        master.receive({SignalType::Offer, "viewer", std::string(MAX_SIGNALING_MESSAGE_LEN + 1, 'x')}, &rtc);
    });
    master.receive({SignalType::Candidate, "viewer", "{}"});
    master.tick();
    expect(!master.streaming() && !sent, "接続前に撮影を開始しました");
}
}

int main() {
    try {
        gst_init(nullptr, nullptr);
        setenv("AWS_KVS_LOG_LEVEL", "1", 1);
        setenv("DEBUG_LOG_SDP", "1", 1);
        Runtime runtime;
        expect(!std::getenv("AWS_KVS_LOG_LEVEL") && !std::getenv("DEBUG_LOG_SDP"), "詳細ログが有効です");
        lws_set_log_level(LLL_NOTICE | LLL_INFO | LLL_WARN | LLL_ERR, nullptr);
        lwsl_notice("lws-test.example.invalid\n");
        config();
        queue();
        media();
        signaling();
        std::cout << "入力分離、映像、音声、接続前の待機を確認しました\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
