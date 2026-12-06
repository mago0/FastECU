// SPDX-License-Identifier: GPL-3.0-only
// Qt defines emit before application headers; the model-independent header must tolerate it.
#define emit
#include "isotp_transport.h"
#undef emit
#include <algorithm>
#include <cassert>
#include <deque>
#include <functional>
#include <iostream>
#include <limits>

using namespace fastecu::obdx;
const uint32_t txId = 0x7e0, rxId = 0x7e8;
struct MockCan : CanLink {
    uint64_t clock = 0, sendCost = 0, readCost = 0;
    LinkStatus sendStatus = LinkStatus::Ok, readStatus = LinkStatus::Ok, waitStatus = LinkStatus::Ok;
    std::deque<CanFrame> incoming;
    std::vector<CanFrame> outgoing;
    std::vector<uint64_t> sendBudgets, readBudgets, waits;
    std::function<void()> duringSend;
    mutable std::function<void()> duringClock;
    LinkStatus send(const CanFrame &frame, uint64_t timeoutUs) override {
        sendBudgets.push_back(timeoutUs);
        if (sendStatus != LinkStatus::Ok) return sendStatus;
        outgoing.push_back(frame);
        clock += sendCost;
        if (duringSend) duringSend();
        return LinkStatus::Ok;
    }
    LinkStatus receive(CanFrame &frame, uint64_t timeoutUs) override {
        readBudgets.push_back(timeoutUs);
        if (readStatus != LinkStatus::Ok) return readStatus;
        if (incoming.empty()) return LinkStatus::Timeout;
        frame = incoming.front(); incoming.pop_front(); clock += readCost;
        return LinkStatus::Ok;
    }
    LinkStatus waitUs(uint64_t delayUs, uint64_t timeoutUs) override {
        assert(delayUs < timeoutUs);
        waits.push_back(delayUs);
        if (waitStatus != LinkStatus::Ok) return waitStatus;
        clock += delayUs;
        return LinkStatus::Ok;
    }
    uint64_t monotonicUs() const override {
        // A moved std::function need not be empty; this hook must run only once.
        if (duringClock) { auto callback = std::move(duringClock); duringClock = nullptr; callback(); }
        return clock;
    }
};
Payload pattern(size_t count) {
    Payload bytes; for (size_t i = 0; i < count; ++i) bytes.push_back(static_cast<uint8_t>(i));
    return bytes;
}
CanFrame sf(const Payload &payload, uint32_t id = rxId) {
    assert(!payload.empty() && payload.size() <= 7);
    Payload data(8, 0); data[0] = static_cast<uint8_t>(payload.size());
    std::copy(payload.begin(), payload.end(), data.begin()+1);
    return {id, data};
}
CanFrame fc(uint8_t status = 0, uint8_t blockSize = 0, uint8_t stmin = 0, uint32_t id = rxId) {
    return {id, {static_cast<uint8_t>(0x30 | status), blockSize, stmin, 0, 0, 0, 0, 0}};
}
void queueMulti(MockCan &link, const Payload &payload) {
    assert(payload.size() >= 8 && payload.size() <= 4095);
    Payload first{static_cast<uint8_t>(0x10 | (payload.size() >> 8)), static_cast<uint8_t>(payload.size())};
    first.insert(first.end(), payload.begin(), payload.begin()+6);
    link.incoming.push_back({rxId, first});
    unsigned sequence = 1;
    for (size_t i = 6; i < payload.size(); i += 7) {
        Payload data(8, 0); data[0] = static_cast<uint8_t>(0x20 | sequence);
        std::copy(payload.begin()+i, payload.begin()+std::min(i+7, payload.size()), data.begin()+1);
        link.incoming.push_back({rxId, data}); sequence = (sequence+1) & 15;
    }
}
int main() {
    unsigned count = 0;
    auto test = [&](const char *name, void (*fn)()) { fn(); ++count; std::cout << name << " PASS\n"; };
    test("single frame exchange preserves payload and IDs", [] {
        MockCan link; IsoTpTransport transport(link, txId, rxId);
        link.incoming.push_back(sf({0x49, 6, 1}));
        Payload reply;
        assert(transport.exchange({9, 6}, reply, 50) == IsoTpStatus::Ok);
        assert(reply == Payload({0x49, 6, 1}));
        assert(link.outgoing.size() == 1 && link.outgoing[0].id == txId);
        assert(link.outgoing[0].data == Payload({2, 9, 6, 0, 0, 0, 0, 0}));
    });
    test("page-sized exchange segments an eight-byte request and reassembles 1025 bytes", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        const Payload request = pattern(8), expected = pattern(1025);
        link.incoming.push_back(fc()); queueMulti(link,expected);
        Payload reply;
        assert(transport.exchange(request,reply,1000) == IsoTpStatus::Ok && reply == expected);
        assert(link.incoming.empty() && link.outgoing.size() == 3);
        for (const auto &frame : link.outgoing) assert(frame.id == txId);
        assert(link.outgoing[0].data == Payload({0x10,8,0,1,2,3,4,5}));
        assert(link.outgoing[1].data == Payload({0x21,6,7,0,0,0,0,0}));
        assert(link.outgoing[2].data == Payload({0x30,0,0,0,0,0,0,0}));
    });
    test("flash-sized send segments and wraps sequence", [] {
        MockCan link; IsoTpTransport transport(link, txId, rxId);
        link.incoming.push_back(fc()); link.incoming.push_back(sf({0xf6}));
        const auto request = pattern(260); Payload reply;
        assert(transport.exchange(request, reply, 50) == IsoTpStatus::Ok);
        assert(link.outgoing.size() == 38);
        assert(link.outgoing[0].data[0] == 0x11 && link.outgoing[0].data[1] == 4);
        Payload actual(link.outgoing[0].data.begin()+2, link.outgoing[0].data.end());
        for (size_t i = 1; i < link.outgoing.size(); ++i) {
            assert(link.outgoing[i].id == txId && link.outgoing[i].data[0] == (0x20 | (i & 15)));
            actual.insert(actual.end(), link.outgoing[i].data.begin()+1, link.outgoing[i].data.end());
        }
        actual.resize(request.size()); assert(actual == request && reply == Payload({0xf6}));
    });
    test("nonzero block size waits at each boundary", [] {
        MockCan link; IsoTpTransport transport(link, txId, rxId);
        link.incoming.push_back(fc(0,2)); link.incoming.push_back(fc(0,2)); link.incoming.push_back(sf({1}));
        Payload reply; assert(transport.exchange(pattern(34),reply,50) == IsoTpStatus::Ok);
        assert(link.outgoing.size() == 5 && link.readBudgets.size() == 3);
    });
    test("eight wait flow controls are bounded and accepted", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        for (unsigned i=0;i<8;++i) link.incoming.push_back(fc(1));
        link.incoming.push_back(fc());
        assert(transport.send(pattern(20),50) == IsoTpStatus::Ok);
    });
    test("ninth wait flow control fails", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        for (unsigned i=0;i<9;++i) link.incoming.push_back(fc(1));
        assert(transport.send(pattern(20),50) == IsoTpStatus::FlowControlWaitLimit);
        assert(link.outgoing.size() == 1);
    });
    test("flow control overflow maps explicitly", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); link.incoming.push_back(fc(2));
        assert(transport.send(pattern(20),50) == IsoTpStatus::FlowControlOverflow);
    });
    test("reserved flow status and STmin fail closed", [] {
        for (auto frame : {fc(3), fc(0,0,0x80), fc(0,0,0xfa)}) {
            MockCan link; IsoTpTransport transport(link,txId,rxId); link.incoming.push_back(frame);
            assert(transport.send(pattern(20),50) == IsoTpStatus::ProtocolError);
        }
    });
    test("millisecond STmin honored between consecutive frames", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); link.incoming.push_back(fc(0,0,5));
        assert(transport.send(pattern(21),50) == IsoTpStatus::Ok);
        assert(link.waits == std::vector<uint64_t>({5000,5000}));
    });
    test("submillisecond STmin honored without real sleeps", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); link.incoming.push_back(fc(0,0,0xf3));
        assert(transport.send(pattern(21),50) == IsoTpStatus::Ok);
        assert(link.waits == std::vector<uint64_t>({300,300}));
    });
    test("STmin cannot extend operation deadline", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); link.incoming.push_back(fc(0,0,127));
        assert(transport.send(pattern(21),5) == IsoTpStatus::Timeout);
        assert(link.outgoing.size() == 2 && link.waits.empty());
    });
    test("multiframe reply reassembles and sends one flow control", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); queueMulti(link,pattern(20));
        Payload reply;
        assert(transport.exchange({9,6},reply,50) == IsoTpStatus::Ok && reply == pattern(20));
        assert(link.outgoing.size() == 2 && link.outgoing[1].data == Payload({0x30,0,0,0,0,0,0,0}));
    });
    test("wrong consecutive sequence preserves caller output", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); queueMulti(link,pattern(20));
        link.incoming[1].data[0] = 0x22; Payload reply{0xaa};
        assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError && reply == Payload({0xaa}));
    });
    test("short first frame length is malformed", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back({rxId,{0x10,7,0,0,0,0,0,0}}); Payload reply;
        assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError && link.outgoing.empty());
    });
    test("truncated single frame fails", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back({rxId,{5,1,2}}); Payload reply{0xaa};
        assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError && reply == Payload({0xaa}));
    });
    test("truncated consecutive frame fails", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); queueMulti(link,pattern(20));
        link.incoming[1].data = {0x21,1}; Payload reply;
        assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError);
    });
    test("extended first frame format is explicitly unsupported", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back({rxId,{0x10,0,0,0,0x10,0,0,0}}); Payload reply;
        assert(transport.receive(reply,50) == IsoTpStatus::Unsupported && link.outgoing.empty());
    });
    test("wrong CAN IDs do not answer flow control or request", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back(fc(2,0,0,rxId+1)); link.incoming.push_back(fc());
        link.incoming.push_back(sf({2},rxId+1)); link.incoming.push_back(sf({1}));
        Payload reply;
        assert(transport.exchange(pattern(20),reply,50) == IsoTpStatus::Ok && reply == Payload({1}));
    });
    test("missing ECU response is timeout not successful transmission", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); Payload reply{0xaa};
        assert(transport.exchange({9,6},reply,50) == IsoTpStatus::Timeout);
        assert(link.outgoing.size() == 1 && reply == Payload({0xaa}));
    });
    test("link errors map without retry", [] {
        const std::vector<std::pair<LinkStatus,IsoTpStatus>> cases = {
            {LinkStatus::Timeout,IsoTpStatus::Timeout}, {LinkStatus::Disconnected,IsoTpStatus::Disconnected},
            {LinkStatus::IoError,IsoTpStatus::IoError}, {LinkStatus::Unsupported,IsoTpStatus::Unsupported}};
        for (auto item : cases) {
            MockCan link; link.sendStatus=item.first; IsoTpTransport transport(link,txId,rxId);
            assert(transport.send({1},50) == item.second && link.sendBudgets.size() == 1 && link.readBudgets.empty());
        }
    });
    test("late send cannot consume a fresh response budget", [] {
        MockCan link; link.sendCost=6000; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back(sf({1})); Payload reply;
        assert(transport.exchange({1},reply,5) == IsoTpStatus::Timeout && link.readBudgets.empty());
        assert(link.sendBudgets == std::vector<uint64_t>({5000}));
    });
    test("late receive does not publish response", [] {
        MockCan link; link.readCost=6000; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back(sf({1})); Payload reply{0xaa};
        assert(transport.receive(reply,5) == IsoTpStatus::Timeout && reply == Payload({0xaa}));
    });
    test("wait disconnect maps explicitly", [] {
        MockCan link; link.waitStatus=LinkStatus::Disconnected; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back(fc(0,0,0xf1));
        assert(transport.send(pattern(21),50) == IsoTpStatus::Disconnected);
    });
    test("pending diagnostic replies remain protocol-layer decisions", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.incoming.push_back(sf({0x7f,0x31,0x78})); link.incoming.push_back(sf({0x71,1,2}));
        assert(transport.send({0x31,1,2},50) == IsoTpStatus::Ok);
        Payload reply; assert(transport.receive(reply,50) == IsoTpStatus::Ok && reply == Payload({0x7f,0x31,0x78}));
        assert(transport.receive(reply,50) == IsoTpStatus::Ok && reply == Payload({0x71,1,2}));
        assert(link.outgoing.size() == 1);
    });
    test("invalid length and addressing refuse before wire", [] {
        for (const auto &request : {Payload{},Payload(4096,0)}) {
            MockCan link; IsoTpTransport transport(link,txId,rxId);
            assert(transport.send(request,50) == IsoTpStatus::InvalidArgument && link.outgoing.empty());
        }
        MockCan link; IsoTpTransport invalid(link,0x800,rxId);
        assert(invalid.send({1},50) == IsoTpStatus::InvalidArgument && link.outgoing.empty());
    });
    test("failure poisons transfer until caller replaces context", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); Payload reply;
        assert(transport.exchange({1},reply,50) == IsoTpStatus::Timeout);
        link.incoming.push_back(sf({1}));
        assert(transport.receive(reply,50) == IsoTpStatus::Faulted && link.readBudgets.size() == 1);
    });
    test("reentrant calls cannot send or consume frames", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.duringSend=[&] { Payload reply; assert(transport.receive(reply,50) == IsoTpStatus::Busy);
            assert(transport.send({1},50) == IsoTpStatus::Busy); };
        link.incoming.push_back(sf({1})); Payload reply;
        assert(transport.exchange({1},reply,50) == IsoTpStatus::Ok && link.outgoing.size() == 1);
    });
    test("maximum supported payload reassembles with sequence wrap", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId); queueMulti(link,pattern(4095));
        Payload reply; assert(transport.receive(reply,1000) == IsoTpStatus::Ok && reply == pattern(4095));
        assert(link.outgoing.size() == 1);
    });
    test("empty and CAN FD shaped frames fail classical contract", [] {
        for (const auto &data : {Payload{},Payload(9,0)}) {
            MockCan link; IsoTpTransport transport(link,txId,rxId);
            link.incoming.push_back({rxId,data}); Payload reply;
            assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError);
        }
    });
    test("zero or overflowing deadline refuses before wire", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        assert(transport.send({1},0) == IsoTpStatus::InvalidArgument);
        link.clock=std::numeric_limits<uint64_t>::max()-100;
        assert(transport.send({1},5) == IsoTpStatus::InvalidArgument && link.outgoing.empty());
    });
    test("unrelated traffic is bounded even with stalled mock clock", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        for(unsigned i=0;i<8193;++i) link.incoming.push_back(sf({1},rxId+1));
        Payload reply;
        assert(transport.receive(reply,50) == IsoTpStatus::ProtocolError);
    });
    test("clock callback cannot reenter before transaction ownership", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.duringClock = [&] {
            Payload reply;
            assert(transport.send({1},50) == IsoTpStatus::Busy);
            assert(transport.receive(reply,50) == IsoTpStatus::Busy);
            assert(transport.exchange({1},reply,50) == IsoTpStatus::Busy);
            assert(link.outgoing.empty() && link.readBudgets.empty());
        };
        assert(transport.send({1},50) == IsoTpStatus::Ok && link.outgoing.size() == 1);
    });
    test("failed deadline validation releases transaction ownership", [] {
        MockCan link; IsoTpTransport transport(link,txId,rxId);
        link.clock=std::numeric_limits<uint64_t>::max()-100;
        assert(transport.send({1},5) == IsoTpStatus::InvalidArgument);
        link.clock=0;
        assert(transport.send({1},5) == IsoTpStatus::Ok && link.outgoing.size() == 1);
    });
    std::cout << count << "/" << count << " model-independent ISO-TP scenarios PASS\n";
}
