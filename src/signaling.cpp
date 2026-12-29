#include "signaling.hpp"

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

namespace kvs_master {
using namespace std::chrono_literals;

struct Signaling::Mailbox {
    std::atomic<bool> failed{};
    std::mutex mutex;
    std::condition_variable_any wake;
    std::deque<Signal> incoming, outgoing;
    std::deque<std::pair<Signal, std::unique_ptr<RtcConfiguration>>> prepared;
};

struct Signaling::Client {
    DeviceConfig config;
    PAwsCredentialProvider credentials = nullptr;
    SIGNALING_CLIENT_HANDLE handle = INVALID_SIGNALING_CLIENT_HANDLE_VALUE;
    std::shared_ptr<Mailbox> box = std::make_shared<Mailbox>();
    UINT64 id;

    // SDKは個々の受信をdetachしたスレッドで通知する。解放後の参照と再接続後の混入を防ぐ。
    static inline std::mutex registry;
    static inline std::map<UINT64, std::shared_ptr<Mailbox>> subscriptions;
    static inline UINT64 next_id{};

    static std::shared_ptr<Mailbox> lookup(UINT64 token) {
        std::lock_guard lock(registry);
        auto found = subscriptions.find(token);
        return found == subscriptions.end() ? nullptr : found->second;
    }

    explicit Client(const DeviceConfig &cfg) : config(cfg) {
        std::lock_guard lock(registry);
        id = ++next_id;
        subscriptions.emplace(id, box);
    }
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    ~Client() {
        {
            std::lock_guard lock(registry);
            subscriptions.erase(id);
        }
        if (IS_VALID_SIGNALING_CLIENT_HANDLE(handle))
            freeSignalingClient(&handle);
        if (credentials)
            freeIotCredentialProvider(&credentials);
    }

    static STATUS receive(UINT64 token, PReceivedSignalingMessage event) noexcept {
        auto mailbox = lookup(token);
        if (!mailbox || !event)
            return STATUS_INVALID_ARG;
        auto &client = *mailbox;
        const auto &msg = event->signalingMessage;
        if (msg.messageType != SIGNALING_MESSAGE_TYPE_OFFER &&
            msg.messageType != SIGNALING_MESSAGE_TYPE_ICE_CANDIDATE)
            return STATUS_SUCCESS;
        if (!msg.payloadLen || msg.payloadLen > MAX_SIGNALING_MESSAGE_LEN || !msg.peerClientId[0] ||
            strnlen(msg.peerClientId, sizeof(msg.peerClientId)) > MAX_SIGNALING_CLIENT_ID_LEN)
            return STATUS_INVALID_ARG;
        try {
            std::lock_guard lock(client.mutex);
            if (client.incoming.size() >= 128)
                return STATUS_INVALID_OPERATION;
            client.incoming.push_back(
                {msg.messageType == SIGNALING_MESSAGE_TYPE_OFFER ? SignalType::Offer : SignalType::Candidate,
                 msg.peerClientId,
                 {msg.payload, msg.payloadLen}});
            client.wake.notify_one();
            return STATUS_SUCCESS;
        } catch (...) {
            client.failed = true;
            return STATUS_NOT_ENOUGH_MEMORY;
        }
    }

    void connect(std::stop_token stop) {
        checked(createLwsIotCredentialProvider(config.endpoint.data(), config.certificate.data(),
                                               config.key.data(), config.ca.data(), config.alias.data(),
                                               config.thing.data(), &credentials),
                "IoT認証情報を取得できません");
        if (stop.stop_requested())
            return;
        ChannelInfo channel{};
        channel.version = CHANNEL_INFO_CURRENT_VERSION;
        channel.pChannelName = config.channel.data();
        channel.pRegion = config.region.data();
        channel.pCertPath = config.ca.data();
        channel.channelType = SIGNALING_CHANNEL_TYPE_SINGLE_MASTER;
        channel.channelRoleType = SIGNALING_CHANNEL_ROLE_TYPE_MASTER;
        channel.cachingPolicy = SIGNALING_API_CALL_CACHE_TYPE_NONE;
        channel.retry = TRUE;
        channel.reconnect = TRUE;
        SignalingClientInfo info{};
        info.version = SIGNALING_CLIENT_INFO_CURRENT_VERSION;
        info.loggingLevel = LOG_LEVEL_SILENT;
        // 再試行は外側で行い、同期APIの呼び出しごとに停止要求を確認する。
        info.signalingClientCreationMaxRetryAttempts = 0;
        copy_to(info.clientId, "KvsWebRtcClientMasterGst");
        SignalingClientCallbacks callbacks{};
        callbacks.version = SIGNALING_CLIENT_CALLBACKS_CURRENT_VERSION;
        callbacks.customData = id;
        callbacks.messageReceivedFn = receive;
        callbacks.errorReportFn = [](UINT64 token, STATUS, PCHAR, UINT32) -> STATUS {
            if (auto mailbox = lookup(token))
                mailbox->failed = true;
            return STATUS_SUCCESS;
        };
        checked(createSignalingClientSync(&info, &channel, &callbacks, credentials, &handle),
                "シグナリングを初期化できません");
        if (stop.stop_requested())
            return;
        checked(signalingClientFetchSync(handle), "KVSの接続先を取得できません");
        if (stop.stop_requested())
            return;
        checked(signalingClientConnectSync(handle), "KVSに接続できません");
    }

