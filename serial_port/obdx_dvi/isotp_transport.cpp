// SPDX-License-Identifier: GPL-3.0-only
#include "isotp_transport.h"
#include <algorithm>
#include <limits>

namespace fastecu { namespace obdx {
namespace {
IsoTpStatus mapped(LinkStatus status) {
    switch (status) {
    case LinkStatus::Ok: return IsoTpStatus::Ok;
    case LinkStatus::Timeout: return IsoTpStatus::Timeout;
    case LinkStatus::Disconnected: return IsoTpStatus::Disconnected;
    case LinkStatus::IoError: return IsoTpStatus::IoError;
    case LinkStatus::Unsupported: return IsoTpStatus::Unsupported;
    }
    return IsoTpStatus::IoError;
}
}
IsoTpStatus IsoTpTransport::begin(unsigned timeoutMs) {
    if (active_) return IsoTpStatus::Busy;
    if (faulted_) return IsoTpStatus::Faulted;
    if (!timeoutMs || timeoutMs > 60000 || txId_ > 0x7ff || rxId_ > 0x7ff || txId_ == rxId_)
        return IsoTpStatus::InvalidArgument;
    active_ = true; // even the injected clock may invoke a same-thread callback
    lastClock_ = link_.monotonicUs();
    const uint64_t duration = uint64_t(timeoutMs) * 1000;
    if (lastClock_ > std::numeric_limits<uint64_t>::max() - duration) {
        active_ = false;
        return IsoTpStatus::InvalidArgument;
    }
    deadline_ = lastClock_ + duration;
    framesSeen_ = 0;
    return IsoTpStatus::Ok;
}
IsoTpStatus IsoTpTransport::finish(IsoTpStatus status) {
    active_ = false;
    if (status != IsoTpStatus::Ok) faulted_ = true;
    return status;
}
IsoTpStatus IsoTpTransport::remaining(uint64_t &budget) {
    const auto now = link_.monotonicUs();
    if (now < lastClock_) return IsoTpStatus::IoError;
    lastClock_ = now;
    if (now >= deadline_) return IsoTpStatus::Timeout;
    budget = deadline_ - now;
    return IsoTpStatus::Ok;
}
IsoTpStatus IsoTpTransport::sendFrame(const Payload &data) {
    uint64_t budget;
    auto status = remaining(budget);
    if (status != IsoTpStatus::Ok) return status;
    status = mapped(link_.send({txId_, data}, budget));
    if (status != IsoTpStatus::Ok) return status;
    return remaining(budget);
}
IsoTpStatus IsoTpTransport::next(CanFrame &frame) {
    for (;;) {
        uint64_t budget;
        auto status = remaining(budget);
        if (status != IsoTpStatus::Ok) return status;
        // Bound even a broken mock/backend that supplies endless noise without advancing its clock.
        if (++framesSeen_ > 8192) return IsoTpStatus::ProtocolError;
        status = mapped(link_.receive(frame, budget));
        if (status != IsoTpStatus::Ok) return status;
        status = remaining(budget);
        if (status != IsoTpStatus::Ok) return status;
        if (frame.id != rxId_) continue;
        if (frame.data.empty() || frame.data.size() > 8) return IsoTpStatus::ProtocolError;
        return IsoTpStatus::Ok;
    }
}
IsoTpStatus IsoTpTransport::wait(uint64_t delayUs) {
    if (!delayUs) return IsoTpStatus::Ok;
    uint64_t budget;
    auto status = remaining(budget);
    if (status != IsoTpStatus::Ok) return status;
    if (delayUs >= budget) return IsoTpStatus::Timeout;
    const auto before = lastClock_;
    status = mapped(link_.waitUs(delayUs, budget));
    if (status != IsoTpStatus::Ok) return status;
    status = remaining(budget);
    if (status != IsoTpStatus::Ok) return status;
    if (lastClock_ - before < delayUs) return IsoTpStatus::IoError;
    return IsoTpStatus::Ok;
}
IsoTpStatus IsoTpTransport::flowControl(uint8_t &blockSize, uint64_t &separationUs) {
    unsigned waits = 0;
    for (;;) {
        CanFrame frame;
        auto status = next(frame);
        if (status != IsoTpStatus::Ok) return status;
        const auto &data = frame.data;
        if (data.size() < 3 || (data[0] & 0xf0) != 0x30) return IsoTpStatus::ProtocolError;
        const auto flow = data[0] & 0x0f;
        if (flow == 2) return IsoTpStatus::FlowControlOverflow;
        if (flow == 1) {
            if (++waits > 8) return IsoTpStatus::FlowControlWaitLimit;
            continue;
        }
        if (flow != 0) return IsoTpStatus::ProtocolError;
        blockSize = data[1];
        const auto stmin = data[2];
        if (stmin <= 0x7f) separationUs = uint64_t(stmin) * 1000;
        else if (stmin >= 0xf1 && stmin <= 0xf9) separationUs = uint64_t(stmin - 0xf0) * 100;
        else return IsoTpStatus::ProtocolError;
        return IsoTpStatus::Ok;
    }
}
IsoTpStatus IsoTpTransport::sendPayload(const Payload &payload) {
    if (payload.empty() || payload.size() > 4095) return IsoTpStatus::InvalidArgument;
    Payload frame(8, 0);
    if (payload.size() <= 7) {
        frame[0] = static_cast<uint8_t>(payload.size());
        std::copy(payload.begin(), payload.end(), frame.begin() + 1);
        return sendFrame(frame);
    }
    frame[0] = static_cast<uint8_t>(0x10 | (payload.size() >> 8));
    frame[1] = static_cast<uint8_t>(payload.size());
    std::copy(payload.begin(), payload.begin() + 6, frame.begin() + 2);
    auto status = sendFrame(frame);
    if (status != IsoTpStatus::Ok) return status;
    uint8_t blockSize;
    uint64_t separation;
    status = flowControl(blockSize, separation);
    if (status != IsoTpStatus::Ok) return status;
    size_t offset = 6;
    unsigned sequence = 1, inBlock = 0;
    bool havePrevious = false;
    uint64_t previousComplete = 0;
    while (offset < payload.size()) {
        uint64_t budget;
        status = remaining(budget);
        if (status != IsoTpStatus::Ok) return status;
        if (havePrevious && lastClock_ - previousComplete < separation) {
            status = wait(separation - (lastClock_ - previousComplete));
            if (status != IsoTpStatus::Ok) return status;
        }
        frame.assign(8, 0);
        frame[0] = static_cast<uint8_t>(0x20 | sequence);
        const auto count = std::min(size_t(7), payload.size() - offset);
        std::copy(payload.begin() + offset, payload.begin() + offset + count, frame.begin() + 1);
        status = sendFrame(frame);
        if (status != IsoTpStatus::Ok) return status;
        previousComplete = lastClock_;
        havePrevious = true;
        offset += count;
        sequence = (sequence + 1) & 0x0f;
        if (++inBlock == blockSize && blockSize && offset < payload.size()) {
            status = flowControl(blockSize, separation);
            if (status != IsoTpStatus::Ok) return status;
            inBlock = 0;
        }
    }
    return IsoTpStatus::Ok;
}
IsoTpStatus IsoTpTransport::receivePayload(Payload &payload) {
    CanFrame frame;
    auto status = next(frame);
    if (status != IsoTpStatus::Ok) return status;
    const auto type = frame.data[0] >> 4;
    if (type == 0) {
        const auto count = size_t(frame.data[0] & 0x0f);
        if (!count || count > 7 || frame.data.size() < count + 1) return IsoTpStatus::ProtocolError;
        payload.assign(frame.data.begin() + 1, frame.data.begin() + 1 + count);
        return IsoTpStatus::Ok;
    }
    if (type != 1 || frame.data.size() != 8) return IsoTpStatus::ProtocolError;
    const auto total = (size_t(frame.data[0] & 0x0f) << 8) | frame.data[1];
    if (!total) return IsoTpStatus::Unsupported; // extended first-frame length is outside this implementation
    if (total < 8) return IsoTpStatus::ProtocolError;
    payload.reserve(total);
    payload.assign(frame.data.begin() + 2, frame.data.end());
    status = sendFrame({0x30, 0, 0, 0, 0, 0, 0, 0}); // entire bounded PDU fits; no Wait or block refresh needed
    if (status != IsoTpStatus::Ok) return status;
    unsigned sequence = 1;
    while (payload.size() < total) {
        status = next(frame);
        if (status != IsoTpStatus::Ok) return status;
        if ((frame.data[0] & 0xf0) != 0x20 || (frame.data[0] & 0x0f) != sequence)
            return IsoTpStatus::ProtocolError;
        const auto count = std::min(size_t(7), total - payload.size());
        if (frame.data.size() < count + 1) return IsoTpStatus::ProtocolError;
        payload.insert(payload.end(), frame.data.begin() + 1, frame.data.begin() + 1 + count);
        sequence = (sequence + 1) & 0x0f;
    }
    return IsoTpStatus::Ok;
}
IsoTpStatus IsoTpTransport::send(const Payload &payload, unsigned timeoutMs) {
    auto status = begin(timeoutMs);
    if (status != IsoTpStatus::Ok) return status;
    return finish(sendPayload(payload));
}
IsoTpStatus IsoTpTransport::receive(Payload &payload, unsigned timeoutMs) {
    auto status = begin(timeoutMs);
    if (status != IsoTpStatus::Ok) return status;
    Payload nextPayload;
    status = receivePayload(nextPayload);
    if (status == IsoTpStatus::Ok) payload.swap(nextPayload);
    return finish(status);
}
IsoTpStatus IsoTpTransport::exchange(const Payload &request, Payload &response, unsigned timeoutMs) {
    auto status = begin(timeoutMs);
    if (status != IsoTpStatus::Ok) return status;
    status = sendPayload(request);
    Payload nextPayload;
    if (status == IsoTpStatus::Ok) status = receivePayload(nextPayload);
    if (status == IsoTpStatus::Ok) response.swap(nextPayload);
    return finish(status);
}
}}
