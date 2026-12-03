#!/usr/bin/env python3
"""Offline native-adapter tests. No serial library or device access is linked."""
from pathlib import Path
import subprocess
import tempfile
import resource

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

failures = []
for test in sorted((root.parents[1] / "tests").glob("test_*.py")):
    result = subprocess.run(["python3", str(test)], cwd=root.parents[1])
    print(f"FILE {'PASS' if result.returncode == 0 else 'FAIL'} {test.name}", flush=True)
    if result.returncode:
        failures.append(test.name)
if failures:
    raise SystemExit("Existing offline failures: " + ", ".join(failures))
