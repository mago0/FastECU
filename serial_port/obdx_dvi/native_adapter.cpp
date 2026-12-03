// SPDX-License-Identifier: GPL-3.0-only
#include "native_adapter.h"
#include "codec_ffi.h"
#include <algorithm>
#include <limits>

namespace fastecu { namespace obdx {
namespace {
struct Busy {
    bool &value;
    explicit Busy(bool &v) : value(v) { value = true; }
    ~Busy() { value = false; }
};
}
Bytes Codec::command(uint8_t command, const Bytes &data) {
    if (data.size() > 4096 || (data.size() > 255 && command != 9 && command != 0x11)) return {};
    Bytes out(data.size() + 4);
    const auto n = obdx_encode_frame(command, data.data(), data.size(), out.data(), out.size());
    if (n < 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}
Bytes Codec::can(uint32_t id, const Bytes &data) {
    if (id > 0x7ff || data.empty() || data.size() > 7) return {};
    Bytes out(data.size() + 8);
    const auto n = obdx_encode_can(id, data.data(), data.size(), out.data(), out.size());
    if (n < 0) return {};
    out.resize(static_cast<size_t>(n));
    return out;
}
bool NativeAdapter::beginDeadline(unsigned timeoutMs, uint64_t &deadline) {
    if (!timeoutMs || timeoutMs > 60000) return fail("invalid operation timeout");
    const auto now = wire_.monotonicMs();
    if (now > std::numeric_limits<uint64_t>::max() - timeoutMs)
        return fail("monotonic deadline overflow");
    deadline = now + timeoutMs;
    return true;
}
bool NativeAdapter::writeUntil(uint64_t deadline, const Bytes &bytes) {
    const auto now = wire_.monotonicMs();
    if (now >= deadline) return fail("operation deadline expired before write");
    if (!wire_.write(static_cast<unsigned>(deadline - now), bytes))
        return fail("native wire write failed");
    if (wire_.monotonicMs() >= deadline) return fail("native wire write exceeded operation deadline");
    return true;
}
bool NativeAdapter::readUntil(uint64_t deadline, Frame &frame) {
    if (!error_.empty()) return false;
    for (;;) {
        const auto now = wire_.monotonicMs();
        if (now >= deadline) return fail("operation receive deadline expired");
        const auto n = obdx_frame_size(buffer_.data(), std::min(buffer_.size(), size_t(3)));
        if (n < 0) return fail("invalid DVI header or declared length");
        if (n && buffer_.size() >= static_cast<size_t>(n)) {
            ObdxDecoded decoded = {};
            if (obdx_decode(buffer_.data(), static_cast<size_t>(n), &decoded) < 0)
                return fail("invalid DVI frame/checksum");
            Frame next;
            next.kind = decoded.kind == 1 ? Frame::Can : decoded.kind == 2 ? Frame::Reply : Frame::Error;
            next.id = decoded.id;
            next.command = decoded.command;
            next.error = decoded.error;
            next.data.assign(decoded.data, decoded.data + decoded.length);
            buffer_.erase(buffer_.begin(), buffer_.begin() + n);
            frame = next;
            return true;
        }
        Bytes chunk;
        if (!wire_.read(static_cast<unsigned>(deadline - now), chunk))
            return fail("native wire read failed");
        if (chunk.empty()) return fail("DVI receive timed out or disconnected");
        if (chunk.size() > 8200 || buffer_.size() > 8200 - chunk.size())
            return fail("DVI receive buffer limit exceeded");
        buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
    }
}
bool NativeAdapter::receive(unsigned timeoutMs, Frame &frame) {
    if (active_ || !error_.empty()) return false;
    Busy busy(active_);
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    return readUntil(deadline, frame);
}
bool NativeAdapter::control(uint8_t command, const Bytes &data, unsigned timeoutMs) {
    if (active_ || !error_.empty()) return false;
    Busy busy(active_);
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    if (data.empty() || (command != 0x22 && command != 0x24 && command != 0x31 && command != 0x34))
        return fail("unsupported DVI control");
    if (command == 0x24 && data.front() == 3 && data != Bytes({3, 0}))
        return fail("RX timestamps are unsupported; only disable is permitted");
    const auto bytes = Codec::command(command, data);
    if (bytes.empty()) return fail("DVI control exceeds envelope limit");
    if (!writeUntil(deadline, bytes)) return false;
    Frame frame;
    if (!readUntil(deadline, frame)) return false;
    if (frame.kind == Frame::Error) return fail("DVI adapter returned an error");
    if (frame.kind != Frame::Reply || frame.command != static_cast<uint8_t>(command + 0x10)
        || frame.data.empty() || frame.data.front() != data.front())
        return fail("unexpected DVI control acknowledgement");
    return true;
}
bool NativeAdapter::sendCan(uint32_t id, const Bytes &payload, unsigned timeoutMs) {
    if (active_ || !error_.empty()) return false;
    Busy busy(active_);
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    const auto bytes = Codec::can(id, payload);
    if (bytes.empty()) return fail("unqualified CAN identifier or outgoing ISO-TP length");
    if (!writeUntil(deadline, bytes)) return false;
    Frame frame;
    if (!readUntil(deadline, frame)) return false;
    if (frame.kind != Frame::Reply || frame.command != 0x20 || frame.data != Bytes({0}))
        return fail("unexpected DVI transmit acknowledgement");
    // Adapter acceptance is not an ECU reply or proof of bus delivery.
    return true;
}
}}
