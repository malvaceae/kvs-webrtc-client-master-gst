#include "session.hpp"

#include <atomic>
#include <iostream>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace kvs_master {
using namespace std::chrono_literals;
namespace {
constexpr auto max_viewers = 10u;
constexpr auto max_candidates = 64u;

bool offers_calls(std::string_view sdp) {
    unsigned tracks = 0;
    for (auto pos = sdp.find("\nm=audio "); pos != sdp.npos; pos = sdp.find("\nm=audio ", pos + 1))
        ++tracks;
    return tracks == 1 + max_speakers && sdp.find("\nm=application ") != sdp.npos;
}

struct Connection {
    PRtcPeerConnection ptr{};
    ~Connection() {
        if (ptr) {
            closePeerConnection(ptr);
            freePeerConnection(&ptr);
        }
    }
};
}

class Peer {
    std::atomic<RTC_PEER_CONNECTION_STATE> state_{RTC_PEER_CONNECTION_STATE_NEW};
    std::atomic<bool> gathered_{false}, failed_{false};
    std::mutex ice_mutex_;
    std::deque<std::string> candidates_;
    Publisher &publisher_;
    Feed feed_;
    Clock::time_point last_connected_ = Clock::now();
    bool connected_ = false;
    bool trickle_ = false;
    bool answered_ = false;
    PRtcRtpTransceiver video_{}, audio_{};
    std::array<PRtcRtpTransceiver, max_speakers> relays_{};
    std::mutex control_mutex_;
    PRtcDataChannel channel_{};
    std::deque<std::string> commands_;
    bool announced_ = false;
    std::atomic<bool> control_lost_{false};
    double previous_delay_ = 0;
    // 破棄は送信スレッド、接続、コールバックが参照する状態の順に行う。
    Connection conn_;
    std::jthread worker_;

    static void ice(UINT64 context, PCHAR candidate) noexcept {
        auto &self = *reinterpret_cast<Peer *>(context);
        if (!candidate) {
            self.gathered_ = true;
            return;
        }
        try {
            std::lock_guard lock(self.ice_mutex_);
            if (self.candidates_.size() < max_candidates)
                self.candidates_.emplace_back(candidate);
        } catch (...) {
            self.failed_ = true;
        }
    }

    static void control(UINT64 ctx, PRtcDataChannel channel) noexcept {
        auto &self = *reinterpret_cast<Peer *>(ctx);
        if (std::string_view(channel->name) != "talk-v1")
            return;
        std::lock_guard lock(self.control_mutex_);
        if (self.channel_ || !self.publisher_.supports_calls || !self.feed_.relay)
            return;
        if (STATUS_FAILED(dataChannelOnMessage(channel, ctx, command)))
            self.control_lost_ = true;
        else
            self.channel_ = channel;
    }

    static void command(UINT64 ctx, PRtcDataChannel channel, BOOL binary, PBYTE data, UINT32 size) noexcept {
        auto &self = *reinterpret_cast<Peer *>(ctx);
        if (!data || binary || !size || size > 16 || self.control_lost_)
            return;
        try {
            std::lock_guard lock(self.control_mutex_);
            if (self.channel_ != channel || self.commands_.size() >= 16)
                self.control_lost_ = true;
            else
                self.commands_.emplace_back(reinterpret_cast<const char *>(data), size);
        } catch (...) {
            self.control_lost_ = true;
        }
    }

