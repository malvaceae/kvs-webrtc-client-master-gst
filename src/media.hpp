#pragma once
#include "calls.hpp"
#include "config.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

namespace kvs_master {
class Capture {
  public:
    Capture(const MediaConfig &config, Kind kind);
    ~Capture();
    Capture(const Capture &) = delete;
    Capture &operator=(const Capture &) = delete;
    SharedPacket read();
    std::array<SharedPacket, max_speakers> playback(Calls &calls);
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
    Caller caller;
    bool relay = false;

  private:
    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::deque<SharedPacket> packets_;
    bool waiting_for_key_ = true;
};

class Publisher {
  public:
    explicit Publisher(MediaConfig config);
    Calls calls;
    const bool supports_calls;
    const bool synthetic;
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
