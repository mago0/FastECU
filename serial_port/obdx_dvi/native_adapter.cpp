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
bool NativeAdapter::readCanFormatting(unsigned timeoutMs, CanFormatting &out) {
    if (active_ || !error_.empty()) return false;
    Busy busy(active_);
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    uint8_t rx, tx;
    if (!readSettingUntil(0x34, 0x0b, deadline, rx) || !readSettingUntil(0x34, 0x0f, deadline, tx))
        return false;
    if (rx > 1 || tx > 1) return fail("invalid formatting flag");
    out = {rx == 1, tx == 1};
    return true;
}
bool NativeAdapter::readSettingUntil(uint8_t cmd, uint8_t sub, uint64_t deadline, uint8_t &value) {
    if (!buffer_.empty()) return fail("unsolicited input before setting query");
    if (!writeUntil(deadline, Codec::command(cmd, {sub}))) return false;
    Frame frame;
    if (!readUntil(deadline, frame)) return false;
    if (frame.kind != Frame::Reply || frame.command != cmd + 0x10 || frame.data.size() != 2
        || frame.data[0] != sub || !buffer_.empty())
        return fail("unexpected adapter setting readback");
    value = frame.data[1];
    return true;
}
bool NativeAdapter::readRomPage(uint32_t address, uint64_t deadline, Bytes &image) {
    Bytes packet(15); // short DVI envelope: header, CAN ID, eight-byte request, checksum
    if (obdx_encode_lf79103p_page(address, packet.data(), packet.size()) != 15)
        return fail("invalid LF79103P page address");
    if (!writeUntil(deadline, packet)) return false;
    Frame frame;
    if (!readUntil(deadline, frame)) return false;
    if (frame.kind != Frame::Reply || frame.command != 0x20 || frame.data != Bytes({0}))
        return fail("missing adapter transmit acknowledgement");
    for (unsigned pending = 0;; ++pending) {
        if (!readUntil(deadline, frame)) return false;
        if (frame.kind != Frame::Can || frame.id != 0x7e8)
            return fail("unexpected page response source");
        if (frame.data == Bytes({0x7f,0x23,0x78}) && pending < 8) continue;
        if (frame.data.size() != 1025 || frame.data[0] != 0x63 || !buffer_.empty())
            return fail("invalid or ambiguous ROM page response");
        image.insert(image.end(), frame.data.begin()+1, frame.data.end());
        return true;
    }
}
bool NativeAdapter::readLf79103pImage(unsigned pageTimeoutMs, Bytes &image) {
    if (active_ || !error_.empty()) return false;
    Busy busy(active_);
    uint64_t deadline;
    if (!beginDeadline(pageTimeoutMs, deadline)) return false;
    // The pinned encoder uses ID4 + PDU, and the decoder accepts legacy RX envelopes.
    // Query rather than changing modes; never guess a fallback on an unsupported GET.
    const uint8_t settings[][3] = {
        {0x31,0x01,2}, {0x34,0x15,6}, // high-speed CAN, 500 kbit/s
        {0x34,0x0b,1}, {0x34,0x0f,1}, // adapter RX reassembly and TX formatting
        {0x34,0x17,0}, {0x24,0x05,0}  // no remote-request flag, legacy RX format
    };
    for (const auto &setting : settings) {
        uint8_t observed;
        if (!readSettingUntil(setting[0],setting[1],deadline,observed)) return false;
        if (observed != setting[2]) return fail("incompatible VX page framing or network mode");
    }
    Bytes staged;
    staged.reserve(0x200000);
    for (uint32_t address=0; address<0x200000; address+=1024) {
        if (!beginDeadline(pageTimeoutMs, deadline) || !readRomPage(address, deadline, staged)) {
            error_ += " at ROM byte " + std::to_string(address);
            return false;
        }
    }
    image.swap(staged);
    return true;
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
