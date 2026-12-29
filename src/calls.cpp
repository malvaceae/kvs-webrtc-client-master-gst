#include "calls.hpp"

#include <algorithm>
#include <charconv>
#include <opus.h>
#include <utility>

namespace kvs_master {
using namespace std::chrono_literals;
namespace {
constexpr auto lease = 7s;
constexpr std::uint64_t ticks_per_second = 10'000'000;

std::uint64_t ticks(Clock::time_point now) {
    return std::chrono::duration_cast<std::chrono::duration<std::uint64_t, std::ratio<1, ticks_per_second>>>(
               now.time_since_epoch())
        .count();
}
}

void Calls::Slot::clear() {
    if (voice)
        voice->valid = false;
    *this = {};
}

Calls::Slot *Calls::find(const Caller &caller, Clock::time_point now) {
    Slot *result = nullptr;
    for (auto &slot : slots_) {
        if (slot.voice && now >= slot.deadline)
            slot.clear();
        if (slot.voice && slot.voice->source == &caller)
            result = &slot;
    }
    return result;
}

std::string Calls::command(Caller &caller, std::string_view text, Clock::time_point now) {
    const auto separator = text.find(' ');
    if (separator == std::string_view::npos || text.size() > 16)
        return {};
    const auto action = text.substr(0, separator);
    const auto number = text.substr(separator + 1);
    std::uint32_t id{};
    auto parsed = std::from_chars(number.begin(), number.end(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != number.end() || !id || number.front() == '0')
        return {};

    std::lock_guard lock(mutex_);
    auto *slot = find(caller, now);
    if (action == "start") {
        // 要求番号は同じ接続内の再送と遅延した操作を区別するためだけに使う。
        if (id <= caller.last)
            return {};
        caller.last = id;
        if (!slot) {
            for (unsigned i = 0; i < slots_.size(); ++i) {
                if (!slots_[i].voice) {
                    slots_[i].voice = std::make_shared<Voice>(caller, i);
                    slots_[i].since = now;
                    slots_[i].deadline = now + lease;
                    caller.request = id;
                    return {};
                }
            }
        }
        return "busy " + std::to_string(id);
    }
    if (!slot || id != caller.request)
        return {};
    if (action == "stop") {
        slot->clear();
        caller.request = 0;
    } else if (action == "begin" && slot->state == State::Granted) {
        slot->state = State::Active;
        slot->since = now;
        slot->deadline = now + lease;
        return "active " + std::to_string(id);
    } else if (action == "ping") {
        slot->deadline =
            slot->state == State::Active ? now + lease : std::min(now + lease, slot->since + 30s);
        return "pong " + std::to_string(id);
    }
    return {};
}

std::string Calls::poll(Caller &caller, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (!caller.request)
        return {};
    auto *slot = find(caller, now);
    if (!slot)
        return "ended " + std::to_string(std::exchange(caller.request, 0));
    if (ready_ && slot->state == State::Waiting) {
        slot->state = State::Granted;
        return "granted " + std::to_string(caller.request);
    }
    return {};
}

void Calls::leave(Caller &caller) {
    std::lock_guard lock(mutex_);
    if (auto *slot = find(caller, Clock::now()))
        slot->clear();
    caller.request = 0;
}

bool Calls::needed(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    for (auto &slot : slots_) {
        if (slot.voice && now >= slot.deadline)
            slot.clear();
    }
    if (std::any_of(slots_.begin(), slots_.end(), [](const Slot &slot) { return !!slot.voice; }))
        return true;
    ready_ = false;
    return false;
}

void Calls::output(bool ready) {
    std::lock_guard lock(mutex_);
    ready_ = ready;
    if (!ready)
        for (auto &slot : slots_)
            slot.clear();
}

void Calls::receive(Caller &caller, const std::uint8_t *data, std::size_t size, std::uint32_t rtp_time,
                    Clock::time_point received) {
    if (!data || !size || size > 1500)
        return;
    std::lock_guard lock(mutex_);
    const auto now = Clock::now();
    auto *slot = find(caller, now);
    if (!slot || slot->state != State::Active || received < slot->since || now - received >= voice_lifetime)
        return;
    const int samples = opus_packet_get_nb_samples(data, static_cast<opus_int32>(size), 48000);
    if (samples <= 0 || samples > 5760)
        return;
    const auto arrival = ticks(now);
    if (!slot->primed) {
        // 最初のフレームは新しい発話のRTP時計の基準にだけ使う。
        slot->primed = true;
        slot->rtp_time = rtp_time;
        slot->timestamp = arrival;
        return;
    }
    const std::uint32_t delta = rtp_time - slot->rtp_time;
    if (!delta || delta > UINT32_MAX / 2)
        return;
    const auto expected = slot->timestamp + delta * ticks_per_second / 48000;
    // 48kHzのRTP時計を基準にし、長い無音やネットワーク遅延の後は現在時刻に合わせる。
    if (expected > arrival + ticks_per_second / 10 || expected + ticks_per_second / 10 < arrival) {
        if (arrival <= slot->timestamp)
            return;
        slot->timestamp = arrival;
    } else {
        slot->timestamp = expected;
    }
    slot->rtp_time = rtp_time;
    if (slot->queue.size() == 8)
        slot->queue.pop_front();
    slot->queue.push_back(std::make_shared<Packet>(Packet{Kind::Audio,
                                                          false,
                                                          slot->timestamp,
                                                          samples * ticks_per_second / 48000,
                                                          {data, data + size},
                                                          slot->voice,
                                                          received + voice_lifetime}));
}

SharedPacket Calls::next(unsigned index, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    auto &slot = slots_.at(index);
    if (slot.voice && now >= slot.deadline)
        slot.clear();
    while (!slot.queue.empty()) {
        auto packet = std::move(slot.queue.front());
        slot.queue.pop_front();
        if (packet->expires > now)
            return packet;
    }
    return {};
}
}
