#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace kvs_master {
using Clock = std::chrono::steady_clock;
inline constexpr unsigned max_speakers = 2;
inline constexpr auto voice_lifetime = std::chrono::milliseconds(200);

struct Caller {
    std::uint32_t last = 0, request = 0;
};

struct Voice {
    const Caller *source;
    unsigned slot;
    std::atomic<bool> valid{true};

    Voice(const Caller &caller, unsigned index) : source(&caller), slot(index) {}
};

enum class Kind { Video, Audio };

struct Packet {
    Kind kind;
    bool key;
    std::uint64_t timestamp;
    std::uint64_t duration;
    std::vector<std::uint8_t> bytes;
    std::shared_ptr<const Voice> voice{};
    Clock::time_point expires = Clock::time_point::max();
};

using SharedPacket = std::shared_ptr<const Packet>;

class Calls {
  public:
    std::string command(Caller &caller, std::string_view text, Clock::time_point now = Clock::now());
    std::string poll(Caller &caller, Clock::time_point now = Clock::now());
    void leave(Caller &caller);
    bool needed(Clock::time_point now = Clock::now());
    void output(bool ready);
    void receive(Caller &caller, const std::uint8_t *data, std::size_t size, std::uint32_t rtp_time,
                 Clock::time_point received = Clock::now());
    SharedPacket next(unsigned index, Clock::time_point now = Clock::now());

  private:
    enum class State { Waiting, Granted, Active };
    struct Slot {
        std::shared_ptr<Voice> voice;
        State state = State::Waiting;
        Clock::time_point since{};
        Clock::time_point deadline{};
        std::deque<SharedPacket> queue;
        bool primed = false;
        std::uint32_t rtp_time = 0;
        std::uint64_t timestamp = 0;

        void clear();
    };
    std::mutex mutex_;
    std::array<Slot, max_speakers> slots_;
    bool ready_ = false;
    Slot *find(const Caller &caller, Clock::time_point now);
};
}
