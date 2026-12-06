// SPDX-License-Identifier: GPL-3.0-only
#include "../qt_serial_transport.h"
#include "../../serial_port_actions_direct.h"
#include <QApplication>
#include <QComboBox>
#include <cstring>
#include <cassert>
#include <deque>
#include <functional>
#include <iostream>
using namespace fastecu::obdx;

struct MemoryDevice : QIODevice {
    QByteArray incoming, outgoing;
    qint64 chunk = 4096, queued = 0;
    bool zeroWrite = false, failWrite = false, failRead = false;
    bool waitWriteOk = true, waitReadOk = true, closeFails = false;
    int writes = 0, reads = 0, writeWaits = 0, readWaits = 0;
    std::function<void()> duringWrite;
    mutable std::function<void()> duringAvailable;
    MemoryDevice() { QIODevice::open(ReadWrite | Unbuffered); }
    bool isSequential() const override { return true; }
    qint64 bytesAvailable() const override {
        // A moved std::function need not be empty; this hook must run only once.
        if (duringAvailable) { auto callback=std::move(duringAvailable);duringAvailable=nullptr;callback(); }
        return incoming.size()+QIODevice::bytesAvailable();
    }
    qint64 bytesToWrite() const override { return queued; }
    bool waitForBytesWritten(int timeout) override {
        assert(timeout > 0 && timeout <= 60000); ++writeWaits;
        if (waitWriteOk) queued = 0;
        return waitWriteOk;
    }
    bool waitForReadyRead(int timeout) override {
        assert(timeout > 0 && timeout <= 60000); ++readWaits; return waitReadOk && !incoming.isEmpty();
    }
    void close() override { if (!closeFails) QIODevice::close(); }
    qint64 readData(char *data, qint64 maximum) override {
        ++reads; if (failRead) return -1;
        qint64 n=std::min<qint64>(maximum,std::min<qint64>(chunk,incoming.size()));
        std::memcpy(data,incoming.constData(),static_cast<size_t>(n)); incoming.remove(0,n); return n;
    }
    qint64 writeData(const char *data, qint64 count) override {
        ++writes;
        if (failWrite) return -1;
        if (zeroWrite) { if(duringWrite)duringWrite(); return 0; }
        const qint64 n=std::min(chunk,count); outgoing.append(data,n);
        if (duringWrite) duringWrite();
        return n;
    }
};
struct ClockedQtWire : QtSerialWire {
    uint64_t clock=0;
    explicit ClockedQtWire(QIODevice &device) : QtSerialWire(device) {}
    uint64_t monotonicMs() const override { return clock; }
};
struct MemorySerialPort : QSerialPort {
    int openCalls=0, writeCalls=0;
    QByteArray captured;
    ~MemorySerialPort() override { QIODevice::close(); }
    bool open(OpenMode mode) override { ++openCalls; return QIODevice::open(mode | Unbuffered); }
    void close() override { QIODevice::close(); }
    qint64 writeData(const char *data,qint64 n) override { ++writeCalls;captured.append(data,n);return n; }
    qint64 readData(char *,qint64) override { return 0; }
    bool waitForBytesWritten(int) override { return false; }
    bool waitForReadyRead(int) override { return false; }
};
struct RawMock : CanLink {
    std::deque<CanFrame> incoming;
    std::vector<CanFrame> outgoing;
    std::function<void()> duringSend;
    LinkStatus sendResult=LinkStatus::Ok;
    uint64_t monotonicUs() const override { return 0; }
    LinkStatus send(const CanFrame &frame,uint64_t budget) override {
        assert(budget > 0); if (sendResult!=LinkStatus::Ok)return sendResult;
        outgoing.push_back(frame); if(duringSend)duringSend(); return LinkStatus::Ok;
    }
    LinkStatus receive(CanFrame &frame,uint64_t budget) override {
        assert(budget>0); if(incoming.empty())return LinkStatus::Timeout;
        frame=incoming.front();incoming.pop_front();return LinkStatus::Ok;
    }
    LinkStatus waitUs(uint64_t,uint64_t) override { return LinkStatus::Unsupported; }
};
Bytes packet(uint8_t command,const Bytes &payload) {
    Bytes frame{command,static_cast<uint8_t>(payload.size())}; frame.insert(frame.end(),payload.begin(),payload.end());
    unsigned sum=0;for(auto b:frame)sum+=b;frame.push_back(static_cast<uint8_t>(0xff-(sum&255)));return frame;
}
QByteArray bytes(const Bytes &data) { return QByteArray(reinterpret_cast<const char*>(data.data()),static_cast<int>(data.size())); }
QByteArray addressed(uint8_t service,uint8_t parameter) {
    QByteArray frame=QByteArray::fromHex("000007e0");frame.append(char(service));frame.append(char(parameter));return frame;
}
int main(int argc,char **argv) {
    QApplication app(argc,argv);
    unsigned count=0;
    auto test=[&](const char *name,void(*fn)()){fn();++count;std::cout<<name<<" PASS\n";};
    test("Qt wire handles partial writes without packet retry", [] {
        MemoryDevice device;device.chunk=2;QtSerialWire wire(device);
        assert(wire.write(50,{1,2,3,4,5}));
        assert(device.outgoing==QByteArray::fromHex("0102030405") && device.writes>=3);
    });
    test("Qt wire read uses the injected device", [] {
        MemoryDevice device;device.incoming=QByteArray::fromHex("010203");QtSerialWire wire(device);
        Bytes reply;assert(wire.read(50,reply) && reply==Bytes({1,2,3}));
    });
    test("Qt wire rejects bad timeout and closed memory device", [] {
        MemoryDevice device;QtSerialWire wire(device);Bytes reply;
        assert(!wire.write(0,{1}) && device.writes==0);
        device.close();assert(!wire.write(50,{1}) && !wire.read(50,reply) && device.writes==0);
    });
    test("Qt queue failure is not silently retried", [] {
        MemoryDevice device;device.zeroWrite=true;device.waitWriteOk=false;QtSerialWire wire(device);
        assert(!wire.write(50,{1,2}) && device.writes==1 && device.writeWaits==1);
    });
    test("Qt flush failure propagates", [] {
        MemoryDevice device;device.queued=3;device.waitWriteOk=false;QtSerialWire wire(device);
        assert(!wire.write(50,{1,2}) && device.writeWaits==1);
    });
    test("Native codec and adapter run through real Qt plumbing with memory IO", [] {
        MemoryDevice device;device.chunk=2;
        device.incoming=bytes(packet(0x41,{2,0}));
        QtSerialWire wire(device);NativeAdapter adapter(wire);
        assert(adapter.control(0x31,{2,0},50));
        assert(device.outgoing==bytes(packet(0x31,{2,0})));
    });
    test("Qt wire rejects same-thread reentry", [] {
        MemoryDevice device;QtSerialWire wire(device);
        device.duringWrite=[&]{Bytes reply;assert(!wire.write(50,{2}) && !wire.read(50,reply));};
        assert(wire.write(50,{1}) && device.writes==1);
    });
    test("Native selection is explicit and operation dispatch fails closed", [] {
        const auto choices=nativeChoices({QStringLiteral("COM4 - memory fixture")});
        assert(choices.size()==2 && choices[0]==QStringLiteral("COM4 - memory fixture"));
        assert(nativeSelected({choices[1]}) && !nativeSelected({choices[0]}));
        for (const auto &operation : {"read","write","erase","test_write","unexpected"})
            assert(!nativeEcuOperationAllowed({choices[1]},QString::fromLatin1(operation)));
        assert(nativeEcuOperationAllowed({choices[0]},QStringLiteral("write")));
    });
    test("Guarded Qt session sends only read-only addressed identity queries", [] {
        MemoryDevice device;RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        link.incoming.push_back({0x7e8,{0x10,11,0x49,4,1,'L','F','7'}});
        link.incoming.push_back({0x7e8,{0x21,'9','1','0','3','P',0,0}});
        assert(session.writeFrame(addressed(9,4),50));
        assert(!session.writeFrame(addressed(9,6),50) && link.outgoing.size()==1);
        QByteArray reply;
        assert(session.readFrame(50,reply));
        assert(reply==QByteArray::fromHex("000007e8490401")+QByteArray("LF79103P"));
        assert(link.outgoing.size()==2 && link.outgoing[1].data[0]==0x30 && !session.flashCapable());
    });
    test("Every non-read service is refused before raw CAN IO", [] {
        MemoryDevice device;RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        for(unsigned service=0;service<256;++service)
            if(service!=9)assert(!session.writeFrame(addressed(service,4),50));
        for(unsigned parameter=0;parameter<256;++parameter)
            if(parameter!=4 && parameter!=6)assert(!session.writeFrame(addressed(9,parameter),50));
        auto wrong=addressed(9,4);wrong[3]=char(0xdf);
        assert(!session.writeFrame(wrong,50) && link.outgoing.empty());
    });
    test("Read failure preserves caller output", [] {
        MemoryDevice device;RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        assert(session.writeFrame(addressed(9,6),50));QByteArray reply("unchanged");
        assert(!session.readFrame(50,reply) && reply=="unchanged" && session.error().contains("timeout"));
    });
    test("Closed Qt session never invokes raw link", [] {
        MemoryDevice device;device.close();RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        assert(!session.writeFrame(addressed(9,4),50) && link.outgoing.empty());
    });
    test("Guarded session rejects backend callback reentry", [] {
        MemoryDevice device;RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        link.duringSend=[&]{QByteArray reply;assert(!session.writeFrame(addressed(9,6),50));assert(!session.readFrame(50,reply));};
        assert(session.writeFrame(addressed(9,4),50) && link.outgoing.size()==1);
    });
    test("Failed close retains ownership and denies IO", [] {
        MemoryDevice device;RawMock link;GuardedQtTransport session(device,link,0x7e0,0x7e8);
        device.closeFails=true;assert(!session.close() && session.isOpen());
        assert(!session.writeFrame(addressed(9,4),50) && link.outgoing.empty());
        device.closeFails=false;assert(session.close() && !session.isOpen());
    });
    test("Qt late write cannot receive a fresh wait budget", [] {
        MemoryDevice device;ClockedQtWire wire(device);
        device.zeroWrite=true;device.waitWriteOk=false;
        device.duringWrite=[&]{wire.clock+=60;};
        assert(!wire.write(5,{1}) && device.writeWaits==0);
    });
    test("Qt late availability check cannot wait after deadline", [] {
        MemoryDevice device;ClockedQtWire wire(device);
        device.waitReadOk=false;device.duringAvailable=[&]{wire.clock+=60;};
        Bytes reply;assert(!wire.read(5,reply) && device.readWaits==0);
    });
    test("Current toolbar native selection overrides stale legacy cache", [] {
        const QString legacy=QStringLiteral("COM4 - memory fixture");
        const QString native=nativePrefix()+legacy;
        const QStringList available{legacy,native},cached{legacy};
        QComboBox toolbar;toolbar.addItems(available);toolbar.setCurrentIndex(1);
        const auto snapshot=serialSelectionSnapshot(available,toolbar.currentIndex(),toolbar.currentText());
        assert(snapshot==QStringList({native}) && snapshot!=cached);
        assert(!nativeEcuOperationAllowed(snapshot,QStringLiteral("read")));
    });
    test("Current legacy selection overrides stale native cache and is frozen", [] {
        const QString legacy=QStringLiteral("COM4 - memory fixture");
        const QString native=nativePrefix()+legacy;
        const QStringList available{legacy,native},cached{native};
        QComboBox toolbar;toolbar.addItems(available);toolbar.setCurrentIndex(0);
        const auto snapshot=serialSelectionSnapshot(available,toolbar.currentIndex(),toolbar.currentText());
        assert(snapshot==QStringList({legacy}) && snapshot!=cached);
        assert(nativeEcuOperationAllowed(snapshot,QStringLiteral("write")));
        toolbar.setCurrentIndex(1);
        assert(snapshot==QStringList({legacy}));
        assert(serialSelectionSnapshot(available,-1,legacy).isEmpty());
        assert(serialSelectionSnapshot(available,2,legacy).isEmpty());
        assert(serialSelectionSnapshot(available,0,native).isEmpty());
    });
    test("Actual Direct checked open refuses native before memory serial open", [] {
        auto *memory=new MemorySerialPort;
        SerialPortActionsDirect direct(nullptr,memory);
        direct.serial_port_list={nativePrefix()+QStringLiteral("COM4 - memory fixture")};
        QString error;
        assert(!direct.open_serial_port_checked(error) && !error.isEmpty());
        assert(memory->openCalls==0 && !direct.is_serial_port_open());
    });
    test("Actual Direct legacy open has no native fallback", [] {
        auto *memory=new MemorySerialPort;
        SerialPortActionsDirect direct(nullptr,memory);
        direct.serial_port_list={nativePrefix()+QStringLiteral("COM4 - memory fixture")};
        assert(direct.open_serial_port().isEmpty() && memory->openCalls==0);
    });
    test("Actual Direct rejects every write path with native selection", [] {
        auto *memory=new MemorySerialPort;memory->open(QIODevice::ReadWrite);
        SerialPortActionsDirect direct(nullptr,memory);
        direct.serial_port_list={nativePrefix()+QStringLiteral("COM4 - memory fixture")};
        direct.is_iso15765_connection=true;
        const auto erase=addressed(0x31,1);
        assert(!direct.write_serial_frame_checked(erase));
        direct.write_serial_data(erase);direct.write_serial_data_echo_check(erase);
        assert(direct.last_write_status==STATUS_ERROR && memory->captured.isEmpty());
        assert(direct.fast_init({})==STATUS_ERROR && direct.five_baud_init({}).isEmpty());
        assert(direct.set_lec_lines(0,0)==STATUS_ERROR && direct.pulse_lec_1_line(1)==STATUS_ERROR);
        assert(direct.pulse_lec_2_line(1)==STATUS_ERROR && direct.change_port_speed("500000")==STATUS_ERROR);
        assert(direct.send_periodic_j2534_data(erase,10)==STATUS_ERROR);
        assert(memory->captured.isEmpty());
    });
    test("Actual Direct routes checked and legacy readonly frames through mock raw CAN", [] {
        MemoryDevice device;RawMock link;
        auto *memory=new MemorySerialPort;
        SerialPortActionsDirect direct(nullptr,memory);
        direct.serial_port_list={nativePrefix()+QStringLiteral("COM4 - memory fixture")};
        direct.is_iso15765_connection=true;
        direct.iso15765_source_address=0x7e0;direct.iso15765_destination_address=0x7e8;
        std::unique_ptr<GuardedQtTransport> transport(new GuardedQtTransport(device,link,0x7e0,0x7e8));
        assert(direct.installNativeForTest(std::move(transport)));
        link.incoming.push_back({0x7e8,{7,0x49,6,1,0xad,0x49,0x18,0xcf}});
        assert(direct.write_serial_frame_checked(addressed(9,6)));
        QByteArray reply;assert(direct.read_serial_frame_checked(50,reply));
        assert(reply==QByteArray::fromHex("000007e8490601ad4918cf") && link.outgoing.size()==1);
        direct.write_serial_data_echo_check(addressed(0x34,0));
        assert(direct.last_write_status==STATUS_ERROR && link.outgoing.size()==1 && memory->openCalls==0);
        link.incoming.push_back({0x7e8,{7,0x49,6,1,0xad,0x49,0x18,0xcf}});
        direct.write_serial_data(addressed(9,6));
        assert(direct.last_write_status==STATUS_SUCCESS && direct.read_serial_data(50)==reply);
        assert(direct.release_serial_port_checked() && !device.isOpen() && !direct.is_serial_port_open());
    });
    std::cout<<count<<"/"<<count<<" real-Qt mocked native scenarios PASS\n";
}
