#pragma once

#include <algorithm>
#include <com/amazonaws/kinesis/video/webrtcclient/Include.h>
#include <cstdlib>
#include <libwebsockets.h>
#include <stdexcept>
#include <string>
#include <string_view>

namespace kvs_master {
inline void checked(STATUS status, const char *context) {
    if (STATUS_FAILED(status))
        throw std::runtime_error(std::string(context) + " (" + std::to_string(status) + ")");
}

template <std::size_t N> void copy_to(char (&dest)[N], std::string_view value) {
    if (value.size() >= N || value.find('\0') != std::string_view::npos)
        throw std::invalid_argument("メッセージの長さまたは形式が不正です");
    std::copy(value.begin(), value.end(), dest);
    dest[value.size()] = 0;
}

class Runtime {
  public:
    Runtime() {
        // SDKの詳細ログに認証ヘッダーやSDPが含まれるため、環境変数での上書きを防ぐ。
        if (unsetenv("AWS_KVS_LOG_LEVEL") != 0 || unsetenv("DEBUG_LOG_SDP") != 0)
            throw std::runtime_error("SDKのログ設定に失敗しました");
        SET_LOGGER_LOG_LEVEL(LOG_LEVEL_SILENT);
        // IoT認証時にSDKがlibwebsocketsのログレベルを戻すため、接続先を含む出力は受け口で止める。
        lws_set_log_level(0, [](int, const char *) {});
        checked(initKvsWebRtc(), "WebRTCを初期化できません");
    }
    ~Runtime() {
        deinitKvsWebRtc();
    }
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;
};
}
