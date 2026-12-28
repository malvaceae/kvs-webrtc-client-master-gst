#pragma once
#include "session.hpp"

namespace kvs_master {
class Signaling {
  public:
    explicit Signaling(DeviceConfig config);
    ~Signaling();
    Signaling(const Signaling &) = delete;
    Signaling &operator=(const Signaling &) = delete;
    void send(Signal message);
    void dispatch(Master &master);

  private:
    struct Client;
    struct Mailbox;
    std::atomic<std::shared_ptr<Mailbox>> active_;
    std::jthread worker_;
};
}
