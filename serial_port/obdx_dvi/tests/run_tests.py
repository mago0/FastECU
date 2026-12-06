#!/usr/bin/env python3
"""Offline native-adapter tests. Qt serial I/O uses only memory-device mocks."""
from pathlib import Path
import subprocess
import tempfile
import resource
import os
import shlex
import sys

macos = sys.platform == "darwin"
cxx = "clang++" if macos else "g++"
compiler_flags = ["-Wno-unused-command-line-argument"] if macos else []
native_libs = (["-framework", "AppKit", "-framework", "CoreBluetooth", "-framework", "Foundation",
                "-lobjc", "-liconv"] if macos else ["-ldl", "-lpthread", "-lm"])

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

root = Path(__file__).resolve().parents[1]
subprocess.run(["cargo", "test", "--manifest-path", str(root / "rust/Cargo.toml"), "--locked"], check=True)
subprocess.run(["cargo", "build", "--manifest-path", str(root / "rust/Cargo.toml"), "--locked"], check=True)
with tempfile.TemporaryDirectory() as directory:
    executable = Path(directory) / "obdx_native_tests"
    subprocess.run([
        cxx, *compiler_flags, "-std=c++11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fno-sanitize-recover=all",
        "-I", str(root), str(root / "native_adapter.cpp"), str(root / "tests/native_adapter_test.cpp"),
        *([str(root / "ble_page_bridge.cpp")] if macos else []),
        str(root / "rust/target/debug/libfastecu_obdx_codec.a"),
        *native_libs, "-o", str(executable)
    ], check=True)
    subprocess.run([str(executable)], check=True)
    if macos:
        # Link both sides of the Rust -> C++ page operation. The test supplies a memory GATT peer.
        objects = []
        for source in ["native_adapter.cpp", "ble_page_bridge.cpp"]:
            obj = Path(directory) / (source + ".o")
            subprocess.run([cxx, *compiler_flags, "-std=c++11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(root), "-c", str(root / source), "-o", str(obj)], check=True)
            objects.extend(["-C", "link-arg=" + str(obj)])
        target = root / "rust/target/debug"
        exe = Path(directory) / "ble_page_integration"
        subprocess.run(["rustc", "--edition=2021", "--test", str(root / "tests/ble_page_integration.rs"),
                        "--extern", "fastecu_obdx_codec=" + str(target / "libfastecu_obdx_codec.rlib"),
                        "-L", "dependency=" + str(target / "deps"), *objects, "-l", "c++", "-o", str(exe)], check=True)
        subprocess.run([str(exe)], timeout=30, check=True)
    isotp = Path(directory) / "isotp_tests"
    subprocess.run([
        cxx, *compiler_flags, "-std=c++11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(root),
        str(root / "isotp_transport.cpp"), str(root / "tests/isotp_test.cpp"), "-o", str(isotp)
    ], check=True)
    subprocess.run([str(isotp)], check=True)
    qtbuild = Path(directory).resolve() / "qt-build"
    qtbuild.mkdir()
    modules = ["Qt6Core", "Qt6Gui", "Qt6Widgets", "Qt6SerialPort"]
    if macos:
        # Nix ships macOS Qt as frameworks, without the Linux pkg-config files.
        profile = Path(os.environ["DEVBOX_PACKAGES_DIR"])
        qtincludes, qtflags, rpaths = [], [], []
        for module in modules:
            framework = (profile / "lib" / (module.replace("Qt6", "Qt", 1) + ".framework")).resolve(strict=True)
            qtincludes += ["-isystem", str(framework / "Headers"), "-iframework", str(framework.parent)]
            qtflags += ["-F" + str(framework.parent), "-framework", framework.stem]
            rpaths += ["-Wl,-rpath," + str(framework.parent)]
        libexec = profile / "libexec"
    else:
        qtflags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", *modules], text=True))
        rpaths = ["-Wl,-rpath," + subprocess.check_output(["pkg-config", "--variable=libdir", module], text=True).strip()
                  for module in modules]
        qtincludes = shlex.split(subprocess.check_output(["pkg-config", "--cflags", *modules], text=True))
        libexec = Path(subprocess.check_output(["pkg-config", "--variable=libexecdir", "Qt6Core"], text=True).strip())
    qtexe = qtbuild / "qt_native_tests"
    defines = ["-DFASTECU_OBDX_DVI", "-DFASTECU_OBDX_TESTING"]
    mocincludes = [{"-isystem": "-I", "-iframework": "-F"}.get(flag, flag) for flag in qtincludes]
    legacy = [root.parent / "serial_port_actions_direct.cpp", root.parent / "J2534_linux.cpp"]
    mocfiles = []
    for header in [root.parent / "serial_port_actions_direct.h", root.parent / "J2534_linux.h"]:
        moc = qtbuild / ("moc_" + header.stem + ".cpp")
        subprocess.run([str(libexec / "moc"), *defines, *mocincludes, str(header), "-o", str(moc)], check=True)
        mocfiles.append(moc)
    sources = [root / "native_adapter.cpp", root / "isotp_transport.cpp",
               root / "qt_serial_transport.cpp", root / "tests/qt_native_test.cpp", *legacy, *mocfiles]
    if macos:
        sources.append(root / "ble_page_bridge.cpp")
    objects = []
    for index, source in enumerate(sources):
        obj = qtbuild / (str(index) + ".o")
        flags = [] if source in legacy or source in mocfiles else ["-Werror"]
        subprocess.run([cxx, *compiler_flags, "-std=c++17", "-fPIC", "-Wall", "-Wextra", *flags,
                        "-fsanitize=undefined", "-fno-sanitize-recover=all", *defines,
                        "-I", str(root), *qtincludes, "-c", str(source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    subprocess.run([cxx, "-fsanitize=undefined", "-fno-sanitize-recover=all", *objects,
                    str(root / "rust/target/debug/libfastecu_obdx_codec.a"),
                    *qtflags, *rpaths, *native_libs, "-o", str(qtexe)], check=True)
    plugins = subprocess.check_output(["qmake", "-query", "QT_INSTALL_PLUGINS"], text=True).strip()
    runtime = qtbuild / "runtime"
    runtime.mkdir(mode=0o700)
    fontconfig = qtbuild / "fonts.conf"
    fontconfig.write_text("<?xml version='1.0'?><fontconfig></fontconfig>\n")
    env = {**os.environ, "QT_QPA_PLATFORM": "offscreen", "QT_QPA_PLATFORM_PLUGIN_PATH": str(Path(plugins) / "platforms"),
           "FONTCONFIG_FILE": str(fontconfig), "XDG_RUNTIME_DIR": str(runtime)}
    subprocess.run([str(qtexe)], env=env, check=True)
    # Compile the shipping facade without the memory-device injection API.
    subprocess.run([cxx, *compiler_flags, "-std=c++17", "-fPIC", "-DFASTECU_OBDX_DVI", *qtincludes,
                    "-I", str(root), "-c", str(root.parent / "serial_port_actions_direct.cpp"),
                    "-o", str(qtbuild / "production_direct.o")], check=True)
    production_api = qtbuild / "production_api.cpp"
    production_api.write_text('#include "serial_port_actions_direct.h"\n#include <type_traits>\n'
                              'static_assert(!std::is_constructible<SerialPortActionsDirect, QObject *, QSerialPort *>::value, "test injection must not ship");\n')
    subprocess.run([cxx, *compiler_flags, "-std=c++17", "-fPIC", "-DFASTECU_OBDX_DVI", *qtincludes,
                    "-I", str(root.parent), "-fsyntax-only", str(production_api)], check=True)
    window = (root.parents[1] / "mainwindow.cpp").read_text()
    operation = window[window.index("int MainWindow::start_ecu_operations(QString cmd_type)"):]
    assert operation.index("nativeEcuOperationAllowed") < operation.index("ecu_operation_cmd_type = cmd_type")
    entry = operation[:operation.index("ecu_operation_cmd_type = cmd_type")]
    assert "get_serial_port_list()" not in entry, "entry guard must not trust stale cached selection"
    assert "serialSelectionSnapshot" in entry
    assert "serial->set_serial_port_list(operationSelection)" in operation
    assert "linux|macx:include(serial_port/obdx_dvi/native_transport.pri)" in (root.parents[1] / "FastECU.pro").read_text()
    print("Production Qt facade and early operation guard PASS", flush=True)

failures = []
for test in sorted((root.parents[1] / "tests").glob("test_*.py")):
    result = subprocess.run(["python3", str(test)], cwd=root.parents[1])
    print(f"FILE {'PASS' if result.returncode == 0 else 'FAIL'} {test.name}", flush=True)
    if result.returncode:
        failures.append(test.name)
if failures:
    raise SystemExit("Existing offline failures: " + ", ".join(failures))
