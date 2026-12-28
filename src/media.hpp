#pragma once
#include "config.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace kvs_master {
using Clock = std::chrono::steady_clock;
enum class Kind { Video, Audio };

struct Packet {
    Kind kind;
    bool key;
    std::uint64_t timestamp;
    std::uint64_t duration;
    std::vector<std::uint8_t> bytes;
};

using SharedPacket = std::shared_ptr<const Packet>;

class Capture {
  public:
    Capture(const MediaConfig &config, Kind kind);
    ~Capture();
    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;
    SharedPacket read();
    void request_keyframe();

  private:
    struct Pipeline;
    std::unique_ptr<Pipeline> pipeline_;
    Kind kind_;
    Clock::time_point last_ = Clock::now();
    Clock::time_point requested_{};
    Clock::time_point retry_{};
    unsigned failures_ = 0;
    void open();
};

class Feed {
  public:
    void push(const SharedPacket &packet);
    SharedPacket next(std::stop_token stop);
    void reset();
    std::atomic<bool> request_key{true};

  private:
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::deque<SharedPacket> packets_;
    bool waiting_for_key_ = true;
};

class Publisher {
  public:
    explicit Publisher(MediaConfig config);
    void attach(Feed &feed);
    void detach(Feed &feed);
    bool streaming() const {
        return streaming_;
    }

  private:
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::set<Feed *> feeds_;
    std::atomic<bool> streaming_{};
    std::jthread worker_;
    void capture(const MediaConfig &config, std::stop_token stop);
};
}
