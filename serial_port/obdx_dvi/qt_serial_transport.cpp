// SPDX-License-Identifier: GPL-3.0-only
#include "qt_serial_transport.h"
#include <limits>
#include <QScopedValueRollback>
#include <QSignalBlocker>

namespace fastecu { namespace obdx {
namespace {
QString statusText(IsoTpStatus status) {
    switch (status) {
    case IsoTpStatus::Ok: return {};
    case IsoTpStatus::Timeout: return QStringLiteral("ISO-TP timeout");
    case IsoTpStatus::Disconnected: return QStringLiteral("ISO-TP disconnected");
    case IsoTpStatus::IoError: return QStringLiteral("ISO-TP I/O failure");
    case IsoTpStatus::Unsupported: return QStringLiteral("ISO-TP backend unqualified or unsupported");
    case IsoTpStatus::ProtocolError: return QStringLiteral("ISO-TP malformed response");
    case IsoTpStatus::FlowControlOverflow: return QStringLiteral("ISO-TP flow-control overflow");
    case IsoTpStatus::FlowControlWaitLimit: return QStringLiteral("ISO-TP flow-control wait limit");
    case IsoTpStatus::Busy: return QStringLiteral("ISO-TP busy");
    case IsoTpStatus::Faulted: return QStringLiteral("ISO-TP context faulted; release the interface");
    case IsoTpStatus::InvalidArgument: return QStringLiteral("ISO-TP invalid argument");
    }
    return QStringLiteral("ISO-TP unknown error");
}
}
QString nativePrefix() { return QStringLiteral("OBDX Pro native (unqualified): "); }
bool nativeSelected(const QStringList &selection) {
    for (const auto &entry : selection) if (entry.startsWith(nativePrefix())) return true;
    return false;
}
QStringList nativeChoices(const QStringList &choices) {
    auto result = choices;
    for (const auto &choice : choices) result.append(nativePrefix() + choice);
    return result;
}
QStringList serialSelectionSnapshot(const QStringList &available, int index, const QString &displayedText) {
    if (index < 0 || index >= available.size() || displayedText.isEmpty() || available.at(index) != displayedText)
        return {};
    return {available.at(index)};
}
QString nativeRefusal() {
    return QStringLiteral("Native OBDX backend is unqualified; device open and flash operations are refused.");
}
bool nativeEcuOperationAllowed(const QStringList &selection, const QString &) {
    // Even the existing Read module probes RequestDownload, so it is not a safe bench-read entry point.
    return !nativeSelected(selection);
}
bool QtSerialWire::beginDeadline(unsigned timeoutMs, uint64_t &deadline) {
    lastClock_ = monotonicMs();
    if (lastClock_ > std::numeric_limits<uint64_t>::max() - timeoutMs) return false;
    deadline = lastClock_ + timeoutMs;
    return true;
}
bool QtSerialWire::timeLeft(uint64_t deadline, unsigned &budget) {
    const auto now = monotonicMs();
    if (now < lastClock_ || now >= deadline) return false;
    lastClock_ = now;
    budget = static_cast<unsigned>(deadline - now);
    return true;
}
bool QtSerialWire::write(unsigned timeoutMs, const Bytes &data) {
    if (active_ || !timeoutMs || timeoutMs > 60000 || data.empty() || data.size() > 4100) return false;
    QScopedValueRollback<bool> busy(active_, true);
    const QSignalBlocker blocked(&device_);
    if (!device_.isOpen() || !device_.isWritable()) return false;
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    size_t offset = 0;
    unsigned stalled = 0, budget;
    while (offset < data.size()) {
        if (!timeLeft(deadline, budget) || !device_.isOpen()) return false;
        const auto accepted = device_.write(reinterpret_cast<const char *>(data.data() + offset),
                                            static_cast<qint64>(data.size() - offset));
        if (accepted < 0 || static_cast<uint64_t>(accepted) > data.size() - offset) return false;
        if (!timeLeft(deadline, budget)) return false;
        if (accepted == 0) {
            if (++stalled > 8 || !device_.waitForBytesWritten(static_cast<int>(budget))) return false;
        } else {
            offset += static_cast<size_t>(accepted);
            stalled = 0;
        }
    }
    for (unsigned waits = 0; device_.bytesToWrite() > 0; ++waits) {
        if (!timeLeft(deadline, budget) || waits == 8 || !device_.isOpen()
            || !device_.waitForBytesWritten(static_cast<int>(budget))) return false;
    }
    return device_.isOpen() && timeLeft(deadline, budget);
}
bool QtSerialWire::read(unsigned timeoutMs, Bytes &data) {
    if (active_ || !timeoutMs || timeoutMs > 60000) return false;
    QScopedValueRollback<bool> busy(active_, true);
    const QSignalBlocker blocked(&device_);
    data.clear();
    if (!device_.isOpen() || !device_.isReadable()) return false;
    uint64_t deadline;
    if (!beginDeadline(timeoutMs, deadline)) return false;
    unsigned budget;
    auto available = device_.bytesAvailable();
    if (!timeLeft(deadline, budget)) return false;
    if (available <= 0) {
        if (!device_.waitForReadyRead(static_cast<int>(budget)) || !timeLeft(deadline, budget)) return false;
        available = device_.bytesAvailable();
    }
    if (!device_.isOpen() || !timeLeft(deadline, budget) || available <= 0 || available > 8200) return false;
    const auto bytes = device_.read(available);
    if (bytes.isEmpty() || !device_.isOpen() || !timeLeft(deadline, budget)) return false;
    data.assign(reinterpret_cast<const uint8_t *>(bytes.constData()),
                reinterpret_cast<const uint8_t *>(bytes.constData()) + bytes.size());
    return true;
}
bool GuardedQtTransport::writeFrame(const QByteArray &frame, unsigned timeoutMs) {
    if (active_) return false;
    QScopedValueRollback<bool> busy(active_, true);
    error_.clear();
    if (closeFailed_ || !device_.isOpen() || !device_.isWritable()) {
        error_ = QStringLiteral("Native interface is closed or failed to release"); return false;
    }
    if (pending_) { error_ = QStringLiteral("Native read response is still pending"); return false; }
    if (frame.size() != 6) { error_ = QStringLiteral("Only addressed mode 09 CID/CVN reads are permitted"); return false; }
    uint32_t id = 0;
    for (int i = 0; i < 4; ++i) id = (id << 8) | static_cast<uint8_t>(frame.at(i));
    const auto parameter = static_cast<uint8_t>(frame.at(5));
    if (id != txId_ || static_cast<uint8_t>(frame.at(4)) != 9 || (parameter != 4 && parameter != 6)) {
        error_ = QStringLiteral("Native write/erase/control request refused before transport I/O"); return false;
    }
    const auto status = transport_.send({9, parameter}, timeoutMs);
    if (status != IsoTpStatus::Ok) { error_ = statusText(status); return false; }
    pendingParameter_ = parameter;
    pending_ = true;
    return true;
}
bool GuardedQtTransport::readFrame(unsigned timeoutMs, QByteArray &frame) {
    if (active_) return false;
    QScopedValueRollback<bool> busy(active_, true);
    error_.clear();
    if (closeFailed_ || !device_.isOpen() || !device_.isReadable() || !pending_) {
        error_ = QStringLiteral("No owned native read response is pending"); return false;
    }
    Payload payload;
    const auto status = transport_.receive(payload, timeoutMs);
    pending_ = false;
    if (status != IsoTpStatus::Ok) { error_ = statusText(status); return false; }
    if (payload.size() < 3 || payload[0] != 0x49 || payload[1] != pendingParameter_) {
        error_ = QStringLiteral("Unexpected mode 09 response"); return false;
    }
    QByteArray result;
    for (int shift = 24; shift >= 0; shift -= 8) result.append(char((rxId_ >> shift) & 0xff));
    result.append(reinterpret_cast<const char *>(payload.data()), static_cast<int>(payload.size()));
    frame = result;
    return true;
}
bool GuardedQtTransport::close() {
    if (active_) return false;
    QScopedValueRollback<bool> busy(active_, true);
    const QSignalBlocker blocked(&device_);
    device_.close();
    closeFailed_ = device_.isOpen();
    if (closeFailed_) { error_ = QStringLiteral("Native interface close failed; ownership retained"); return false; }
    pending_ = false;
    return true;
}
}}
