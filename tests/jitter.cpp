#include "Include_i.h"
#include "rtc.hpp"

#include <iostream>

using namespace kvs_master;

int main() {
    try {
        Runtime runtime;
        unsigned frames = 0;
        BYTE silent[]{0xf8, 0xff, 0xfe};
        struct Connection {
            PRtcPeerConnection ptr{};
            ~Connection() {
                if (ptr) {
                    closePeerConnection(ptr);
                    freePeerConnection(&ptr);
                }
            }
        } connection;
        RtcConfiguration config{};
        checked(createPeerConnection(&config, &connection.ptr), "接続を作成できません");
        RtcMediaStreamTrack track{};
        track.kind = MEDIA_STREAM_TRACK_KIND_AUDIO;
        track.codec = RTC_CODEC_OPUS;
        PRtcRtpTransceiver transceiver{};
        checked(addTransceiver(connection.ptr, &track, nullptr, &transceiver),
                "音声トラックを作成できません");
        checked(transceiverOnFrame(transceiver, reinterpret_cast<UINT64>(&frames),
                                   [](UINT64 ctx, PFrame) { ++*reinterpret_cast<unsigned *>(ctx); }),
                "受信処理を設定できません");
        auto *buffer = reinterpret_cast<PKvsRtpTransceiver>(transceiver)->pJitterBuffer;
        // 48kHzで20msごとに届くOpusの3個目だけを欠落させる。
        for (unsigned i = 0; i < 120; ++i) {
            if (i == 2)
                continue;
            PRtpPacket packet{};
            checked(createRtpPacket(2, FALSE, FALSE, 0, FALSE, 111, 10 + i, 480000 + i * 960, 123, nullptr, 0,
                                    0, nullptr, silent, sizeof silent, &packet),
                    "RTPを作成できません");
            packet->receivedTime = GETTIME();
            BOOL discarded = FALSE;
            checked(jitterBufferPush(buffer, packet, &discarded), "RTPを受け取れません");
            if (i > 2 && frames > 1) {
                const auto wait = (i - 2) * 20;
                std::cout << "欠番から受信再開までのRTP時刻差 " << wait << "ms\n";
                return wait <= 160 ? 0 : 1;
            }
        }
        throw std::runtime_error("欠番後に音声受信が再開しません");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
