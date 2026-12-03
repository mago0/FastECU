#include "native_adapter.h"
#include "codec_ffi.h"
#include <cassert>
#include <deque>
#include <iostream>
#include <functional>

using namespace fastecu::obdx;
struct FakeWire : Wire {
    std::deque<Bytes> incoming;
    std::vector<Bytes> outgoing;
    bool failWrite = false, failRead = false;
    std::function<void()> duringWrite;
    uint64_t clock = 0, writeCost = 0;
    unsigned readCalls = 0, lastWriteBudget = 0;
    uint64_t monotonicMs() const override { return clock; }
    bool write(unsigned timeoutMs, const Bytes &bytes) override {
        assert(timeoutMs > 0 && timeoutMs <= 60000);
        lastWriteBudget = timeoutMs;
        if (failWrite) return false;
        outgoing.push_back(bytes);
        clock += writeCost;
        if (duringWrite) duringWrite();
        return true;
    }
    bool read(unsigned, Bytes &bytes) override {
        ++readCalls;
        bytes.clear();
        if (failRead) return false;
        if (!incoming.empty()) { bytes = incoming.front(); incoming.pop_front(); }
        return true;
    }
};
Bytes packet(uint8_t cmd, const Bytes &payload) {
    Bytes bytes{cmd, static_cast<uint8_t>(payload.size())};
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    unsigned sum = 0;
    for (auto b : bytes) sum += b;
    bytes.push_back(static_cast<uint8_t>(0xff - (sum & 0xff)));
    return bytes;
}
int main() {
    unsigned count = 0;
    auto test = [&](const char *name, void (*fn)()) { fn(); ++count; std::cout << name << " PASS\n"; };
    test("library info frame", [] {
        assert(Codec::command(0x22, {0}) == Bytes({0x22, 0x01, 0x00, 0xdc}));
    });
    test("bounded library CAN frame", [] {
        auto bytes = Codec::can(0x7e0, {1, 0});
        assert(bytes == packet(0x10, {0, 0, 7, 0xe0, 1, 0}));
        assert(Codec::can(0x800, {1}).empty());
        assert(Codec::can(0x7e0, Bytes(8, 0)).empty());
        assert(Codec::can(0x7e0, {}).empty());
    });
    test("fragmented and coalesced incoming frames", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        auto ack = packet(0x32, {2, 1});
        auto rx = packet(0x08, {0, 0, 7, 0xe8, 2, 0x49, 6});
        wire.incoming.push_back(Bytes(ack.begin(), ack.begin()+1));
        Bytes rest(ack.begin()+1, ack.end()); rest.insert(rest.end(), rx.begin(), rx.end());
        wire.incoming.push_back(rest);
        Frame frame;
        assert(adapter.receive(50, frame) && frame.kind == Frame::Reply && frame.command == 0x32);
        assert(adapter.receive(50, frame) && frame.kind == Frame::Can && frame.id == 0x7e8);
        assert(frame.data == Bytes({2, 0x49, 6}));
    });
    test("corrupt checksum fails closed", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        auto bad = packet(0x32, {1, 2}); bad.back() ^= 1;
        wire.incoming.push_back(bad); Frame frame;
        assert(!adapter.receive(50, frame) && !adapter.error().empty());
        wire.incoming.push_back(packet(0x32, {1, 2}));
        assert(!adapter.receive(50, frame));
    });
    test("invalid length and empty receive are bounded", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back({9, 0xff, 0xff}); Frame frame;
        assert(!adapter.receive(50, frame));
        FakeWire empty; NativeAdapter timeout(empty);
        assert(!timeout.receive(1, frame) && !timeout.error().empty());
    });
    test("adapter error is not a successful ACK", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x7f, {0x31, 5}));
        assert(!adapter.control(0x31, {2, 0}, 50));
        assert(wire.outgoing.size() == 1);
    });
    test("ACK must echo requested subcommand", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x41, {1, 1}));
        assert(!adapter.control(0x31, {2, 0}, 50));
    });
    test("control uses one write and never retries", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x41, {2, 0}));
        assert(adapter.control(0x31, {2, 0}, 50));
        assert(wire.outgoing == std::vector<Bytes>({packet(0x31, {2, 0})}));
    });
    test("failed wire write poisons ownership", [] {
        FakeWire wire; NativeAdapter adapter(wire); wire.failWrite = true;
        assert(!adapter.control(0x31, {2, 0}, 50));
        wire.failWrite = false;
        assert(!adapter.control(0x31, {2, 0}, 50) && wire.outgoing.empty());
    });
    test("read disconnect propagates", [] {
        FakeWire wire; NativeAdapter adapter(wire); wire.failRead = true;
        Frame frame; assert(!adapter.receive(50, frame));
    });
    test("flash-sized payload refused before wire", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        Bytes flashPage(260, 0x55);
        assert(!adapter.sendCan(0x7e0, flashPage, 50) && wire.outgoing.empty());
        assert(!adapter.flashCapable());
    });
    test("no polling or auto-identify on construction", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        assert(wire.outgoing.empty() && !adapter.flashCapable());
    });
    test("outgoing ACK is separate from ECU result", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x20, {0}));
        assert(adapter.sendCan(0x7e0, {9, 6}, 50));
        assert(wire.outgoing == std::vector<Bytes>({packet(0x10, {0, 0, 7, 0xe0, 9, 6})}));
        Frame frame; assert(!adapter.receive(1, frame)); // no ECU reply was supplied
    });
    test("invalid deadline cannot write", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        assert(!adapter.control(0x31, {2, 0}, 0) && wire.outgoing.empty());
        FakeWire second; NativeAdapter invalid(second);
        assert(!invalid.sendCan(0x7e0, {1}, 60001) && second.outgoing.empty());
    });
    test("reentrant operations do not reach wire", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.duringWrite = [&] {
            Frame frame;
            assert(!adapter.control(0x31, {2, 0}, 50));
            assert(!adapter.receive(50, frame));
            assert(!adapter.sendCan(0x7e0, {1}, 50));
        };
        wire.incoming.push_back(packet(0x41, {2, 0}));
        assert(adapter.control(0x31, {2, 0}, 50));
        assert(wire.outgoing.size() == 1);
    });
    test("coalesced receive buffer is bounded", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(Bytes(8201, 0));
        Frame frame;
        assert(!adapter.receive(50, frame));
    });
    test("timestamp enabling is refused before wire", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x34, {3, 1}));
        assert(!adapter.control(0x24, {3, 1}, 50) && wire.outgoing.empty());
    });
    test("late write ACK cannot extend operation deadline", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.writeCost = 60;
        wire.incoming.push_back(packet(0x20, {0}));
        assert(!adapter.sendCan(0x7e0, {9, 6}, 5));
        assert(wire.outgoing.size() == 1 && wire.readCalls == 0 && wire.lastWriteBudget == 5);
    });
    static_assert(sizeof(ObdxDecoded) == 4108, "C ABI decoded structure size");
    std::cout << count << "/" << count << " native adapter scenarios PASS\n";
}
