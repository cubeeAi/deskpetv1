"""在主机验证生产恢复策略、SDK 生命周期适配器及故障摘要，不访问设备。"""
import argparse
from pathlib import Path
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--optimize-size", action="store_true")
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error("C++ compiler was not found")
    root = Path(__file__).resolve().parent.parent
    output = root / "build/network-recovery-tests"
    output.mkdir(parents=True, exist_ok=True)
    executable = output / "network_recovery_test.exe"
    command = [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g",
               "-I", str(root / "main"),
               str(root / "tests/unit/network_recovery_test.cpp"),
               str(root / "main/services/network_recovery.cpp"),
               "-o", str(executable)]
    if args.optimize_size:
        command += ["-Os"]
    if args.sanitize:
        command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    subprocess.run(command, check=True)
    subprocess.run([str(executable)], check=True)

    # 复用生产源码，以明确的 SDK 故障注入覆盖部分失败；两个功率档位各自编译。
    for power in (0, 52):
        sdk_executable = output / f"network_sdk_test_{power}.exe"
        sdk_command = [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g",
                       f"-DCONFIG_DESKPET_WIFI_TX_POWER_QDBM={power}",
                       "-I", str(root / "tests/unit/network_sdk_stubs"),
                       "-I", str(root / "main"),
                       str(root / "tests/unit/network_sdk_test.cpp"),
                       str(root / "main/services/network_wifi_driver.cpp"),
                       str(root / "main/services/network_fault_store.cpp"),
                       "-o", str(sdk_executable)]
        if args.optimize_size:
            sdk_command += ["-Os"]
        if args.sanitize:
            sdk_command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        subprocess.run(sdk_command, check=True)
        subprocess.run([str(sdk_executable)], check=True)


if __name__ == "__main__":
    main()
