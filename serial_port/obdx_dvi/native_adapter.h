// SPDX-License-Identifier: GPL-3.0-only
#ifndef FASTECU_OBDX_NATIVE_ADAPTER_H
#define FASTECU_OBDX_NATIVE_ADAPTER_H
#include <cstdint>
#include <chrono>
#include <string>
#include <vector>

namespace fastecu { namespace obdx {
using Bytes = std::vector<uint8_t>;
struct Frame {
    enum Kind { Can, Reply, Error } kind = Error;
    uint32_t id = 0;
    uint8_t command = 0, error = 0;
    Bytes data;
};
// The owner supplies I/O. This component neither opens a device nor starts a session.
struct Wire {
    virtual ~Wire() {}
    virtual bool write(unsigned timeoutMs, const Bytes &) = 0; // bounded whole-buffer write
    virtual bool read(unsigned timeoutMs, Bytes &) = 0;
    virtual uint64_t monotonicMs() const {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
};
struct Codec {
    static Bytes command(uint8_t, const Bytes &);
    static Bytes can(uint32_t, const Bytes &);
};
struct CanFormatting { bool rxReassembly, txFormatting; };
class NativeAdapter {
public:
    explicit NativeAdapter(Wire &wire) : wire_(wire) {}
    NativeAdapter(const NativeAdapter &) = delete;
    NativeAdapter &operator=(const NativeAdapter &) = delete;
    bool receive(unsigned timeoutMs, Frame &);
    bool readCanFormatting(unsigned timeoutMs, CanFormatting &); // adapter settings only; no CAN TX
    // No acquisition, session setup or file I/O. Swap the image only after all pages pass.
    bool readLf79103pImage(unsigned pageTimeoutMs, Bytes &image);
    bool control(uint8_t command, const Bytes &data, unsigned timeoutMs);
    bool sendCan(uint32_t id, const Bytes &payload, unsigned timeoutMs);
    bool flashCapable() const { return false; }
    const std::string &error() const { return error_; }
private:
    Wire &wire_;
    bool active_ = false;
    bool beginDeadline(unsigned timeoutMs, uint64_t &deadline);
    bool writeUntil(uint64_t deadline, const Bytes &);
    bool readUntil(uint64_t deadline, Frame &);
    bool readSettingUntil(uint8_t command, uint8_t sub, uint64_t deadline, uint8_t &value);
    bool readRomPage(uint32_t address, uint64_t deadline, Bytes &image);
    Bytes buffer_;
    std::string error_;
    bool fail(const char *message) { error_ = message; return false; }
};
}}
#endif
