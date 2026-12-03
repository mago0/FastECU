# Native OBDX Pro VX adapter boundary

## Status: offline core only, NOT a flash transport

This component integrates the public DVI codec from
[obd_session_rs](https://github.com/greyhorsesoftware/obd_session_rs/tree/ea5ef56c9e8ea623478d54d670688cb3249251c9)
at the exact revision locked in `rust/Cargo.lock`. It builds a native Rust static library, calls it through
a C ABI from C++, and tests a byte-stream adapter against injected mocks. No vendor J2534 driver is used.

**It is not connected to FastECU's live serial backend or GUI and cannot flash.** No device-opening
implementation is included. `flashCapable()` is always false. Outgoing CAN payloads longer than seven
bytes, including flash-page and RequestDownload messages, are refused before any injected wire write.
This is a deliberate incomplete implementation boundary, not a claim that native flashing is supported.

The owner authorizes fast-forward-only pushes to `mago0/FastECU`, branch `transport/obdx-dvi`.
No force-push, upstream PR or contacting upstream contributors is authorized.
The WRX repository remains the source of image verification, immutable stock SHA-256, FA20Sum16 and markers,
code-region diff, canonical unmarry/read/verify/write sequence, no-brick and stock round-trip gates.
Nothing here changes those gates or authorizes a device connection, ECU read, erase or write.

## What is implemented

- Rust/C ABI over the **real pinned library**, not a copied/reimplemented DVI codec.
- DVI command generation and single-frame 11-bit CAN encoding.
- Strict, bounded envelope validation before the library parser: malformed headers, overlong frames,
  checksum errors and truncated frames fail rather than silently resynchronizing onto a later reply.
- C++ incremental receive assembly for fragmented and coalesced serial byte streams, with bounded
  buffers and a single operation deadline spanning write and receive; decoded output is unchanged when receive fails.
- Timestamp-disabled decode only. Timestamp-enabling controls are refused before writing. No initialization
  handshake is implemented: a future backend must establish timestamp-disabled mode, not assume adapter defaults.
- Explicit injected `Wire` interface. Construction does not send anything or take interface ownership.
  `write` must return true only after the entire supplied byte buffer is accepted; both `write` and `read`
  must honor the supplied remaining timeout budget. A late successful write is still rejected. The clock
  is monotonic and injectable in tests. An empty read means timeout/disconnect, not a request to spin.
- Control reply command/subcommand matching, explicit adapter errors, separate adapter transmit ACKs
  and CAN receive frames, sticky errors, no silent retry and no fallback.
- Noncopyable adapter and reentrancy rejection. The caller must use one adapter per wire on one thread;
  this is not a multithreaded acquisition/ownership implementation.
- No session-manager construction, automatic ECU identity probes, subscription scheduler, reconnect
  engine, background polling, periodic slot setup or host serial access.

The mocked control ACK schema and CAN transmit ACK value are tested contracts, not verified observations
from an actual VX. Adapter acceptance is not ECU acknowledgement, bus-delivery proof or flash completion.

## Model-independent classical CAN ISO-TP

`isotp_transport.h/.cpp` implements host segmentation/reassembly against an injected `CanLink`,
not against any OBDX model or native DVI command. Its offline tests cover flash-sized requests and complete
responses without opening a device. This does **not** remove the native DVI seven-byte guard.

- Scope: normal-addressing classical CAN, explicitly supplied distinct 11-bit TX/RX IDs, PDUs of 1-4095 bytes,
  zero-padded eight-byte outgoing frames. CAN FD and extended first-frame length formats are unsupported;
  4095 is this implementation's bound, not a statement that ISO-TP has no larger format.
- Single/first/consecutive frames; sequence wrap; Continue/Wait/Overflow flow status; block size zero or nonzero.
  At most eight Wait frames per flow-control phase is a local safety policy.
- STmin 0-127 ms and 100-900 microseconds; reserved encodings fail closed. One deadline spans segmentation,
  flow-control reception, separation waits and response assembly. The injected clock makes tests deterministic.
- `send`, `receive` and `exchange` are separate operations. Completed diagnostic payloads, including negative
  response/pending messages, are returned unchanged; the existing ECU protocol layer owns service semantics.
- Link timeout, disconnect, I/O failure and unsupported transport map to matching `IsoTpStatus` values.
  Malformed/sequence errors, FC overflow and Wait-limit exhaustion remain distinct protocol failures.
  Failed started operations poison the context; there is no automatic retry, reset, reconnect or fallback.
  Caller output remains unchanged on receive/exchange failure. Reentrant calls return Busy without I/O.
- The raw link must deliver unmodified CAN data including PCI and own frame transmission/receive ordering.
  `send(Ok)` must mean **completed bus transmission**, not just adapter queue admission; otherwise host-side
  separation timing cannot be guaranteed. Calls must honor their remaining microsecond budget.
  Neither an adapter serial ACK nor the existing DVI payload encoder establishes this raw-CAN contract.

No `CanLink` implementation for VX is included. Connecting this layer to DVI still requires proof of formatting,
bus-completion acknowledgement, flow control and transmit semantics. No hardware or production flash capability
is established by a mocked multi-frame exchange.

Protocol reference: [Linux kernel ISO 15765-2 documentation](https://docs.kernel.org/networking/iso15765-2.html)
for flow-control structure and STmin encoding. Linux-specific socket options are not used by this component.

## Build and test, without hardware

From this directory:

```sh
devbox run test
```

The checked-in devbox lock provides Rust, Cargo, GCC and Python through nix. Cargo uses the exact git
revision and registry dependencies in its lockfile (`--locked`). The runner builds the production Rust
static library, links the production C++ adapter into the mocked executable, and enables the C++ undefined
behavior sanitizer. It does not link a serial device implementation or start FastECU.

The same runner also runs every existing FastECU `tests/test_*.py` offline regression with these dependencies,
reports each result and fails if any script fails.

These are Linux-host offline tests. The full Qt application, Windows cross-linking and release packaging
are not built or qualified by this target. They remain required before any production integration claim.

## Remaining implementation and qualification blockers

1. Establish the VX-applicable native DVI CAN transmit contract, including automatic PCI formatting,
   outgoing ISO-TP segmentation, flow control, message-size limits and ACK semantics. The public VT
   VPW manual and a DVI `TX_LARGE` serial envelope are not proof of this behavior on VX.
2. Bind the tested model-independent ISO-TP layer to a backend that actually satisfies its raw-CAN and
   bus-completion contract. Do not simply remove the seven-byte DVI guard or treat a CAN frame, adapter ACK
   and ISO-TP message as interchangeable. The library's diagnostic polling engine is not a substitute.
3. Add the Qt serial adapter, explicit VX selection, exclusive interface acquisition/release and
   production FastECU facade wiring. Keep unsupported modes and unqualified flash operation refused.
   Do not fall back to legacy raw serial or a vendor driver on failure.
4. Complete full application build/link tests and platform-specific packaging. This C ABI is internal;
   any consumer must use `codec_ffi.h` from the matching static-library build.
5. Independently qualify on a matching spare bench ECU with proven recovery, under the WRX bench plan.
   All hardware actions remain owner-only and separately authorized. No fault-injection or power-cut
   test on the daily-driver ECU is authorized.

## Licensing

FastECU's root `LICENSE` is unchanged (GPL-3.0). The new adapter/bridge code is GPL-3.0-only.
The pinned dependency declares `MIT OR Apache-2.0`; its unmodified notices are retained under
`licenses/obd_session_rs/`. Preserve those notices and the root GPL license in source and binary
distributions. The dependency remains available under its own terms; its license does not license
vendor drivers or device firmware. This target does not install or depend on a vendor J2534 driver.
