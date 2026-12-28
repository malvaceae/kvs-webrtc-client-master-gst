#include "session.hpp"

#include <gst/gst.h>
#include <iostream>
#include <poll.h>
#include <unistd.h>

using namespace kvs_master;

namespace {
void handle(Master &master, const std::string &line) {
    auto sep = line.find('\t');
    auto kind = line.find('\t', sep + 1);
    if (sep == std::string::npos || kind == std::string::npos)
        throw std::runtime_error("信号の区切りがありません");
    auto id = line.substr(0, sep);
    auto action = line.substr(sep + 1, kind - sep - 1);
    if (action != "offer" && action != "ice")
        throw std::runtime_error("未知の信号です");
    RtcConfiguration local{};
    local.iceTransportPolicy = ICE_TRANSPORT_POLICY_ALL;
    master.receive(
        {action == "offer" ? SignalType::Offer : SignalType::Candidate, std::move(id), line.substr(kind + 1)},
        &local);
}
}

int main() {
    if (isatty(STDIN_FILENO) || isatty(STDOUT_FILENO))
        return 2;
    try {
        gst_init(nullptr, nullptr);
        Runtime runtime;
        Master master({Input::Test, Encoder::Software, {}, {}}, [](Signal msg) {
            std::cout << msg.viewer << '\t' << (msg.type == SignalType::Answer ? "answer" : "ice") << '\t'
                      << msg.payload << std::endl;
        });
        std::string buffer;
        bool streaming = false;
        std::cout << "ready" << std::endl;
        while (true) {
            pollfd input{STDIN_FILENO, POLLIN, 0};
            auto n = poll(&input, 1, 4);
            if (n < 0)
                return 1;
            if (n > 0) {
                char chunk[4096];
                auto count = read(STDIN_FILENO, chunk, sizeof(chunk));
                if (count <= 0)
                    return count == 0 ? 0 : 1;
                buffer.append(chunk, count);
                while (true) {
                    auto end = buffer.find('\n');
                    if (end == std::string::npos)
                        break;
                    auto line = buffer.substr(0, end);
                    if (line.ends_with('\r'))
                        line.pop_back();
                    buffer.erase(0, end + 1);
                    try {
                        handle(master, line);
                    } catch (const std::exception &e) {
                        std::cerr << e.what() << '\n';
                    }
                }
                if (buffer.size() > MAX_SIGNALING_MESSAGE_LEN * 2)
                    return 1;
            }
            master.tick();
            if (streaming != master.streaming()) {
                streaming = !streaming;
                std::cout << (streaming ? "streaming" : "idle") << std::endl;
            }
        }
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
