"""用模拟串口验证跨连接续采、容量边界和停止行为，不连接真实设备。"""

import argparse
from collections import deque
from contextlib import redirect_stderr, redirect_stdout
from datetime import datetime, timedelta, timezone
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import serial_monitor as monitor


class SerialError(OSError):
    """模拟 pyserial 的设备或端口异常。"""


class Clock:
    """推进采集和重试用时，避免测试等待实际秒数。"""

    def __init__(self):
        self.value = 0.0

    def monotonic(self):
        return self.value

    def sleep(self, delay):
        self.value += delay


class FakeSerial:
    """按连接计划提供文本或串口异常，并保存控制线和关闭记录。"""

    SerialException = SerialError

    def __init__(self, clock, plans):
        self.clock = clock
        self.plans = deque(plans)
        self.ports = []

    def Serial(self, **kwargs):
        """创建尚未打开的端口；每次重连消费一份连接计划。"""
        owner = self
        plan = self.plans.popleft() if self.plans else []

        class Port:
            """提供采集器依赖的最小串口行为。"""

            def __init__(self):
                self.chunks = deque(plan if isinstance(plan, list) else [])
                self.dtr = self.rts = None
                self.closed = False

            def open(self):
                if isinstance(plan, Exception):
                    raise plan

            @property
            def in_waiting(self):
                return len(self.chunks[0]) if self.chunks and isinstance(self.chunks[0], bytes) else 0

            def read(self, size):
                owner.clock.value += 0.1
                if not self.chunks:
                    return b""
                item = self.chunks.popleft()
                if isinstance(item, BaseException):
                    raise item
                if len(item) > size:
                    self.chunks.appendleft(item[size:])
                return item[:size]

            def reset_input_buffer(self):
                pass

            def close(self):
                self.closed = True

        port = Port()
        self.ports.append(port)
        return port


