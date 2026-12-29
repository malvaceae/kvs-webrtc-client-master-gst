#include "signaling.hpp"

#include <atomic>
#include <iostream>
#include <semaphore>

namespace {
using namespace std::chrono_literals;
SignalingClientCallbacks callbacks{};
std::binary_semaphore refreshed{0}, configured{0}, reconnected{0};
std::atomic<bool> fail{}, read_config{};
bool checked{}, announced{};
unsigned connections{};
}

// この実行ファイルだけSDKの通信部分を置き換え、実際の待機ループに視聴要求を通す。
extern "C" {
STATUS createLwsIotCredentialProvider(PCHAR, PCHAR, PCHAR, PCHAR, PCHAR, PCHAR, PAwsCredentialProvider *) {
    return STATUS_SUCCESS;
}
STATUS createSignalingClientSync(PSignalingClientInfo, PChannelInfo, PSignalingClientCallbacks cb,
                                 PAwsCredentialProvider, PSIGNALING_CLIENT_HANDLE handle) {
    callbacks = *cb;
    *handle = 1;
    return STATUS_SUCCESS;
}
STATUS freeSignalingClient(PSIGNALING_CLIENT_HANDLE) {
    return STATUS_SUCCESS;
}
STATUS signalingClientFetchSync(SIGNALING_CLIENT_HANDLE) {
    return STATUS_SUCCESS;
}
STATUS signalingClientConnectSync(SIGNALING_CLIENT_HANDLE) {
    if (++connections == 2)
        reconnected.release();
    return STATUS_SUCCESS;
}
STATUS signalingClientGetCurrentState(SIGNALING_CLIENT_HANDLE, PSIGNALING_CLIENT_STATE state) {
    // 待機処理を抜けるまで待ち、視聴要求なしでTURN認証情報を読んでいないか確認する。
    if (checked && !announced) {
        announced = true;
        refreshed.release();
    }
    *state = SIGNALING_CLIENT_STATE_CONNECTED;
    return STATUS_SUCCESS;
}
STATUS signalingClientGetIceConfigInfoCount(SIGNALING_CLIENT_HANDLE, PUINT32 count) {
    if (fail.exchange(false))
        return STATUS_INVALID_OPERATION;
    checked = true;
    *count = 1;
    return STATUS_SUCCESS;
}
STATUS signalingClientGetIceConfigInfo(SIGNALING_CLIENT_HANDLE, UINT32, PIceConfigInfo *info) {
    static IceConfigInfo config{};
    *info = &config;
    if (!read_config.exchange(true))
        configured.release();
    return STATUS_SUCCESS;
}
}

int main() {
    kvs_master::Signaling signaling({});
    if (!refreshed.try_acquire_for(2s) || read_config) {
        std::cerr << "待機中にICE設定の期限だけを確認できませんでした\n";
        return 1;
    }
    ReceivedSignalingMessage offer{};
    auto &message = offer.signalingMessage;
    message.messageType = SIGNALING_MESSAGE_TYPE_OFFER;
    kvs_master::copy_to(message.peerClientId, "viewer");
    kvs_master::copy_to(message.payload, "offer");
    message.payloadLen = 5;
    if (STATUS_FAILED(callbacks.messageReceivedFn(callbacks.customData, &offer)) ||
        !configured.try_acquire_for(2s)) {
        std::cerr << "視聴要求にICE設定を渡せませんでした\n";
        return 1;
    }
    fail = true;
    if (!reconnected.try_acquire_for(3s)) {
        std::cerr << "待機中のICE設定更新失敗から復帰できませんでした\n";
        return 1;
    }
}
