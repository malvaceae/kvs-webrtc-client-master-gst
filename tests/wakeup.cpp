#include "Include_i.h"
#include <atomic>
#include <chrono>
#include <iostream>
#include <libwebsockets.h>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace {
std::atomic<bool> requested{};
bool notified = false, writable = false, expired = false;

int callback(lws *socket, lws_callback_reasons reason, void *user, void *data, size_t size) {
    if (reason == LWS_CALLBACK_EVENT_WAIT_CANCELLED && requested) {
        notified = true;
        return lwsWssCallbackRoutine(socket, reason, user, data, size);
    }
    if (reason == LWS_CALLBACK_RAW_WRITEABLE && notified)
        writable = true;
    return 0;
}

bool reconnect_requests() {
    auto client = std::make_unique<SignalingClient>();
    auto call = std::make_unique<LwsCallInfo>();
    auto &listener = client->listenerTracker;
    if (STATUS_FAILED(initializeThreadTracker(&listener)))
        return false;
    client->connectedCvar = client->receiveCvar = client->sendCvar = client->jssWaitCvar = listener.await;
    client->pOngoingCallInfo = call.get();
    ATOMIC_STORE_BOOL(&client->connected, TRUE);
    auto receive = [&](auto &msg, SERVICE_CALL_RESULT expected) {
        call->callInfo.callResult = SERVICE_CALL_UNKNOWN;
        const auto status = receiveLwsMessage(client.get(), msg, sizeof(msg) - 1);
        return STATUS_SUCCEEDED(status) && call->callInfo.callResult == expected &&
               ATOMIC_LOAD_BOOL(&client->connected);
    };
    char away[] = R"({"messageType":"GO_AWAY"})";
    char ice[] = R"({"messageType":"RECONNECT_ICE_SERVER"})";
    // SDKは受信スレッドのロックを保持したままメッセージを処理する。ここで自分の終了を待つと戻れない。
    MUTEX_LOCK(listener.lock);
    ATOMIC_STORE_BOOL(&listener.terminated, FALSE);
    const bool ok = receive(away, SERVICE_CALL_RESULT_SIGNALING_GO_AWAY) &&
                    receive(ice, SERVICE_CALL_RESULT_SIGNALING_RECONNECT_ICE);
    MUTEX_UNLOCK(listener.lock);
    uninitializeThreadTracker(&listener);
    return ok;
}

bool interrupted_send(lws_context *context) {
    auto client = std::make_unique<SignalingClient>();
    auto call = std::make_unique<LwsCallInfo>();
    client->pWebsocketContext = context;
    client->pOngoingCallInfo = call.get();
    client->sendLock = MUTEX_CREATE(FALSE);
    if (!IS_VALID_MUTEX_VALUE(client->sendLock))
        return false;
    ATOMIC_STORE(&call->sendBufferSize, LWS_PRE + 1);
    ATOMIC_STORE(&call->sendOffset, LWS_PRE);
    ATOMIC_STORE_BOOL(&client->connected, TRUE);
    ATOMIC_STORE(&client->messageResult, SERVICE_CALL_RESULT_OK);
    // 送信待ちに入る直前に切断され、送信先への書き込みが完了していない場合。
    MUTEX_LOCK(client->sendLock);
    STATUS status = STATUS_SUCCESS;
    std::jthread sender([&] { status = writeLwsData(client.get(), FALSE); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (ATOMIC_LOAD(&client->messageResult) != SERVICE_CALL_RESULT_NOT_SET &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool started = ATOMIC_LOAD(&client->messageResult) == SERVICE_CALL_RESULT_NOT_SET;
    ATOMIC_STORE_BOOL(&client->connected, FALSE);
    ATOMIC_STORE(&client->messageResult, SERVICE_CALL_UNKNOWN);
    MUTEX_UNLOCK(client->sendLock);
    sender.join();
    MUTEX_FREE(client->sendLock);
    return started && status == STATUS_SIGNALING_MESSAGE_DELIVERY_FAILED;
}
}

int main() {
    lws_set_log_level(0, nullptr);
    if (!reconnect_requests()) {
        std::cerr << "シグナリングの再接続要求を処理できませんでした\n";
        return 1;
    }
    lws_protocols protocols[2]{};
    protocols[0].name = "test";
    protocols[0].callback = callback;
    lws_context_creation_info info{};
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = protocols;
    info.vhost_name = "local";
    std::unique_ptr<lws_context, decltype(&lws_context_destroy)> context(lws_create_context(&info),
                                                                         lws_context_destroy);
    if (!context)
        return 1;
    if (!interrupted_send(context.get())) {
        std::cerr << "切断時の未送信を検出できませんでした\n";
        return 1;
    }
    auto *host = lws_get_vhost_by_name(context.get(), "local");
    int ends[2];
    if (!host || socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
        return 1;
    lws_sock_file_fd_type fd{};
    fd.sockfd = ends[0];
    auto *socket = lws_adopt_descriptor_vhost(host, LWS_ADOPT_SOCKET, fd, "test", nullptr);
    if (!socket) {
        close(ends[1]);
        return 1;
    }
    auto client = std::make_unique<SignalingClient>();
    client->pWebsocketContext = context.get();
    client->currentWsi[PROTOCOL_INDEX_WSS] = socket;
    lws_sorted_usec_list_t timer{};
    lws_sul_schedule(context.get(), 0, &timer, [](lws_sorted_usec_list_t *) { expired = true; }, 2000000);
    STATUS status = STATUS_SUCCESS;
    std::jthread sender([&] {
        // 起動時の通知が終わり、受信がない状態でイベントループが待機してから送信を要求する。
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        requested = true;
        status = wakeLwsServiceEventLoop(client.get(), PROTOCOL_INDEX_WSS);
    });
    while (!writable && !expired && lws_service(context.get(), 0) >= 0) {
    }
    sender.join();
    lws_sul_cancel(&timer);
    close(ends[1]);
    if (!writable || expired || STATUS_FAILED(status)) {
        std::cerr << "シグナリングの送信要求で待機を解除できませんでした\n";
        return 1;
    }
}