class SoakTests(unittest.TestCase):
    """验证挂测在串口中断、写盘失败和容量受限时保留可分析的记录。"""

    def args(self, directory, **changes):
        values = dict(port="COM5", baud=115200, duration=0.8, reset=False,
                      log_dir=Path(directory), max_log_mib=16, max_log_files=32,
                      reconnect_delay=0.05, color="never")
        values.update(changes)
        return argparse.Namespace(**values)

    def collect(self, directory, plans, reset_strategy=None, **changes):
        clock = Clock()
        serial = FakeSerial(clock, plans)
        with patch.object(monitor.time, "monotonic", clock.monotonic), \
                patch.object(monitor.time, "sleep", clock.sleep), \
                redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            result = monitor.run_soak(self.args(directory, **changes), serial, reset_strategy)
        text = "".join(path.read_text(encoding="utf-8") for path in sorted(Path(directory).rglob("*.log")))
        self.assertTrue(all(port.closed for port in serial.ports))
        self.assertTrue(all(port.dtr is False and port.rts is False for port in serial.ports))
        return result, text, serial, clock

    def test_usb_disconnect_continues_without_reset_and_separates_partial_lines(self):
        with tempfile.TemporaryDirectory() as directory:
            result, text, serial, _ = self.collect(directory, [
                ["I (5) 中文\n残行".encode(), SerialError("USB removed")],
                [b"I (0) next boot\n"],
            ])
        self.assertEqual(result, 0)
        self.assertEqual(len(serial.ports), 2)
        self.assertIn("中文", text)
        self.assertIn("残行\n", text)
        self.assertIn("next boot", text)
        self.assertIn("SERIAL_ERROR USB removed", text)
        self.assertIn("RETRY", text)
        self.assertNotIn("RESET", text)
        self.assertRegex(text, r"\[\d{4}-\d{2}-\d{2}T.*[+-]\d{2}:\d{2}\] I \(0\)")

    def test_explicit_reset_happens_once_across_reconnect(self):
        resets = []

        def strategy(port, uses_usb):
            return lambda: resets.append((port, uses_usb))

        with tempfile.TemporaryDirectory() as directory:
            result, _, _, _ = self.collect(directory, [[SerialError("disconnect")], []],
                                           reset_strategy=strategy, reset=True)
        self.assertEqual(result, 0)
        self.assertEqual(len(resets), 1)
        self.assertTrue(resets[0][1])

    def test_missing_port_can_recover_and_wait_counts_toward_duration(self):
        with tempfile.TemporaryDirectory() as directory:
            result, text, serial, clock = self.collect(directory, [SerialError("busy"), [b"recovered\n"]])
        self.assertEqual(result, 0)
        self.assertEqual(len(serial.ports), 2)
        self.assertIn("recovered", text)
        self.assertLess(clock.value, 1.01)

    def test_never_connected_returns_failure_and_stops_retrying_at_deadline(self):
        with tempfile.TemporaryDirectory() as directory:
            result, text, _, clock = self.collect(directory, [SerialError("missing")] * 100,
                                                 duration=0.25, reconnect_delay=0.1)
        self.assertEqual(result, 1)
        self.assertAlmostEqual(clock.value, 0.25)
        self.assertIn("STOP reason=duration_reached", text)

    def test_ctrl_c_flushes_unfinished_line_and_records_stop(self):
        with tempfile.TemporaryDirectory() as directory:
            result, text, _, _ = self.collect(directory, [[b"unfinished", KeyboardInterrupt()]])
        self.assertEqual(result, 0)
        self.assertIn("unfinished\n", text)
        self.assertIn("STOP reason=keyboard_interrupt", text)

    def test_rotation_bounds_only_current_session_files(self):
        with tempfile.TemporaryDirectory() as directory:
            log = monitor.RotatingLog(Path(directory) / "session", "COM5", 500, 2)
            unrelated = log.directory / "other.log"
            unrelated.write_text("keep", encoding="utf-8")
            try:
                for index in range(4):
                    log.write(str(index) + "中" * 120 + "\n")
                    log.flush()
            finally:
                log.close()
            self.assertEqual(len(log.paths), 2)
            self.assertEqual(unrelated.read_text(encoding="utf-8"), "keep")
            self.assertEqual(len(list(log.directory.glob("*.log"))), 3)
            self.assertTrue(all(path.stat().st_size <= 500 for path in log.paths))
            self.assertIn("3中", log.paths[-1].read_text(encoding="utf-8"))

    def test_day_boundary_rotates_even_when_file_is_small(self):
        with tempfile.TemporaryDirectory() as directory:
            log = monitor.RotatingLog(Path(directory) / "session", "COM5", 10000, 2)
            now = datetime(2026, 11, 13, 23, 59, tzinfo=timezone.utc)
            with patch.object(monitor, "datetime") as fake_datetime:
                fake_datetime.now.return_value = now
                log.write("day one\n")
                fake_datetime.now.return_value = now + timedelta(days=1)
                log.write("day two\n")
            log.close()
            self.assertEqual(len(log.paths), 2)

    def test_disk_failure_stops_instead_of_retrying_serial(self):
        original_write = monitor.RotatingLog.write

        def fail_on_data(log, text):
            if "device message" in text:
                raise OSError("disk full")
            original_write(log, text)

        with tempfile.TemporaryDirectory() as directory, \
                patch.object(monitor.RotatingLog, "write", fail_on_data):
            clock = Clock()
            serial = FakeSerial(clock, [[b"device message\n"]])
            with patch.object(monitor.time, "monotonic", clock.monotonic), redirect_stdout(io.StringIO()):
                with self.assertRaisesRegex(OSError, "disk full"):
                    monitor.run_soak(self.args(directory), serial, None)
            self.assertEqual(len(serial.ports), 1)
            self.assertTrue(serial.ports[0].closed)

    def test_timestamp_preserves_plain_text_and_removes_ansi(self):
        output = io.StringIO()
        with redirect_stdout(io.StringIO()):
            monitor.write_log_line("\x1b[31mE (10) error\x1b[0m\n", output, False, timestamp=True)
        self.assertNotIn("\x1b", output.getvalue())
        self.assertIn("] E (10) error\n", output.getvalue())

    def test_ordinary_monitor_keeps_plain_single_file_without_reset(self):
        clock = Clock()
        serial = FakeSerial(clock, [[b"I (10) ordinary monitor\n"]])
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "ordinary.log"
            arguments = ["monitor", "--port", "COM5", "--duration", "0.3", "--log", str(path)]
            with patch("sys.argv", arguments), patch.dict("sys.modules", {"serial": serial}), \
                    patch.object(monitor.time, "monotonic", clock.monotonic), \
                    redirect_stdout(io.StringIO()):
                self.assertEqual(monitor.main(), 0)
            text = path.read_text(encoding="utf-8")
        self.assertIn("\nI (10) ordinary monitor\n", text)
        self.assertNotIn("COLLECTOR", text)
        self.assertEqual(len(serial.ports), 1)
        self.assertTrue(serial.ports[0].closed)
        self.assertIs(serial.ports[0].rts, False)
        self.assertIs(serial.ports[0].dtr, False)

    def test_incompatible_log_mode_and_nonfinite_limits_fail_before_collection(self):
        for arguments in (["--soak", "--log", "old.log"], ["--duration", "nan"],
                          ["--reconnect-delay", "0"], ["--max-log-files", "0"]):
            with self.subTest(arguments=arguments), patch("sys.argv", ["monitor", *arguments]), \
                    redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    monitor.parse_args()
                self.assertEqual(error.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
