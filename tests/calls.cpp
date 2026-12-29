#include "media.hpp"
#include "speaker.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <stdexcept>

using namespace kvs_master;
using namespace std::chrono_literals;

namespace {
void expect(bool ok, const char *message) {
    if (!ok)
        throw std::runtime_error(message);
}

void join(Calls &calls, Caller &caller, const std::string &id) {
    expect(calls.command(caller, "start " + id).empty(), "通話枠の確保に失敗しました");
    expect(calls.poll(caller) == "granted " + id, "許可されませんでした");
    expect(calls.command(caller, "begin " + id) == "active " + id, "発話を開始できません");
}

void permissions() {
    Calls calls;
    Feed a, b, observer;
    a.relay = b.relay = observer.relay = true;
    for (auto bad :
         {"", "start", "start 0", "start 01", "start -5", "start 1 2", "start 4294967296", "begin 1"})
        expect(calls.command(a.caller, bad).empty() && !calls.needed(), "不正な開始要求を受理しました");
    const std::uint8_t silent[]{0xf8, 0xff, 0xfe};
    auto send = [&](Caller &caller, std::uint32_t t) { calls.receive(caller, silent, sizeof silent, t); };
    calls.command(a.caller, "start 1");
    expect(calls.needed() && calls.poll(a.caller).empty(), "出力の準備前に許可が返りました");
    calls.output(true);
    expect(calls.poll(a.caller) == "granted 1", "許可通知が届きません");
    send(a.caller, 0);
    send(a.caller, 960);
    expect(!calls.next(0), "発話開始前の音声が渡りました");
    expect(calls.command(a.caller, "begin 1") == "active 1", "発話の許可がありません");
    join(calls, b.caller, "1");
    expect(calls.command(observer.caller, "start 1") == "busy 1", "3台目を許可しました");
    send(observer.caller, 0);
    send(observer.caller, 960);
    expect(!calls.next(0) && !calls.next(1), "別の接続から送話できました");
    send(a.caller, UINT32_MAX - 959);
    send(a.caller, 0);
    send(a.caller, 0);
    send(a.caller, UINT32_MAX - 959);
    auto first = calls.next(0);
    expect(first && first->duration == 200000 && !calls.next(0), "RTPの周回、順序、重複の処理が不正です");
    a.push(first);
    b.push(first);
    observer.push(first);
    auto marker = std::make_shared<Packet>(Packet{Kind::Audio, false, 0, 1, {}});
    a.push(marker);
    expect(a.next({}) == marker && b.next({}) == first && observer.next({}) == first,
           "音声が送信元に戻ったか、他の参加者へ届きません");
    send(a.caller, 960);
    calls.command(a.caller, "stop 1");
    send(a.caller, 1920);
    expect(!first->voice->valid && !calls.next(0), "終了済みの音声が残りました");
    expect(calls.command(a.caller, "start 1").empty() && calls.poll(a.caller).empty(),
           "古い開始要求が再度許可されました");
    join(calls, observer.caller, "2");
    calls.command(observer.caller, "stop 1");
    expect(calls.command(observer.caller, "ping 2") == "pong 2", "遅延した終了要求で切断されました");
    calls.leave(b.caller);
    const auto previous = Clock::now() - 50ms;
    join(calls, a.caller, "2");
    for (auto t : {2880u, 3840u, 4800u})
        calls.receive(a.caller, silent, sizeof silent, t, previous);
    expect(!calls.next(1), "再開前にSDKが受信した音声が次の通話に混ざりました");
    send(a.caller, 5760);
    send(a.caller, 6720);
    expect(!!calls.next(1), "再開後の音声が届きません");
    send(a.caller, 7680);
    expect(!calls.next(1, Clock::now() + 300ms), "期限切れの音声が届きました");
    const auto timeout = Clock::now() + 8s;
    expect(!calls.needed(timeout) && calls.poll(a.caller, timeout) == "ended 2",
           "応答のない通話が解放されません");
    calls.output(true);
    join(calls, b.caller, "2");
    calls.output(false);
    expect(calls.poll(b.caller) == "ended 2" && !calls.needed(), "出力異常で通話が解放されません");
    const auto request = Clock::now();
    calls.command(b.caller, "start 3", request);
    calls.output(true);
    expect(calls.poll(b.caller, request) == "granted 3", "マイク許可待ちになりません");
    for (int seconds = 5; seconds < 30; seconds += 5)
        calls.command(b.caller, "ping 3", request + std::chrono::seconds(seconds));
    expect(calls.poll(b.caller, request + 30s) == "ended 3", "許可待ちの上限を超えて枠が残りました");
}

class Tone {
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder_{
        opus_encoder_create(48000, 1, OPUS_APPLICATION_AUDIO, nullptr), opus_encoder_destroy};
    unsigned hz_;
    std::uint32_t time_ = 0;

