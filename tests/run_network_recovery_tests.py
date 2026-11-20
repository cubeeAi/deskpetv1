"""Compile and run the production network recovery policy without ESP hardware."""
import argparse
from pathlib import Path
import shutil
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--sanitize", action="store_true")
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
    if args.sanitize:
        command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    subprocess.run(command, check=True)
    subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    main()
