// SPDX-License-Identifier: GPL-3.0-only
#include "native_adapter.h"
#include <algorithm>
#include <cstddef>

namespace {
using namespace fastecu::obdx;
using Write = int32_t (*)(void *, uint32_t, const uint8_t *, size_t);
using Read = int32_t (*)(void *, uint32_t, uint8_t *, size_t);
class CallbackWire final : public Wire {
    void *ctx_; Write put_; Read get_;
public:
    CallbackWire(void *ctx, Write put, Read get) : ctx_(ctx), put_(put), get_(get) {}
    bool write(unsigned ms, const Bytes &bytes) override {
        return put_(ctx_, ms, bytes.data(), bytes.size()) == 0;
    }
    bool read(unsigned ms, Bytes &bytes) override {
        bytes.resize(8200); // native adapter's max coalesced RX buffer
        const auto n = get_(ctx_, ms, bytes.data(), bytes.size());
        if (n <= 0 || static_cast<size_t>(n) > bytes.size()) return false;
        bytes.resize(static_cast<size_t>(n));
        return true;
    }
};
}
// Synchronous borrowed context. Only the fixed image operation crosses this boundary.
extern "C" int32_t obdx_read_ble_pages(void *ctx, Write put, Read get, uint32_t ms,
                                       uint8_t *out, size_t size) noexcept {
    if (!ctx || !put || !get || !out || size != 0x200000 || !ms || ms > 60000) return -1;
    try {
        CallbackWire wire(ctx, put, get);
        fastecu::obdx::NativeAdapter adapter(wire);
        fastecu::obdx::Bytes image;
        if (!adapter.readLf79103pImage(ms, image) || image.size() != size) return -1;
        std::copy(image.begin(), image.end(), out);
        return 0;
    } catch (...) { return -1; }
}