    static void voice(UINT64 ctx, PFrame frame) noexcept {
        auto &self = *reinterpret_cast<Peer *>(ctx);
        if (!frame || self.control_lost_ || self.state_ != RTC_PEER_CONNECTION_STATE_CONNECTED)
            return;
        try {
            // v1.20.2は欠番の後に古い音声をまとめて渡す。フレームごとの累積滞留時間の増分から受信時刻を復元する。
            const auto now = Clock::now();
            RtcStats stats{};
            stats.requestedTypeOfStats = RTC_STATS_TYPE_INBOUND_RTP;
            checked(rtcPeerConnectionGetMetrics(self.conn_.ptr, self.audio_, &stats),
                    "通話音声の遅延を取得できません");
            const auto total = stats.rtcStatsObject.inboundRtpStreamStats.jitterBufferDelay;
            const auto delay =
                std::chrono::duration<double>(total - std::exchange(self.previous_delay_, total));
            if (!(delay >= 0s && delay < voice_lifetime))
                return;
            // SDKのpresentationTsはRTPタイムスタンプに1ms分の係数を掛けた値。
            self.publisher_.calls.receive(self.feed_.caller, frame->frameData, frame->size,
                                          frame->presentationTs / HUNDREDS_OF_NANOS_IN_A_MILLISECOND,
                                          now - std::chrono::duration_cast<Clock::duration>(delay));
        } catch (...) {
            self.control_lost_ = true;
        }
    }

    void handle_calls() {
        auto &calls = publisher_.calls;
        auto &caller = feed_.caller;
        if (control_lost_) {
            calls.leave(caller);
            return;
        }
        PRtcDataChannel channel;
        std::deque<std::string> pending;
        {
            std::lock_guard lock(control_mutex_);
            if (!channel_)
                return;
            channel = channel_;
            pending.swap(commands_);
        }
        // SCTPのコールバックから送信せず、受信処理のロックを解放した後で応答する。
        auto send = [&](std::string text) {
            if (!text.empty() &&
                STATUS_FAILED(dataChannelSend(channel, FALSE, reinterpret_cast<PBYTE>(text.data()),
                                              static_cast<UINT32>(text.size())))) {
                control_lost_ = true;
                calls.leave(caller);
            }
        };
        if (!announced_) {
            send(publisher_.synthetic ? "test" : "ready");
            announced_ = true;
        }
        for (const auto &msg : pending)
            if (!control_lost_)
                send(calls.command(caller, msg));
        if (!control_lost_)
            send(calls.poll(caller));
    }

    PRtcRtpTransceiver track(Kind kind, std::string_view name, bool receive = false) {
        RtcMediaStreamTrack track{};
        const bool picture = kind == Kind::Video;
        track.kind = picture ? MEDIA_STREAM_TRACK_KIND_VIDEO : MEDIA_STREAM_TRACK_KIND_AUDIO;
        track.codec = picture ? RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE
                              : RTC_CODEC_OPUS;
        copy_to(track.streamId, name.starts_with("voice") ? name : "kvs-webrtc-client-master-gst");
        copy_to(track.trackId, name);
        RtcRtpTransceiverInit init{};
        init.direction =
            receive ? RTC_RTP_TRANSCEIVER_DIRECTION_SENDRECV : RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY;
        PRtcRtpTransceiver sender{};
        checked(addTransceiver(conn_.ptr, &track, &init, &sender), "送信トラックを作成できません");
        return sender;
    }

    void write(std::stop_token stop) {
        struct Track {
            std::optional<std::uint64_t> start;
            UINT32 index = 0;
            unsigned errors = 0;
            std::uint64_t next = 0;
        } picture, sound;
        std::array<Track, max_speakers> voices;
        while (!stop.stop_requested()) {
            auto p = feed_.next(stop);
            if (!p)
                break;
            const bool video = p->kind == Kind::Video;
            if (p->voice && (!p->voice->valid || p->expires <= Clock::now()))
                continue;
            auto &track = p->voice ? voices[p->voice->slot] : video ? picture : sound;
            auto *sender = p->voice ? relays_[p->voice->slot] : video ? video_ : audio_;
            Frame f{};
            f.version = FRAME_CURRENT_VERSION;
            f.index = track.index++;
            f.flags = p->key ? FRAME_FLAG_KEY_FRAME : FRAME_FLAG_NONE;
            f.trackId = video ? DEFAULT_VIDEO_TRACK_ID : DEFAULT_AUDIO_TRACK_ID;
            // SDKのRTCP送信者レポートは、トラックごとの初回送信を時刻の基準にする。
            const auto start = track.start.value_or(p->timestamp);
            const auto offset = p->timestamp > start ? p->timestamp - start : 0;
            f.presentationTs = f.decodingTs = p->voice ? std::max(track.next, offset) : offset;
            f.duration = p->duration;
            f.size = static_cast<UINT32>(p->bytes.size());
            // SDKは入力バッファを読み取るだけだが、Frameのポインタ型は可変。
            f.frameData = const_cast<PBYTE>(p->bytes.data());
            if (STATUS_FAILED(writeFrame(sender, &f))) {
                if (++track.errors >= 30) {
                    failed_ = true;
                    break;
                }
                if (video)
                    feed_.reset();
            } else {
                track.errors = 0;
                if (!track.start)
                    track.start = p->timestamp;
                track.next = f.presentationTs + f.duration;
            }
        }
    }

