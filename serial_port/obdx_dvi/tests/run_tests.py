#!/usr/bin/env python3
"""Offline native-adapter tests. No serial library or device access is linked."""
from pathlib import Path
import subprocess
import tempfile
import resource
import os
import shlex

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

root = Path(__file__).resolve().parents[1]
subprocess.run(["cargo", "test", "--manifest-path", str(root / "rust/Cargo.toml"), "--locked"], check=True)
subprocess.run(["cargo", "build", "--manifest-path", str(root / "rust/Cargo.toml"), "--locked"], check=True)
with tempfile.TemporaryDirectory() as directory:
    executable = Path(directory) / "obdx_native_tests"
    subprocess.run([
        "g++", "-std=c++11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fno-sanitize-recover=all",
        "-I", str(root), str(root / "native_adapter.cpp"), str(root / "tests/native_adapter_test.cpp"),
        str(root / "rust/target/debug/libfastecu_obdx_codec.a"),
        "-ldl", "-lpthread", "-lm", "-o", str(executable)
    ], check=True)
    subprocess.run([str(executable)], check=True)
    isotp = Path(directory) / "isotp_tests"
    subprocess.run([
        "g++", "-std=c++11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=undefined", "-fno-sanitize-recover=all", "-I", str(root),
        str(root / "isotp_transport.cpp"), str(root / "tests/isotp_test.cpp"), "-o", str(isotp)
    ], check=True)
    subprocess.run([str(isotp)], check=True)
    qtbuild = Path(directory) / "qt-build"
    qtbuild.mkdir()
    modules = ["Qt6Core", "Qt6Gui", "Qt6Widgets", "Qt6SerialPort"]
    qtflags = shlex.split(subprocess.check_output(["pkg-config", "--cflags", "--libs", *modules], text=True))
    rpaths = ["-Wl,-rpath," + subprocess.check_output(["pkg-config", "--variable=libdir", module], text=True).strip()
              for module in modules]
    qtexe = qtbuild / "qt_native_tests"
    defines = ["-DFASTECU_OBDX_DVI", "-DFASTECU_OBDX_TESTING"]
    qtincludes = shlex.split(subprocess.check_output(["pkg-config", "--cflags", *modules], text=True))
    libexec = Path(subprocess.check_output(["pkg-config", "--variable=libexecdir", "Qt6Core"], text=True).strip())
    legacy = [root.parent / "serial_port_actions_direct.cpp", root.parent / "J2534_linux.cpp"]
    mocfiles = []
    for header in [root.parent / "serial_port_actions_direct.h", root.parent / "J2534_linux.h"]:
        moc = qtbuild / ("moc_" + header.stem + ".cpp")
        subprocess.run([str(libexec / "moc"), *defines, *qtincludes, str(header), "-o", str(moc)], check=True)
        mocfiles.append(moc)
    sources = [root / "native_adapter.cpp", root / "isotp_transport.cpp",
               root / "qt_serial_transport.cpp", root / "tests/qt_native_test.cpp", *legacy, *mocfiles]
    objects = []
    for index, source in enumerate(sources):
        obj = qtbuild / (str(index) + ".o")
        flags = [] if source in legacy or source in mocfiles else ["-Werror"]
        subprocess.run(["g++", "-std=c++17", "-fPIC", "-Wall", "-Wextra", *flags,
                        "-fsanitize=undefined", "-fno-sanitize-recover=all", *defines,
                        "-I", str(root), *qtincludes, "-c", str(source), "-o", str(obj)], check=True)
        objects.append(str(obj))
    subprocess.run(["g++", "-fsanitize=undefined", "-fno-sanitize-recover=all", *objects,
                    str(root / "rust/target/debug/libfastecu_obdx_codec.a"),
                    *qtflags, *rpaths, "-ldl", "-lpthread", "-lm", "-o", str(qtexe)], check=True)
    plugins = subprocess.check_output(["qmake", "-query", "QT_INSTALL_PLUGINS"], text=True).strip()
    runtime = qtbuild / "runtime"
    runtime.mkdir(mode=0o700)
    fontconfig = qtbuild / "fonts.conf"
    fontconfig.write_text("<?xml version='1.0'?><fontconfig></fontconfig>\n")
    env = {**os.environ, "QT_QPA_PLATFORM": "offscreen", "QT_QPA_PLATFORM_PLUGIN_PATH": str(Path(plugins) / "platforms"),
           "FONTCONFIG_FILE": str(fontconfig), "XDG_RUNTIME_DIR": str(runtime)}
    subprocess.run([str(qtexe)], env=env, check=True)
    # Compile the shipping facade without the memory-device injection API.
    subprocess.run(["g++", "-std=c++17", "-fPIC", "-DFASTECU_OBDX_DVI", *qtincludes,
                    "-I", str(root), "-c", str(root.parent / "serial_port_actions_direct.cpp"),
                    "-o", str(qtbuild / "production_direct.o")], check=True)
    production_api = qtbuild / "production_api.cpp"
    production_api.write_text('#include "serial_port_actions_direct.h"\n#include <type_traits>\n'
                              'static_assert(!std::is_constructible<SerialPortActionsDirect, QObject *, QSerialPort *>::value, "test injection must not ship");\n')
    subprocess.run(["g++", "-std=c++17", "-fPIC", "-DFASTECU_OBDX_DVI", *qtincludes,
                    "-I", str(root.parent), "-fsyntax-only", str(production_api)], check=True)
    window = (root.parents[1] / "mainwindow.cpp").read_text()
    operation = window[window.index("int MainWindow::start_ecu_operations(QString cmd_type)"):]
    assert operation.index("nativeEcuOperationAllowed") < operation.index("ecu_operation_cmd_type = cmd_type")
    entry = operation[:operation.index("ecu_operation_cmd_type = cmd_type")]
    assert "get_serial_port_list()" not in entry, "entry guard must not trust stale cached selection"
    assert "serialSelectionSnapshot" in entry
    assert "serial->set_serial_port_list(operationSelection)" in operation
    assert "linux:include(serial_port/obdx_dvi/native_transport.pri)" in (root.parents[1] / "FastECU.pro").read_text()
    print("Production Qt facade and early operation guard PASS", flush=True)

failures = []
for test in sorted((root.parents[1] / "tests").glob("test_*.py")):
    result = subprocess.run(["python3", str(test)], cwd=root.parents[1])
    print(f"FILE {'PASS' if result.returncode == 0 else 'FAIL'} {test.name}", flush=True)
    if result.returncode:
        failures.append(test.name)
if failures:
    raise SystemExit("Existing offline failures: " + ", ".join(failures))
