#pragma once

#include "media.hpp"

#include "rtc.hpp"
#include <deque>
#include <functional>
#include <map>
#include <string>

namespace kvs_master {
enum class SignalType { Offer, Answer, Candidate };
struct Signal {
    SignalType type;
    std::string viewer;
    std::string payload;
};

class Peer;
class Master {
  public:
    using Send = std::function<void(Signal)>;
    Master(MediaConfig config, Send send);
    ~Master();
    void receive(Signal message, RtcConfiguration *rtc = nullptr);
    void tick();
    bool streaming() const;

  private:
    struct Pending {
        Clock::time_point start = Clock::now();
        std::deque<std::string> candidates;
    };

    Publisher publisher_;
    Send send_;
    std::map<std::string, std::unique_ptr<Peer>> peers_;
    std::map<std::string, Pending> pending_;
};
}