  public:
    const std::string offer;
    Peer(Publisher &publisher, RtcConfiguration &rtc, std::string input)
        : publisher_(publisher), offer(std::move(input)) {
        RtcSessionDescriptionInit remote{}, local{};
        auto data = offer;
        checked(deserializeSessionDescriptionInit(data.data(), data.size(), &remote), "SDPを解析できません");
        if (remote.type != SDP_TYPE_OFFER)
            throw std::invalid_argument("Offerが必要です");
        checked(createPeerConnection(&rtc, &conn_.ptr), "接続を作成できません");
        auto token = reinterpret_cast<UINT64>(this);
        checked(peerConnectionOnIceCandidate(conn_.ptr, token, ice), "ICE通知を設定できません");
        checked(peerConnectionOnConnectionStateChange(conn_.ptr, token,
                                                      [](UINT64 ctx, RTC_PEER_CONNECTION_STATE state) {
                                                          reinterpret_cast<Peer *>(ctx)->state_ = state;
                                                      }),
                "接続状態の通知を設定できません");
        checked(addSupportedCodec(conn_.ptr,
                                  RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE),
                "H.264を設定できません");
        checked(addSupportedCodec(conn_.ptr, RTC_CODEC_OPUS), "Opusを設定できません");
        video_ = track(Kind::Video, "video");
        feed_.relay = offers_calls(remote.sdp);
        if (feed_.relay) {
            // SDKは先頭に追加し、同じコーデックを先頭からSDPに割り当てる。
            for (unsigned i = max_speakers; i > 0; --i)
                relays_[i - 1] = track(Kind::Audio, "voice" + std::to_string(i - 1));
        }
        audio_ = track(Kind::Audio, "audio", feed_.relay);
        if (feed_.relay) {
            checked(transceiverOnFrame(audio_, token, voice), "通話音声を設定できません");
            checked(peerConnectionOnDataChannel(conn_.ptr, token, control), "通話制御を設定できません");
        }
        checked(
            transceiverOnPictureLoss(
                video_, token, [](UINT64 ctx) { reinterpret_cast<Peer *>(ctx)->feed_.request_key = true; }),
            "キーフレーム要求を設定できません");

        checked(setRemoteDescription(conn_.ptr, &remote), "SDPを設定できません");
        auto trickle = canTrickleIceCandidates(conn_.ptr);
        trickle_ = !NULLABLE_CHECK_EMPTY(trickle) && trickle.value;
        checked(setLocalDescription(conn_.ptr, &local), "ICEを開始できません");
        worker_ = std::jthread([this](std::stop_token stop) { write(stop); });
    }

    ~Peer() {
        control_lost_ = true;
        if (connected_)
            publisher_.detach(feed_);
    }

    void candidate(std::string json) {
        RtcIceCandidateInit remote{};
        checked(deserializeRtcIceCandidateInit(json.data(), json.size(), &remote), "ICE候補を解析できません");
        checked(addIceCandidate(conn_.ptr, remote.candidate), "ICE候補を追加できません");
    }