    UINT32 ice_count() const {
        UINT32 count{};
        checked(signalingClientGetIceConfigInfoCount(handle, &count), "ICE設定を取得できません");
        return count;
    }

    std::unique_ptr<RtcConfiguration> ice() {
        auto rtc = std::make_unique<RtcConfiguration>();
        rtc->iceTransportPolicy = ICE_TRANSPORT_POLICY_ALL;
        copy_to(rtc->iceServers[0].urls, "stun:stun.kinesisvideo." + config.region + ".amazonaws.com:443");
        // 最初のTURNサーバーのUDP、TCP、TLS候補を使う。認証情報は接続ごとにSDKから取得する。
        if (ice_count()) {
            PIceConfigInfo cfg{};
            checked(signalingClientGetIceConfigInfo(handle, 0, &cfg), "TURN設定を取得できません");
            for (UINT32 i = 0; i < cfg->uriCount && i < MAX_ICE_CONFIG_URI_COUNT; ++i) {
                auto &server = rtc->iceServers[i + 1];
                copy_to(server.urls, cfg->uris[i]);
                copy_to(server.username, cfg->userName);
                copy_to(server.credential, cfg->password);
            }
        }
        return rtc;
    }

    void write(const Signal &message) {
        SignalingMessage data{};
        data.version = SIGNALING_MESSAGE_CURRENT_VERSION;
        data.messageType = message.type == SignalType::Answer ? SIGNALING_MESSAGE_TYPE_ANSWER
                                                              : SIGNALING_MESSAGE_TYPE_ICE_CANDIDATE;
        copy_to(data.peerClientId, message.viewer);
        copy_to(data.payload, message.payload);
        data.payloadLen = static_cast<UINT32>(message.payload.size());
        checked(signalingClientSendMessageSync(handle, &data), "シグナリングの送信に失敗しました");
    }

    void run(std::stop_token stop) {
        auto last_ready = Clock::now();
        while (!stop.stop_requested() && !box->failed) {
            SIGNALING_CLIENT_STATE state{};
            checked(signalingClientGetCurrentState(handle, &state), "接続状態を取得できません");
            if (state == SIGNALING_CLIENT_STATE_CONNECTED) {
                last_ready = Clock::now();
            } else if (Clock::now() - last_ready > 30s) {
                throw std::runtime_error("シグナリングが切断されました");
            } else {
                std::this_thread::sleep_for(100ms);
                continue;
            }
            std::unique_lock lock(box->mutex);
            box->wake.wait_for(lock, stop, 500ms, [this] {
                return !box->incoming.empty() || !box->outgoing.empty() || box->failed;
            });
            if (stop.stop_requested() || box->failed)
                break;
            if (!box->outgoing.empty()) {
                auto msg = std::move(box->outgoing.front());
                box->outgoing.pop_front();
                lock.unlock();
                write(msg);
            } else if (!box->incoming.empty()) {
                auto msg = std::move(box->incoming.front());
                box->incoming.pop_front();
                lock.unlock();
                auto cfg = msg.type == SignalType::Offer ? ice() : nullptr;
                lock.lock();
                if (box->prepared.size() >= 128)
                    throw std::runtime_error("シグナリングの処理待ちが上限に達しました");
                box->prepared.emplace_back(std::move(msg), std::move(cfg));
            } else {
                // SDKは件数の照会時に期限を確認し、更新が必要なときだけKVSと通信する。
                lock.unlock();
                ice_count();
            }
        }
    }
};

Signaling::Signaling(DeviceConfig config)
    : worker_([this, config = std::move(config)](std::stop_token stop) {
          auto delay = 1s;
          while (!stop.stop_requested()) {
              const auto start = Clock::now();
              try {
                  Client client(config);
                  client.connect(stop);
                  if (stop.stop_requested())
                      return;
                  active_.store(client.box);
                  std::cerr << "視聴要求を待っています\n";
                  client.run(stop);
                  active_.store(nullptr);
                  if (stop.stop_requested())
                      return;
                  throw std::runtime_error("KVS接続を更新できません");
              } catch (const std::exception &error) {
                  active_.store(nullptr);
                  if (stop.stop_requested())
                      return;
                  if (Clock::now() - start > 1min)
                      delay = 1s;
                  std::cerr << error.what() << "。" << delay.count() << "秒後に再接続します\n";
                  const auto deadline = Clock::now() + delay;
                  while (!stop.stop_requested() && Clock::now() < deadline)
                      std::this_thread::sleep_for(100ms);
                  delay = std::min(delay * 2, 60s);
              }
          }
      }) {}

Signaling::~Signaling() = default;

void Signaling::send(Signal message) {
    auto box = active_.load();
    if (!box)
        throw std::runtime_error("シグナリングを再接続中です");
    std::lock_guard lock(box->mutex);
    if (box->outgoing.size() >= 128)
        throw std::runtime_error("シグナリングの送信待ちが上限に達しました");
    box->outgoing.push_back(std::move(message));
    box->wake.notify_one();
}

void Signaling::dispatch(Master &master) {
    auto box = active_.load();
    if (!box || box->failed)
        return;
    decltype(box->prepared) ready;
    {
        std::lock_guard lock(box->mutex);
        ready.swap(box->prepared);
    }
    for (auto &[msg, cfg] : ready) {
        try {
            master.receive(std::move(msg), cfg.get());
        } catch (const std::exception &e) {
            std::cerr << e.what() << '\n';
        }
    }
}
}
