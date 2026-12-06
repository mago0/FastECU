# Native OBDX Pro VX adapter boundary

## Status: guarded Qt plumbing, NOT a qualified flash transport

This component integrates the public DVI codec from
[obd_session_rs](https://github.com/greyhorsesoftware/obd_session_rs/tree/ea5ef56c9e8ea623478d54d670688cb3249251c9)
at the exact revision locked in `rust/Cargo.lock`. It builds a native Rust static library, calls it through
a C ABI from C++, and tests a byte-stream adapter against injected mocks. No vendor J2534 driver is used.

**It cannot open a live native device or flash.** Linux and macOS transport selection includes explicit
`OBDX Pro native (unqualified): ...` entries and the checked/legacy Qt facade paths are wired. Production
native open is refused before `QSerialPort::open`, with no fallback. `flashCapable()` remains false.
Generic native DVI sends longer than seven bytes are still refused. A dedicated LF79103P page reader
can encode only the eight-byte ROM read request described below. The raw-CAN ISO-TP backend is unqualified;
this is guarded plumbing with mocked I/O, not a claim that native flashing is supported.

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

## Guarded Qt selection and serial plumbing

The Linux and macOS qmake builds include `native_transport.pri`, the Rust static library and the Qt components.
Windows retains the pre-existing transport paths; native Windows builds/packaging are not qualified.

- `QtSerialWire` adapts an exclusively owned `QIODevice` to the pinned native codec/adapter. It handles partial
  queue writes, bounded flush/read waits, late callbacks, errors and same-thread reentrancy. It does not open
  the supplied device. The clock is injected through the existing wire interface in mocked timing tests.
- `GuardedQtTransport` routes addressed ISO-TP frames through an injected raw-CAN interface. Its hard whitelist
  permits only mode 09 CID/CVN queries (`09 04` / `09 06`), checks the response service/parameter and requires
  an owned pending response. All other services, including security/session changes, routines, erase,
  RequestDownload, transfer, reset and diagnostic clears, are refused before raw-CAN I/O.
- The actual `SerialPortActionsDirect` checked and legacy open/read/write/close paths use native routing when
  that selection is active. J2534 fallback, legacy K-line/GPIO initialization, periodic sends and unsupported
  modes are refused. `MainWindow::start_ecu_operations` refuses native operation dispatch before any module
  initialization, including the existing Read module's RequestDownload probe.
- Production device open remains hard-disabled. The only positive routing test seam is compiled under
  `FASTECU_OBDX_TESTING`; it injects memory-only Qt devices and mock raw CAN and is absent from the production
  facade API. There is no runtime setting or environment override to enable native hardware/flash operation.
- Do not select a generic serial alias as a workaround for native refusal. Device identity, mode setup,
  raw-CAN semantics and bus-completion acknowledgement still need a qualified backend. No driver, polling
  engine, reconnect loop or hardware session is started by these components.

## Standalone calibration-ID check (macOS)

`rust/src/bin/vx-calid.rs` is independent of Qt and the ROM reader. Build with
`devbox run --pure -- cargo build --locked --manifest-path rust/Cargo.toml --bin vx-calid`.
Running `rust/target/debug/vx-calid` with no arguments prints usage without opening Bluetooth.
`--check-adapter` performs only adapter GETs on an already prepared DVI VX. It requires the observed
hardware and firmware revisions, high-speed CAN selected at 500 kbit/s with the controller OFF,
compatible reassembly and transmit settings, disabled periodic and automatic response slots, and an
inactive hardware filter table with standard slot 0 in its power-on configuration. A failed GET stops the
command. For this revision the ID tool does not query the unsupported receive-format selector. It
validates the actual reply's legacy envelope, length, checksum, source ID and payload instead.
The settings check alone cannot verify a multi-frame ECU response.
It does not configure the VX, switch from text mode, reset it, or fall back to another protocol.

`--read-calid-once` repeats those checks, installs and verifies one exact standard FLOW filter
(receive `0x7E8`, mask `0x7FF`, flow control to `0x7E0`), then enables the controller for at most one
physically addressed Mode 09 PID 04 request. The VX may send ISO-TP flow control for that response.
It requires the adapter acknowledgement and one correctly framed calibration-ID record from the
expected ECU. After attempting setup it requests OFF, checks OFF, restores and reads back the slot,
and checks OFF again. If cleanup cannot be verified, no ID is reported; disconnect VX power. It prints the returned ID, not an expected stock value. A timeout or malformed
reply ends the operation without a retry. This checks identification, not ROM access or stock identity.

`--read-cvn-once` follows the identical sequence for one Mode 09 PID 06 request and prints the
returned calibration verification number as eight hexadecimal digits per item. It accepts one to four
four-byte items and refuses any other parameter before the controller is enabled. Beyond its mocked
tests it was run once against a 2017 WRX ECU on 2026-12-06 and returned one verification number, with
controller OFF and the original filter verified afterwards.

## Standalone first-page qualification (macOS)

`vx-page-once` requires a prepared DVI adapter. After a power cycle, do not assume
DVI mode or HSCAN selection survived. Before a separately authorized page trial,
verify the startup mode and prepare HSCAN at 500 kbit/s with communication OFF.
Use `vx-page-once --check-adapter` as a separate, adapter-only check. It does not
request ECU data. Stop if preparation or that check fails; do not probe alternate
modes automatically. The live verb `--read-first-page-once` repeats the checks and
can request only the first 1,024 bytes once. It has no file output. A transmit ACK
alone is not a page; only a complete validated reply and verified cleanup yield a digest.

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
devbox run --pure test
```

The checked-in devbox lock provides Rust, Cargo, Python and Qt development outputs through Nix,
with GCC for Linux tests and pinned Clang for macOS tests. macOS Qt frameworks and generators are
resolved from `DEVBOX_PACKAGES_DIR`, not Homebrew or a system Qt installation.
Cargo uses the exact git revision and registry dependencies in its lockfile (`--locked`). The runner links
production C++ components to the real Rust static library, and runs the real Qt/Direct facade against only
memory devices/mock CAN, with the undefined behavior sanitizer. It separately compiles the shipping facade
without the test-only injection API and checks that operation dispatch is guarded. It never runs the FastECU
application or opens an OS device.

The same runner also runs every existing FastECU `tests/test_*.py` offline regression with these dependencies,
reports each result and fails if any script fails.

On macOS, the pinned Rust library builds its `ble` feature, and the Qt application links CoreBluetooth.
FastECU does not scan, pair or open a BLE connection. Linux does not enable
this feature. The offline routing test uses a fixture connector ID, not the Bluetooth stack.

Separate from those offline tests, an Apple Silicon Mac exchanged `ATI` over BLE with a USB-powered
VX isolated from the vehicle network. Both CoreBluetooth and a standalone probe using the pinned Rust
byte transport received `ELM327 V2.1` and a complete `>` prompt. This identifies the text command
interface, not the VX firmware revision. A separate adapter-only probe then selected the DVI host
interface and received checksum-validated replies over BLE: firmware bytes `01 00 01 00`, hardware
bytes `01 00 00 00`, RX reassembly `01`, TX auto-format `01`. Both formatting flags were read, not set.
No vehicle-network transmit was requested. These probes do not exercise the shipping FastECU read path.

`rust/src/ble_rx.rs` accepts the pinned library's notification/drop callbacks and returns one validated
DVI envelope per read. The channel is bounded; timeout, disconnect, overflow or malformed input
invalidates it. The offline fixture passes 2,048 synthetic 1 KiB pages through this channel. It does
not model wireless initialization, issue page requests, write an image, or establish the VX receive mode.

`NativeAdapter::readCanFormatting` implements only the two adapter GETs in the
[vendor DVI reference, sections 4.8.1 and 4.8.2](https://obdxpro.com/wp-content/uploads/2026/11/OBDX-Pro-DVI-Protocol-Reference.pdf#page=154).
It reports both observed flags or neither; the mocked test does not set adapter state or transmit on CAN.

`NativeAdapter::readLf79103pImage` reads fixed, aligned 1 KiB pages from the 2 MiB ROM range over an
injected wire. It checks the configured network and framing via GETs, then expects a short transmit ACK
and a reassembled page from the addressed ECU. It sends no session, unlock, programming or setup commands.
Timeout or invalid data discards the staged image; a pending response waits without resending. The test
checks every byte against a synthetic peer. This does not prove ECU access, adapter segmentation or image
identity. No production selection dispatches this operation.

On macOS, `ble_pages::read_prepared_image` binds the C++ reader to an exclusively owned, connected
peripheral whose Nordic UART notifications are already enabled. The bridge checks characteristic
properties, requests an acknowledged GATT write per packet, and enforces the remaining deadline.
A GATT acknowledgement is not a CAN acknowledgement. A timeout returns no image and does not retry
or cancel a packet already queued by the OS. The caller must retire the link after failure.
Four cross-language tests exercise the complete bridge against a memory peer, including a stalled
write, missing notification, and link loss. They do not access a device.

The Apple Silicon macOS offline run passes 11 Rust tests, 26 native-adapter, 33 ISO-TP and
22 real-Qt mocked scenarios, plus all 11 existing offline regression scripts. The adapter tests include
fragmentation of a synthetic page into Bluetooth Low Energy (BLE)-sized chunks and loss mid-page;
neither uses a radio. Linux previously passed the original 18 adapter scenarios; this update has
not been rerun on Linux.
Intel macOS has not been tested. To compile/link the complete Qt application without running or installing it:

```sh
devbox run --pure -- python3 tests/build_application.py
```

The helper builds under ignored `build/application/` and selects Qt's actual `repc` generator from the
Nix package outputs. Linux produces `FastECU`; macOS produces `FastECU.app/Contents/MacOS/FastECU`.
Both application builds have compiled and linked without being run or installed. The macOS bundle still
uses Nix-store libraries; it is not a standalone release package. A full build is not hardware qualification.
Windows cross-linking and release packaging remain unverified.

## Remaining implementation and qualification blockers

1. Establish the VX-applicable native DVI CAN transmit contract, including automatic PCI formatting,
   outgoing ISO-TP segmentation, flow control, message-size limits and ACK semantics. The public VT
   VPW manual and a DVI `TX_LARGE` serial envelope are not proof of this behavior on VX.
2. Bind the tested model-independent ISO-TP layer to a backend that actually satisfies its raw-CAN and
   bus-completion contract. Do not simply remove the seven-byte DVI guard or treat a CAN frame, adapter ACK
   and ISO-TP message as interchangeable. The library's diagnostic polling engine is not a substitute.
3. Qualify actual native device identity/setup, live acquisition/release and the real raw-CAN backend.
   Selection, Qt I/O and guarded facade routing exist, but production open stays refused. Do not add a
   bypass, start unsafe ECU initialization, or fall back to legacy raw serial/vendor drivers on failure.
4. Complete platform-specific packaging and Windows qualification. The Linux and Apple Silicon macOS Qt
   applications are built separately without being run. This C ABI is internal; consumers must use
   `codec_ffi.h` from the matching build.
5. Independently qualify on a matching spare bench ECU with proven recovery, under the WRX bench plan.
   All hardware actions remain owner-only and separately authorized. No fault-injection or power-cut
   test on the daily-driver ECU is authorized.

## Licensing

FastECU's root `LICENSE` is unchanged (GPL-3.0). The new adapter/bridge code is GPL-3.0-only.
The pinned dependency declares `MIT OR Apache-2.0`; its unmodified notices are retained under
`licenses/obd_session_rs/`. Preserve those notices and the root GPL license in source and binary
distributions. The dependency remains available under its own terms; its license does not license
vendor drivers or device firmware. This target does not install or depend on a vendor J2534 driver.
