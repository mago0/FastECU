#include "native_adapter.h"
#include "codec_ffi.h"
#include <algorithm>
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
// Independent fixture: accept only the six GETs, then the fixed, ascending page requests.
struct PageWire : FakeWire {
    unsigned settings = 0, pages = 0;
    enum Fault { None, OtherBus, OtherBaud, FormatOff, Rtr, Extended, MissingAck, WrongId, WrongService,
                 ShortPage, ExtraPageByte, Denied, PendingLimit, MissingPage, Corrupt, Late } fault = None;
    static uint8_t expected(unsigned pos) { return uint8_t((pos*13) ^ (pos>>8) ^ (pos>>16)); }
    bool write(unsigned ms, const Bytes &bytes) override {
        assert(ms && incoming.empty());
        if (settings < 6) {
            const uint8_t subs[] = {1,0x15,0x0b,0x0f,0x17,0x05};
            const uint8_t values[] = {2,6,1,1,0,0};
            uint8_t sub = subs[settings], cmd = settings == 0 ? 0x31 : settings == 5 ? 0x24 : 0x34;
            assert(bytes == packet(cmd, {sub}));
            uint8_t val = values[settings];
            if ((settings == 0 && fault == OtherBus) || (settings == 1 && fault == OtherBaud) ||
                (settings == 3 && fault == FormatOff) || (settings == 4 && fault == Rtr) ||
                (settings == 5 && fault == Extended)) val ^= 1;
            incoming.push_back(packet(cmd+0x10,{sub,val})); ++settings; return true;
        }
        unsigned pos = pages * 1024;
        assert(pages < 2048);
        assert(bytes == packet(0x10, {0,0,7,0xe0,0x23,0x24,0,uint8_t(pos>>16),
                                      uint8_t(pos>>8),uint8_t(pos),4,0}));
        // Inject failure after good pages so a partial image exists inside the reader.
        auto mode = pages++ == 2 ? fault : None;
        if (mode == Late) clock += ms;
        Bytes stream = packet(0x20,{0});
        if (mode == MissingAck) stream.clear();
        auto append = [&](const Bytes &b) { stream.insert(stream.end(), b.begin(), b.end()); };
        if (mode == Denied) append(packet(8,{0,0,7,0xe8,0x7f,0x23,0x33}));
        else {
            unsigned pending = mode == PendingLimit ? 9 : (pages == 1 ? 1 : 0);
            for (unsigned i=0; i<pending; ++i) append(packet(8,{0,0,7,0xe8,0x7f,0x23,0x78}));
            if (mode != MissingPage) {
                unsigned n = mode == ShortPage ? 1023 : mode == ExtraPageByte ? 1025 : 1024;
                Bytes b{9,uint8_t((n+5)>>8),uint8_t(n+5),0,0,7,uint8_t(mode == WrongId ? 0xe9 : 0xe8),
                        uint8_t(mode == WrongService ? 0x62 : 0x63)};
                for (unsigned i=0; i<n; ++i) b.push_back(expected(pos+i));
                uint8_t sum=0xff; for (auto x : b) sum -= x;
                b.push_back(sum ^ (mode == Corrupt)); append(b);
            }
        }
        // A BLE notification can end mid-header or contain the ACK plus part of the response.
        for (size_t i=0; i<stream.size(); i+=20)
            incoming.emplace_back(stream.begin()+i, stream.begin()+std::min(i+20,stream.size()));
        return true;
    }
};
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
    test("BLE-sized chunks preserve a synthetic page response", [] {
        // The fixture models a legacy large RX envelope, not the VX's negotiated mode or MTU.
        Bytes payload{0x63};
        for (unsigned i = 0; i < 1024; ++i) payload.push_back(static_cast<uint8_t>(i ^ (i >> 8)));
        Bytes envelope{9, 4, 5, 0, 0, 7, 0xe8}; // 1029-byte body: CAN ID + service + page
        envelope.insert(envelope.end(), payload.begin(), payload.end());
        uint8_t checksum = 0xff;
        for (auto b : envelope) checksum -= b;
        envelope.push_back(checksum);
        for (size_t chunk : {1, 20, 185}) {
            FakeWire wire; NativeAdapter adapter(wire);
            for (size_t pos = 0; pos < envelope.size(); pos += chunk) {
                auto end = std::min(pos + chunk, envelope.size());
                wire.incoming.emplace_back(envelope.begin()+pos, envelope.begin()+end);
            }
            Frame frame;
            assert(adapter.receive(50, frame) && frame.kind == Frame::Can && frame.id == 0x7e8);
            assert(frame.data == payload && wire.outgoing.empty());
        }
    });
    test("loss during fragmented RX does not publish partial data or replay", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back({9, 4, 5, 0, 0, 7, 0xe8, 0x63});
        Frame frame; frame.id = 123; frame.data = {1, 2};
        assert(!adapter.receive(50, frame));
        assert(frame.id == 123 && frame.data == Bytes({1, 2}));
        const auto reads = wire.readCalls;
        wire.incoming.push_back(packet(0x20, {0}));
        assert(!adapter.receive(50, frame) && wire.readCalls == reads && wire.outgoing.empty());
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
    test("adapter format readback emits only GETs", [] {
        FakeWire wire; NativeAdapter adapter(wire);
        wire.incoming.push_back(packet(0x44, {0x0b, 1}));
        wire.incoming.push_back(packet(0x44, {0x0f, 0}));
        CanFormatting out = {};
        assert(adapter.readCanFormatting(50, out) && out.rxReassembly && !out.txFormatting);
        assert(wire.outgoing == std::vector<Bytes>({{0x34,1,0x0b,0xbf},{0x34,1,0x0f,0xbb}}));
    });
    test("incomplete or ambiguous format readback is not published", [] {
        for (const auto &invalid : std::vector<Bytes>{{0x0f}, {0x0f, 2}, {0x0b, 1}, {0x0f, 1, 0}}) {
            FakeWire wire; NativeAdapter adapter(wire);
            wire.incoming.push_back(packet(0x44, {0x0b, 1}));
            wire.incoming.push_back(packet(0x44, invalid));
            CanFormatting out = {false, true};
            assert(!adapter.readCanFormatting(50, out) && !out.rxReassembly && out.txFormatting);
            assert(!adapter.readCanFormatting(50, out) && wire.outgoing.size() == 2);
        }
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
    test("LF79103P complete image via native DVI, fragmented notifications and pending", [] {
        PageWire wire; NativeAdapter adapter(wire); Bytes image{0xaa};
        assert(adapter.readLf79103pImage(500, image));
        assert(wire.settings == 6 && wire.pages == 2048 && wire.incoming.empty());
        assert(image.size() == 2097152);
        for (unsigned i=0; i<image.size(); ++i) assert(image[i] == PageWire::expected(i));
    });
    test("LF79103P rejects incompatible framing before first page", [] {
        for (auto fault : {PageWire::OtherBus, PageWire::OtherBaud, PageWire::FormatOff, PageWire::Rtr, PageWire::Extended}) {
            PageWire wire; wire.fault=fault; NativeAdapter adapter(wire); Bytes image{0xaa};
            assert(!adapter.readLf79103pImage(500,image) && wire.pages == 0 && image == Bytes({0xaa}));
        }
    });
    test("LF79103P contains failures mid-image with no publish or replay", [] {
        for (auto fault : {PageWire::MissingAck, PageWire::WrongId, PageWire::WrongService, PageWire::ShortPage,
                           PageWire::ExtraPageByte, PageWire::Denied, PageWire::PendingLimit,
                           PageWire::MissingPage, PageWire::Corrupt, PageWire::Late}) {
            PageWire wire; wire.fault=fault; NativeAdapter adapter(wire); Bytes image{0xaa};
            assert(!adapter.readLf79103pImage(500,image) && image == Bytes({0xaa}));
            assert(adapter.error().find("2048") != std::string::npos);
            assert(!adapter.readLf79103pImage(500,image) && wire.pages == 3);
        }
    });
    test("page encoder bounds do not permit other sizes or addresses", [] {
        Bytes sentinel(15,0xaa);
        for (auto address : {1u, 0x1fffffu, 0x200000u, 0xffffffffu})
            assert(obdx_encode_lf79103p_page(address,sentinel.data(),15) < 0);
        assert(obdx_encode_lf79103p_page(0,sentinel.data(),14) < 0 && sentinel == Bytes(15,0xaa));
        assert(Codec::can(0x7e0, Bytes(8,0)).empty());
    });
    static_assert(sizeof(ObdxDecoded) == 4108, "C ABI decoded structure size");
    std::cout << count << "/" << count << " native adapter scenarios PASS\n";
}
