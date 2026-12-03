// SPDX-License-Identifier: GPL-3.0-only
#ifndef FASTECU_OBDX_QT_SERIAL_TRANSPORT_H
#define FASTECU_OBDX_QT_SERIAL_TRANSPORT_H
#include <QByteArray>
#include <QIODevice>
#include <QStringList>
#include "native_adapter.h"
#include "isotp_transport.h"

namespace fastecu { namespace obdx {
QString nativePrefix();
bool nativeSelected(const QStringList &);
QStringList nativeChoices(const QStringList &serialChoices);
QStringList serialSelectionSnapshot(const QStringList &available, int index, const QString &displayedText);
QString nativeRefusal();
bool nativeEcuOperationAllowed(const QStringList &selection, const QString &operation);

class QtSerialWire : public Wire {
public:
    explicit QtSerialWire(QIODevice &device) : device_(device) {}
    bool write(unsigned timeoutMs, const Bytes &) override;
    bool read(unsigned timeoutMs, Bytes &) override;
private:
    QIODevice &device_;
    bool active_ = false;
    uint64_t lastClock_ = 0;
    bool beginDeadline(unsigned timeoutMs, uint64_t &deadline);
    bool timeLeft(uint64_t deadline, unsigned &budget);
};
// No live device or raw-CAN backend is constructed here. Tests inject both.
class GuardedQtTransport {
public:
    GuardedQtTransport(QIODevice &device, CanLink &link, uint32_t txId, uint32_t rxId)
        : device_(device), transport_(link,txId,rxId), txId_(txId), rxId_(rxId) {}
    bool writeFrame(const QByteArray &, unsigned timeoutMs);
    bool readFrame(unsigned timeoutMs, QByteArray &);
    bool isOpen() const { return device_.isOpen(); }
    bool close();
    bool flashCapable() const { return false; }
    QString error() const { return error_; }
private:
    QIODevice &device_;
    IsoTpTransport transport_;
    uint32_t txId_, rxId_;
    bool active_ = false, pending_ = false, closeFailed_ = false;
    uint8_t pendingParameter_ = 0;
    QString error_;
};
}}
#endif