    bool poll(const std::string &id, const Master::Send &send) {
        const auto state = state_.load();
        const auto now = Clock::now();
        if (failed_ || state == RTC_PEER_CONNECTION_STATE_FAILED || state == RTC_PEER_CONNECTION_STATE_CLOSED)
            return false;
        if (!answered_ && (trickle_ || gathered_)) {
            RtcSessionDescriptionInit answer{};
            char json[MAX_SIGNALING_MESSAGE_LEN + 1]{};
            UINT32 size = sizeof(json);
            checked(createAnswer(conn_.ptr, &answer), "Answerを作成できません");
            checked(serializeSessionDescriptionInit(&answer, json, &size), "Answerを送信できません");
            send({SignalType::Answer, id, json});
            answered_ = true;
        }
        if (trickle_ && answered_) {
            std::deque<std::string> ready;
            {
                std::lock_guard lock(ice_mutex_);
                ready.swap(candidates_);
            }
            try {
                for (auto &c : ready)
                    send({SignalType::Candidate, id, std::move(c)});
            } catch (const std::runtime_error &e) {
                // 遅れて届いた候補の送信失敗だけでは、確立済みのメディアを止めない。
                if (state_.load() != RTC_PEER_CONNECTION_STATE_CONNECTED)
                    throw;
                std::cerr << e.what() << '\n';
            }
        }
        if (state == RTC_PEER_CONNECTION_STATE_CONNECTED) {
            if (!connected_)
                publisher_.attach(feed_);
            connected_ = true;
            last_connected_ = now;
            if (feed_.relay)
                handle_calls();
        } else {
            if (connected_) {
                publisher_.detach(feed_);
                std::lock_guard lock(control_mutex_);
                commands_.clear();
            }
            connected_ = false;
            if (now - last_connected_ > (state == RTC_PEER_CONNECTION_STATE_DISCONNECTED ? 5s : 25s))
                return false;
        }
        return true;
    }
};

Master::Master(MediaConfig config, Send send) : publisher_(std::move(config)), send_(std::move(send)) {}
Master::~Master() = default;

void Master::receive(Signal msg, RtcConfiguration *rtc) {
    if (msg.viewer.empty() || msg.viewer.size() > MAX_SIGNALING_CLIENT_ID_LEN || msg.payload.empty() ||
        msg.payload.size() > MAX_SIGNALING_MESSAGE_LEN || msg.viewer.find('\0') != std::string::npos ||
        msg.payload.find('\0') != std::string::npos)
        throw std::invalid_argument("シグナリングメッセージが不正です");
    auto current = peers_.find(msg.viewer);
    if (msg.type == SignalType::Candidate) {
        if (current != peers_.end()) {
            current->second->candidate(std::move(msg.payload));
        } else if (pending_.contains(msg.viewer) || pending_.size() < max_viewers) {
            auto &waiting = pending_[msg.viewer].candidates;
            if (waiting.size() < max_candidates)
                waiting.push_back(std::move(msg.payload));
        }
        return;
    }
    if (msg.type != SignalType::Offer || !rtc)
        throw std::invalid_argument("Offerと接続設定が必要です");
    if (current != peers_.end() && current->second->offer == msg.payload)
        return;
    if (current == peers_.end() && peers_.size() >= max_viewers)
        throw std::runtime_error("同時視聴数の上限に達しました");
    auto fresh = std::make_unique<Peer>(publisher_, *rtc, std::move(msg.payload));
    auto candidates = pending_.extract(msg.viewer);
    if (candidates) {
        for (auto &c : candidates.mapped().candidates) {
            try {
                fresh->candidate(std::move(c));
            } catch (const std::runtime_error &e) {
                std::cerr << e.what() << '\n';
            }
        }
    }
    peers_.insert_or_assign(msg.viewer, std::move(fresh));
}

bool Master::streaming() const {
    return publisher_.streaming();
}

void Master::tick() {
    const auto now = Clock::now();
    std::erase_if(pending_, [now](const auto &p) { return now - p.second.start > 15s; });
    for (auto pos = peers_.begin(); pos != peers_.end();) {
        auto &peer = *pos->second;
        try {
            if (peer.poll(pos->first, send_)) {
                ++pos;
                continue;
            }
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
        }
        pos = peers_.erase(pos);
    }
}
}
