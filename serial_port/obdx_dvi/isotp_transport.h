// SPDX-License-Identifier: GPL-3.0-only
#ifndef FASTECU_OBDX_ISOTP_TRANSPORT_H
#define FASTECU_OBDX_ISOTP_TRANSPORT_H
#include <cstdint>
#include <vector>

namespace fastecu { namespace obdx {
using Payload = std::vector<uint8_t>;
struct CanFrame {
    uint32_t id;
    Payload data;
};
enum class LinkStatus { Ok, Timeout, Disconnected, IoError, Unsupported };
enum class IsoTpStatus {
    Ok, InvalidArgument, Timeout, Disconnected, IoError, Unsupported,
    ProtocolError, FlowControlOverflow, FlowControlWaitLimit, Busy, Faulted
};
// Raw classical CAN: data includes ISO-TP PCI, with no adapter autoformatting.
// All calls must honor their remaining time budget. send(Ok) means bus transmission
// completed, not merely queue admission; otherwise STmin cannot be enforced here.
// No concrete device backend is supplied. One caller thread owns each context/link.
struct CanLink {
    virtual ~CanLink() {}
    virtual LinkStatus send(const CanFrame &, uint64_t timeoutUs) = 0;
    virtual LinkStatus receive(CanFrame &, uint64_t timeoutUs) = 0;
    virtual LinkStatus waitUs(uint64_t delayUs, uint64_t timeoutUs) = 0;
    virtual uint64_t monotonicUs() const = 0;
};
class IsoTpTransport {
public:
    IsoTpTransport(CanLink &link, uint32_t txId, uint32_t rxId)
        : link_(link), txId_(txId), rxId_(rxId) {}
    IsoTpTransport(const IsoTpTransport &) = delete;
    IsoTpTransport &operator=(const IsoTpTransport &) = delete;
    IsoTpStatus send(const Payload &, unsigned timeoutMs);
    IsoTpStatus receive(Payload &, unsigned timeoutMs);
    IsoTpStatus exchange(const Payload &, Payload &, unsigned timeoutMs);
private:
    CanLink &link_;
    uint32_t txId_, rxId_;
    bool active_ = false, faulted_ = false;
    uint64_t deadline_ = 0, lastClock_ = 0;
    unsigned framesSeen_ = 0;
    IsoTpStatus begin(unsigned timeoutMs);
    IsoTpStatus finish(IsoTpStatus);
    IsoTpStatus remaining(uint64_t &);
    IsoTpStatus sendFrame(const Payload &);
    IsoTpStatus next(CanFrame &);
    IsoTpStatus wait(uint64_t);
    IsoTpStatus flowControl(uint8_t &blockSize, uint64_t &separationUs);
    IsoTpStatus sendPayload(const Payload &);
    IsoTpStatus receivePayload(Payload &);
};
}}
#endif
