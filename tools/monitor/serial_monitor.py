"""实时显示 DeskBuddy 串口日志，并将无颜色的 UTF-8 文本保存到本地。"""

from __future__ import annotations

import argparse
import codecs
from collections import deque
from datetime import datetime
import math
from pathlib import Path
import re
import sys
import time
from typing import TextIO


PROJECT_ROOT = Path(__file__).resolve().parents[2]
ANSI_ESCAPE = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
LOG_LEVEL = re.compile(r"^\s*([EWIDV])\s+\(")
COLORS = {"E": "31", "W": "33", "I": "32", "D": "36", "V": "90"}


def parse_args() -> argparse.Namespace:
    """解析串口、保存路径、颜色和采集时长；非法时长或波特率在打开设备前拒绝。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default="COM5", help="串口名称，默认 COM5")
    parser.add_argument("--baud", type=int, default=115200, help="波特率，默认 115200")
    parser.add_argument("--log", type=Path, help="日志文件路径；默认 build/logs/ 内按时间创建")
    parser.add_argument("--duration", type=float, default=0, help="采集秒数；0 表示持续运行至 Ctrl+C")
    parser.add_argument("--reset", action="store_true", help="打开串口后重启设备，捕获启动日志")
    parser.add_argument("--color", choices=("auto", "always", "never"), default="auto",
                        help="终端颜色：auto 自动检测、always 始终启用、never 禁用")
    parser.add_argument("--soak", action="store_true", help="挂测模式：逐行电脑时间、串口断线重连和日志轮换")
    parser.add_argument("--log-dir", type=Path, help="挂测日志父目录；每次采集新建独立会话目录")
    parser.add_argument("--max-log-mib", type=int, default=16, help="挂测单文件大小上限，默认 16 MiB")
    parser.add_argument("--max-log-files", type=int, default=32, help="本次挂测最多保留的文件数，默认 32")
    parser.add_argument("--reconnect-delay", type=float, default=3, help="挂测串口重连间隔秒数，默认 3")
    args = parser.parse_args()
    if args.baud <= 0:
        parser.error("波特率必须大于 0。")
    if not math.isfinite(args.duration) or args.duration < 0:
        parser.error("采集时长必须是有限的非负秒数。")
    if not args.port.strip():
        parser.error("串口名称不能为空。")
    if args.max_log_mib <= 0 or args.max_log_files <= 0:
        parser.error("日志大小和保留文件数必须大于 0。")
    if not math.isfinite(args.reconnect_delay) or args.reconnect_delay <= 0:
        parser.error("重连间隔必须是有限的正秒数。")
    if args.soak and args.log:
        parser.error("挂测模式使用 --log-dir 保存轮换文件，不能指定 --log。")
    if args.log_dir and not args.soak:
        parser.error("--log-dir 仅用于 --soak 挂测模式。")
    return args


def write_log_line(line: str, log: TextIO | RotatingLog, color: bool, timestamp: bool = False) -> None:
    """立即写入无 ANSI 控制码的日志文件；终端按 ESP-IDF 等级着色并及时刷新。"""
    plain = ANSI_ESCAPE.sub("", line)
    level = LOG_LEVEL.match(plain)
    if timestamp:
        plain = f"[{datetime.now().astimezone().isoformat(timespec='milliseconds')}] {plain}"
    log.write(plain)
    log.flush()
    if color and level:
        content = plain.rstrip("\r\n")
        sys.stdout.write(f"\x1b[{COLORS[level.group(1)]}m{content}\x1b[0m")
        if plain.endswith("\n"):
            sys.stdout.write("\n")
    else:
        sys.stdout.write(plain)
    sys.stdout.flush()


class RotatingLog:
    """在独立挂测目录中按日期和 UTF-8 字节数分卷，仅淘汰本对象创建的旧文件。"""

    def __init__(self, directory: Path, port: str, max_bytes: int, max_files: int) -> None:
        """独占创建会话目录；已有目录拒绝复用，避免覆盖或清理其他采集的数据。"""
        directory.mkdir(parents=True, exist_ok=False)
        self.directory = directory
        self.port = port
        self.max_bytes = max_bytes
        self.max_files = max_files
        self.paths: deque[Path] = deque()
        self.file: TextIO | None = None
        self.size = 0
        self.sequence = 0
        self.day = None

    def write(self, text: str) -> None:
        """写入一条记录；新卷头部成功写入后才按保留数量删除本会话的旧卷。"""
        now = datetime.now().astimezone()
        size = len(text.encode("utf-8"))
        if self.file is None or now.date() != self.day or self.size + size > self.max_bytes:
            self.close()
            self.sequence += 1
            path = self.directory / f"{now:%Y%m%d}-{self.sequence:06d}.log"
            self.file = path.open("x", encoding="utf-8", newline="")
            header = f"# DeskBuddy 挂测：{self.port}，分卷 {self.sequence}，{now.isoformat()}\n"
            self.file.write(header)
            self.file.flush()
            self.size = len(header.encode("utf-8"))
            self.day = now.date()
            self.paths.append(path)
            while len(self.paths) > self.max_files:
                self.paths[0].unlink()
                self.paths.popleft()
        self.file.write(text)
        self.size += size

    def flush(self) -> None:
        """及时将采集内容交给操作系统，减少异常退出时尚未写出的日志。"""
        if self.file:
            self.file.flush()

    def close(self) -> None:
        """关闭当前分卷；会话目录和已保存日志保留。"""
        if self.file:
            self.file.close()
            self.file = None


def collect_connection(port, log: RotatingLog, color: bool, deadline: float | None) -> None:
    """采集一次串口连接；断线或停止前输出剩余文本，避免跨连接拼接残缺行。"""
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    pending = ""
    try:
        while deadline is None or time.monotonic() < deadline:
            chunk = port.read(min(4096, max(1, port.in_waiting)))
            pending += decoder.decode(chunk)
            while "\n" in pending:
                line, pending = pending.split("\n", 1)
                write_log_line(line + "\n", log, color, timestamp=True)
            if len(pending) >= 8192:
                write_log_line(pending + "\n", log, color, timestamp=True)
                pending = ""
    finally:
        pending += decoder.decode(b"", final=True)
        if pending:
            write_log_line(pending + "\n", log, color, timestamp=True)


def run_soak(args: argparse.Namespace, serial, reset_strategy) -> int:
    """按总时长挂测，串口异常后等待重连；文件写入失败立即退出，显式复位最多一次。"""
    now = datetime.now().astimezone()
    port_label = re.sub(r"[^a-zA-Z0-9_-]", "_", args.port)
    parent = args.log_dir or PROJECT_ROOT / "build" / "logs"
    directory = parent.resolve() / f"soak-{port_label}-{now:%Y%m%d-%H%M%S-%f}"
    log = RotatingLog(directory, args.port, args.max_log_mib * 1024 * 1024, args.max_log_files)
    color = args.color == "always" or (args.color == "auto" and sys.stdout.isatty())
    deadline = time.monotonic() + args.duration if args.duration else None
    reset_pending = args.reset
    ever_connected = False

    def event(message: str) -> None:
        """记录电脑端采集状态，便于区分串口中断与设备自身的联网事件。"""
        write_log_line(f"# COLLECTOR {message}\n", log, False, timestamp=True)

    try:
        print(f"挂测目录：{directory}\n按 Ctrl+C 停止。", flush=True)
        event(f"START port={args.port} baud={args.baud} duration={args.duration}s "
              f"maxLogMiB={args.max_log_mib} maxLogFiles={args.max_log_files}")
        try:
            while deadline is None or time.monotonic() < deadline:
                port = serial.Serial(port=None, baudrate=args.baud, timeout=0.2)
                port.port = args.port
                port.dtr = False
                port.rts = False
                try:
                    port.open()
                    ever_connected = True
                    event("CONNECTED")
                    # 重连时保留 USB 缓冲中的启动日志，也不再次触发用户请求的复位。
                    if reset_pending:
                        reset_pending = False
                        event("RESET requested_once")
                        reset_strategy(port, uses_usb=True)()
                    collect_connection(port, log, color, deadline)
                except serial.SerialException as error:
                    event(f"SERIAL_ERROR {error}")
                finally:
                    port.close()
                if deadline is not None and time.monotonic() >= deadline:
                    break
                event(f"RETRY delay={args.reconnect_delay}s")
                delay = args.reconnect_delay
                if deadline is not None:
                    delay = min(delay, max(0, deadline - time.monotonic()))
                time.sleep(delay)
        except KeyboardInterrupt:
            event("STOP reason=keyboard_interrupt")
        else:
            event("STOP reason=duration_reached")
        if not ever_connected:
            print("挂测期间未成功打开串口，请检查端口和设备连接。", file=sys.stderr)
            return 1
        return 0
    finally:
        log.close()


def main() -> int:
    """采集实际串口；正常停止返回 0，依赖、串口或文件错误返回 1，始终释放串口。"""
    args = parse_args()
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    try:
        import serial
    except ImportError:
        print("缺少 pyserial，请使用 ESP-IDF 的 Python 环境或烧录包内置运行时。", file=sys.stderr)
        return 1

    reset_strategy = None
    if args.reset:
        try:
            from esptool.reset import HardReset
            reset_strategy = HardReset
        except ImportError:
            print("重启抓日志需要 esptool，请使用 ESP-IDF 或烧录包内置运行时。", file=sys.stderr)
            return 1

    if args.soak:
        try:
            return run_soak(args, serial, reset_strategy)
        except OSError as error:
            print(f"挂测文件或串口操作失败，采集已停止：{error}", file=sys.stderr)
            return 1

    now = datetime.now().astimezone()
    port_label = re.sub(r"[^a-zA-Z0-9_-]", "_", args.port)
    log_path = (args.log or PROJECT_ROOT / "build" / "logs" /
                f"deskbuddy-{port_label}-{now:%Y%m%d-%H%M%S-%f}.log").resolve()
    color = args.color == "always" or (args.color == "auto" and sys.stdout.isatty())
    decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
    pending = ""
    # 提前设置控制线，普通监视不主动复位设备；只有 --reset 才执行 SDK 复位策略。
    port = serial.Serial(port=None, baudrate=args.baud, timeout=0.2)
    port.port = args.port
    port.dtr = False
    port.rts = False
    try:
        log_path.parent.mkdir(parents=True, exist_ok=True)
        # 独占新文件，显式路径已存在时拒绝覆盖此前的日志。
        with log_path.open("x", encoding="utf-8", newline="") as log:
            log.write(f"# DeskBuddy 串口日志：{args.port}，{args.baud} baud，{now.isoformat()}\n")
            log.flush()
            port.open()
            port.reset_input_buffer()
            print(f"日志文件：{log_path}\n正在监视 {args.port}，按 Ctrl+C 停止。", flush=True)
            if color:
                print("\x1b[31mERROR\x1b[0m  \x1b[33mWARN\x1b[0m  \x1b[32mINFO\x1b[0m  "
                      "\x1b[36mDEBUG\x1b[0m  \x1b[90mVERBOSE\x1b[0m", flush=True)
            if reset_strategy:
                reset_strategy(port, uses_usb=True)()
            deadline = time.monotonic() + args.duration if args.duration else None
            try:
                while deadline is None or time.monotonic() < deadline:
                    chunk = port.read(min(4096, max(1, port.in_waiting)))
                    pending += decoder.decode(chunk)
                    while "\n" in pending:
                        line, pending = pending.split("\n", 1)
                        write_log_line(line + "\n", log, color)
                    # 非日志数据没有换行时限制缓冲，避免持续接收耗尽内存。
                    if len(pending) >= 8192:
                        write_log_line(pending, log, color)
                        pending = ""
            except KeyboardInterrupt:
                pass
            finally:
                pending += decoder.decode(b"", final=True)
                if pending:
                    write_log_line(pending, log, color)
        print(f"\n监视结束，日志已保存：{log_path}", flush=True)
        return 0
    except serial.SerialException as error:
        print(f"串口采集失败：{error}\n请检查串口号，并关闭占用该串口的烧录或监视程序。", file=sys.stderr)
        return 1
    except OSError as error:
        print(f"日志文件写入失败：{error}\n请检查文件路径、目录权限，以及日志文件是否已存在。", file=sys.stderr)
        return 1
    finally:
        port.close()


if __name__ == "__main__":
    raise SystemExit(main())
