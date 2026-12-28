#include "signaling.hpp"

#include <csignal>
#include <gst/gst.h>
#include <iostream>
#include <thread>

namespace {
volatile std::sig_atomic_t stopped = 0;
void stop(int) {
    stopped = 1;
}
}

int main() {
    using namespace kvs_master;
    using namespace std::chrono_literals;
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    try {
        auto media = MediaConfig::from_environment();
        auto device = DeviceConfig::from_environment();
        gst_init(nullptr, nullptr);
        Runtime runtime;
        Signaling signaling(std::move(device));
        Master master(std::move(media), [&](Signal msg) { signaling.send(std::move(msg)); });
        bool live = false;
        while (!stopped) {
            signaling.dispatch(master);
            master.tick();
            if (master.streaming() != live) {
                live = !live;
                std::cerr << (live ? "配信開始\n" : "配信停止\n");
            }
            std::this_thread::sleep_for(20ms);
        }
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
