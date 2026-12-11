"""编译实际文字渲染器，以原始位图验证全部连续位资源和绘制帧，不访问设备。"""
from pathlib import Path
import argparse
import subprocess

def main():
    """主机仅替换 OLED 输出，使用与固件相同的资源符号及正式渲染源码。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    out = root / "build/cjk-font-tests"
    out.mkdir(parents=True, exist_ok=True)
    source = ['.section .rodata']
    for name in ["3000_303f", "3400_9fff", "ff00_ffef"]:
        symbol = f"_binary_cjk_{name}_12_packed_bin_start"
        path = root / f"main/assets/cjk_{name}_12_packed.bin"
        source += [f".global {symbol}", f"{symbol}:", f'.incbin "{path}"']
    source += ['.section .note.GNU-stack,"",@progbits']
    assembly = out / "fonts.S"
    assembly.write_text("\n".join(source) + "\n")
    executable = out / "cjk_font_test"
    command = ["g++", "-std=c++17", "-Os", "-g", "-Wall", "-Wextra", "-Werror",
               "-I", str(root / "tests/unit/font_stubs"), "-I", str(root / "main"),
               str(root / "tests/unit/cjk_font_test.cpp"), str(root / "main/display/text_render.cpp"),
               str(assembly), "-o", str(executable)]
    if args.sanitize:
        command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    subprocess.run(command, check=True)
    subprocess.run([str(executable), str(root / "main/assets")], check=True)

if __name__ == "__main__":
    main()
