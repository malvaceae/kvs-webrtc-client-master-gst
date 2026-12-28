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

    PRtcRtpTransceiver track(Kind kind) {
        RtcMediaStreamTrack track{};
        const bool picture = kind == Kind::Video;
        track.kind = picture ? MEDIA_STREAM_TRACK_KIND_VIDEO : MEDIA_STREAM_TRACK_KIND_AUDIO;
        track.codec = picture ? RTC_CODEC_H264_PROFILE_42E01F_LEVEL_ASYMMETRY_ALLOWED_PACKETIZATION_MODE
                              : RTC_CODEC_OPUS;
        copy_to(track.streamId, "kvs-webrtc-client-master-gst");
        copy_to(track.trackId, picture ? "video" : "audio");
        RtcRtpTransceiverInit init{};
        init.direction = RTC_RTP_TRANSCEIVER_DIRECTION_SENDONLY;
        PRtcRtpTransceiver sender{};
        checked(addSupportedCodec(conn_.ptr, track.codec), "コーデックを設定できません");
        checked(addTransceiver(conn_.ptr, &track, &init, &sender), "送信トラックを作成できません");
        return sender;
    }

    void write(std::stop_token stop) {
        struct Track {
            std::optional<std::uint64_t> start;
            UINT32 index = 0;
            unsigned errors = 0;
        } picture, sound;
        while (!stop.stop_requested()) {
            auto p = feed_.next(stop);
            if (!p)
                break;
            const bool video = p->kind == Kind::Video;
            auto &track = video ? picture : sound;
            Frame f{};
            f.version = FRAME_CURRENT_VERSION;
            f.index = track.index++;
            f.flags = p->key ? FRAME_FLAG_KEY_FRAME : FRAME_FLAG_NONE;
            f.trackId = video ? DEFAULT_VIDEO_TRACK_ID : DEFAULT_AUDIO_TRACK_ID;
            // SDKのRTCP送信者レポートは、トラックごとの初回送信を時刻の基準にする。
            f.presentationTs = f.decodingTs = p->timestamp - track.start.value_or(p->timestamp);
            f.duration = p->duration;
            f.size = static_cast<UINT32>(p->bytes.size());
            // SDKは入力バッファを読み取るだけだが、Frameのポインタ型は可変。
            f.frameData = const_cast<PBYTE>(p->bytes.data());
            if (STATUS_FAILED(writeFrame(video ? video_ : audio_, &f))) {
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
        video_ = track(Kind::Video);
        audio_ = track(Kind::Audio);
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
        } else {
            if (connected_)
                publisher_.detach(feed_);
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