  public:
    explicit Tone(unsigned hz) : hz_(hz) {}
    void send(Calls &calls, Caller &caller) {
        std::array<float, 960> samples;
        for (unsigned i = 0; i < samples.size(); ++i)
            samples[i] = 0.65f * std::sin(2 * std::numbers::pi * hz_ * i / 48000);
        std::uint8_t encoded[1500];
        const int n =
            opus_encode_float(encoder_.get(), samples.data(), samples.size(), encoded, sizeof encoded);
        expect(n > 0, "試験音を生成できません");
        calls.receive(caller, encoded, n, time_);
        time_ += samples.size();
    }
};

struct Meter {
    std::mutex mutex;
    std::vector<std::int16_t> samples;
    std::atomic<unsigned> updates{};

    static GstPadProbeReturn latency(GstPad *, GstPadProbeInfo *info, gpointer context) {
        if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_LATENCY)
            ++static_cast<Meter *>(context)->updates;
        return GST_PAD_PROBE_OK;
    }

    static void handoff(GstElement *, GstBuffer *buffer, GstPad *, gpointer context) {
        auto &meter = *static_cast<Meter *>(context);
        const auto n = gst_buffer_get_size(buffer) / sizeof(std::int16_t);
        std::lock_guard lock(meter.mutex);
        auto prev = meter.samples.size();
        meter.samples.resize(prev + n);
        gst_buffer_extract(buffer, 0, meter.samples.data() + prev, n * sizeof(std::int16_t));
    }

    double amplitude(unsigned hz) {
        std::lock_guard lock(mutex);
        constexpr unsigned length = 9600;
        expect(samples.size() >= length, "スピーカーに音声が届きません");
        double x = 0, y = 0;
        for (unsigned i = 0; i < length; ++i) {
            const auto v = samples[samples.size() - length + i] / 32768.;
            expect(std::abs(v) < .90, "合成後の音量制限が効いていません");
            const auto angle = 2 * std::numbers::pi * hz * i / 48000;
            x += v * std::cos(angle);
            y += v * std::sin(angle);
        }
        return 2 * std::hypot(x, y) / length;
    }
};

void playback() {
    Meter meter;
    MediaConfig config{Input::Test, Encoder::Software, {}, {}};
    std::unique_ptr<GstElement, decltype(&gst_object_unref)> graph(gst_pipeline_new(nullptr),
                                                                   gst_object_unref);
    Speaker speaker(graph.get(), config);
    auto *echo = gst_bin_get_by_name(GST_BIN(graph.get()), "playback_echo");
    expect(echo != nullptr, "エコー参照がありません");
    auto *pad = gst_element_get_static_pad(echo, "src");
    gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, Meter::latency, &meter, nullptr);
    gst_object_unref(pad);
    gst_object_unref(echo);
    auto *out = gst_bin_get_by_name(GST_BIN(graph.get()), "output");
    expect(out != nullptr, "合成音の出力がありません");
    g_object_set(out, "signal-handoffs", TRUE, nullptr);
    g_signal_connect(out, "handoff", G_CALLBACK(Meter::handoff), &meter);
    gst_object_unref(out);
    expect(gst_element_set_state(graph.get(), GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE,
           "出力を開始できません");
    Calls calls;
    Caller a, b;
    Tone first(750), second(1150);
    auto run = [&](bool both) {
        {
            std::lock_guard lock(meter.mutex);
            meter.samples.clear();
        }
        auto until = Clock::now();
        for (int i = 0; i < 35; ++i) {
            if (both)
                first.send(calls, a);
            second.send(calls, b);
            for (unsigned slot = 0; slot < max_speakers; ++slot)
                if (auto packet = calls.next(slot))
                    expect(speaker.play(*packet), "有効な音声を再生できません");
            until += 20ms;
            std::this_thread::sleep_until(until);
        }
        expect(meter.amplitude(1150) > .25, "2台目の試験音が届きません");
        const auto amplitude = meter.amplitude(750);
        expect(both ? amplitude > .25 : amplitude < .03, "1台目の参加と退出が出力に反映されません");
    };
    try {
        speaker.start();
        expect(!speaker.play(Packet{Kind::Audio, false, 0, 200000, {0x02}, std::make_shared<Voice>(a, 0)}),
               "破損したOpusを中継対象にしました");
        calls.output(true);
        join(calls, b, "1");
        run(false);
        expect(meter.updates > 0, "エコー参照に再生遅延が届きません");
        join(calls, a, "1");
        run(true);
        calls.leave(a);
        run(false);
        calls.leave(b);
        speaker.stop();
        meter.updates = 0;
        speaker.start();
        join(calls, a, "2");
        join(calls, b, "2");
        run(true);
        expect(meter.updates > 0, "出力再開後にエコー参照の再生遅延が更新されません");
    } catch (...) {
        speaker.stop();
        gst_element_set_state(graph.get(), GST_STATE_NULL);
        throw;
    }
    speaker.stop();
    gst_element_set_state(graph.get(), GST_STATE_NULL);
}
}

int main() {
    try {
        gst_init(nullptr, nullptr);
        permissions();
        playback();
        std::cout << "通話の許可、中継、スピーカーの出力を確認しました\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
