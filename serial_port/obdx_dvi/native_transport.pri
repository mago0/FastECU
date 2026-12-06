# Native core for Linux/macOS; Windows retains its existing transport.
OBDX_DIR = $$PWD
DEFINES += FASTECU_OBDX_DVI
SOURCES += $$OBDX_DIR/native_adapter.cpp \
           $$OBDX_DIR/isotp_transport.cpp \
           $$OBDX_DIR/qt_serial_transport.cpp
HEADERS += $$OBDX_DIR/native_adapter.h \
           $$OBDX_DIR/codec_ffi.h \
           $$OBDX_DIR/isotp_transport.h \
           $$OBDX_DIR/qt_serial_transport.h
OBDX_RUST_LIB = $$OBDX_DIR/rust/target/release/libfastecu_obdx_codec.a
obdx_rust.target = $$OBDX_RUST_LIB
obdx_rust.depends = $$files($$OBDX_DIR/rust/src/*.rs) $$OBDX_DIR/rust/Cargo.toml $$OBDX_DIR/rust/Cargo.lock
obdx_rust.commands = cargo build --manifest-path $$shell_quote($$OBDX_DIR/rust/Cargo.toml) --locked --release
QMAKE_EXTRA_TARGETS += obdx_rust
PRE_TARGETDEPS += $$OBDX_RUST_LIB
LIBS += $$OBDX_RUST_LIB
macx:SOURCES += $$OBDX_DIR/ble_page_bridge.cpp
linux:LIBS += -ldl -lpthread -lm
macx:LIBS += -framework AppKit -framework CoreBluetooth -framework Foundation -lobjc -liconv
