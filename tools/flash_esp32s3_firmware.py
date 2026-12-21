#!/usr/bin/env python3
"""Continuously discover and concurrently flash ESP32-S3 merged or OTA app images."""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import glob
import importlib.util
import os
from pathlib import Path
import re
import select
import shutil
import signal
import subprocess
import sys
import termios
import threading
import time
import tty


PORT_PATTERN = "/dev/tty.usbmodem*"
DEFAULT_BAUD = 460800
DEFAULT_POLL_INTERVAL = 1.0
PROGRESS_WIDTH = 24
TERMINAL_STATUSES = {"DONE", "FAILED", "ABORTED", "SKIPPED", "DUPLICATE"}
ESP_IMAGE_MAGIC = 0xE9
ESP_APP_DESC_MAGIC = b"\x32\x54\xcd\xab"
FACTORY_APP_ADDRESS = 0x10000
FACTORY_APP_SIZE = 4 * 1024 * 1024
OTADATA_ADDRESS = 0xF10000
OTADATA_SIZE = 0x2000


@dataclass(frozen=True)
class FirmwareImage:
    path: Path
    image_type: str
    flash_address: int
    reset_otadata: bool

    @property
    def display_type(self) -> str:
        if self.image_type == "ota":
            return "OTA app（写入 factory，重置 OTA 启动状态）"
        return "完整 merged 固件"


@dataclass
class DeviceState:
    port: str
    status: str = "QUEUED"
    mac: str = "--:--:--:--:--:--"
    progress: int = 0
    message: str = "等待处理"
    error: str = ""
    busy_auto_recover: bool = False
    busy_free_checks: int = 0


class Dashboard:
    """Thread-safe fixed-row dashboard with a non-TTY log fallback."""

    STATUS_COLOR = {
        "DONE": "\033[32m",
        "FAILED": "\033[31m",
        "ABORTED": "\033[31m",
        "SKIPPED": "\033[33m",
        "DUPLICATE": "\033[33m",
        "BUSY": "\033[35m",
        "WRITING": "\033[36m",
        "VERIFY": "\033[36m",
        "RESET": "\033[36m",
    }

    def __init__(
        self, firmware: FirmwareImage, esptool_version: str, test_duplicate: bool = False,
    ) -> None:
        self.firmware = firmware
        self.esptool_version = esptool_version
        self.test_duplicate = test_duplicate
        self.interactive = sys.stdout.isatty() and os.environ.get("TERM", "") != "dumb"
        self.states: dict[str, DeviceState] = {}
        self.lock = threading.RLock()
        self.last_event = "等待设备接入"
        self.shutdown_hint = "Ctrl+R：清除 MAC 去重并重跑已结束设备  |  Ctrl+C：停止，再按一次强制停止"
        self.mac_count = 0
        self.closed = False
        if self.interactive:
            with self.lock:
                sys.stdout.write("\033[?25l")
                self._render_locked()

    def add(self, port: str) -> None:
        with self.lock:
            self.states[port] = DeviceState(port=port)
            self.last_event = f"发现 {port}"
            self._emit_locked(port, "发现设备，创建并发任务")

    def remove(self, port: str) -> None:
        with self.lock:
            self.states.pop(port, None)
            self.last_event = f"端口已移除，可重新接入：{port}"
            self._render_locked()

    def reset(self, port: str) -> None:
        with self.lock:
            self.states[port] = DeviceState(port=port)
            self.last_event = f"重新排队：{port}"
            self._render_locked()

    def set_mac_count(self, count: int) -> None:
        with self.lock:
            self.mac_count = count
            self._render_locked()

    def status(self, port: str) -> str | None:
        with self.lock:
            state = self.states.get(port)
            return state.status if state is not None else None

    def busy_auto_recover_enabled(self, port: str) -> bool:
        with self.lock:
            state = self.states.get(port)
            return bool(
                state is not None
                and state.status == "BUSY"
                and state.busy_auto_recover
            )

    def observe_busy_port(self, port: str, occupied: bool) -> bool:
        """Return True after two consecutive passive checks report the port free."""
        with self.lock:
            state = self.states.get(port)
            if state is None or state.status != "BUSY" or not state.busy_auto_recover:
                return False
            if occupied:
                state.busy_free_checks = 0
                return False
            state.busy_free_checks += 1
            if state.busy_free_checks < 2:
                state.message = "占用已消失，正在二次确认"
                self.last_event = f"{self.short_port(port)}：{state.message}"
                self._render_locked()
                return False
            state.busy_free_checks = 0
            return True

    def update(
        self,
        port: str,
        *,
        status: str | None = None,
        mac: str | None = None,
        progress: int | None = None,
        message: str | None = None,
        error: str | None = None,
        busy_auto_recover: bool | None = None,
    ) -> None:
        with self.lock:
            state = self.states.setdefault(port, DeviceState(port=port))
            old_status = state.status
            old_progress = state.progress
            if status is not None:
                state.status = status
            if mac is not None:
                state.mac = mac.lower()
            if progress is not None:
                state.progress = max(0, min(100, progress))
            if message is not None:
                state.message = message
                self.last_event = f"{self.short_port(port)}：{message}"
            if error is not None:
                state.error = error
            if busy_auto_recover is not None:
                state.busy_auto_recover = busy_auto_recover
                state.busy_free_checks = 0

            if self.interactive:
                self._render_locked()
            elif (
                state.status != old_status
                or state.progress == 100
                or state.progress // 10 != old_progress // 10
            ):
                self._print_log_locked(port, f"{state.status} {state.progress:3d}% {state.message}")

    def set_shutdown_hint(self, message: str) -> None:
        with self.lock:
            self.shutdown_hint = message
            self.last_event = message
            self._render_locked()

    def event(self, message: str) -> None:
        with self.lock:
            self.last_event = message
            if self.interactive:
                self._render_locked()
            else:
                self._print_log_locked("主控", message)

    def close(self) -> None:
        with self.lock:
            if self.closed:
                return
            self.closed = True
            if self.interactive:
                self._render_locked()
                sys.stdout.write("\033[?25h\n")
                sys.stdout.flush()

    @staticmethod
    def short_port(port: str) -> str:
        name = Path(port).name
        return name[4:] if name.startswith("tty.") else name

    def _emit_locked(self, port: str, message: str) -> None:
        if self.interactive:
            self._render_locked()
        else:
            self._print_log_locked(port, message)

    @staticmethod
    def _print_log_locked(scope: str, message: str) -> None:
        print(f"[{scope}] {message}", flush=True)

    def _render_locked(self) -> None:
        if not self.interactive:
            return

        success = sum(state.status == "DONE" for state in self.states.values())
        failed = sum(
            state.status in {"FAILED", "ABORTED", "SKIPPED", "DUPLICATE"}
            for state in self.states.values()
        )
        active = sum(
            state.status not in TERMINAL_STATUSES | {"BUSY"}
            for state in self.states.values()
        )
        busy = sum(state.status == "BUSY" for state in self.states.values())

        lines = [
            "\033[1mESP32-S3 批量烧录器\033[0m",
            f"固件：{self.firmware.path.name}",
            f"镜像：{self.firmware.display_type}  |  地址：0x{self.firmware.flash_address:x}",
            f"esptool：{self.esptool_version}",
            "传输校验：esptool 默认校验",
            f"运行模式：{'重复路径测试（禁止烧录）' if self.test_duplicate else '正常烧录'}",
            f"设备：{len(self.states)}  进行中：{active}  占用：{busy}  成功：{success}  "
            f"失败/跳过：{failed}  已登记 MAC：{self.mac_count}",
            "─" * 96,
        ]

        if not self.states:
            lines.append("等待 /dev/tty.usbmodem* 设备接入……")
        else:
            for port in sorted(self.states):
                state = self.states[port]
                filled = round(PROGRESS_WIDTH * state.progress / 100)
                bar = "█" * filled + "░" * (PROGRESS_WIDTH - filled)
                color = self.STATUS_COLOR.get(state.status, "")
                reset = "\033[0m" if color else ""
                status = f"{color}{state.status:<10}{reset}"
                lines.append(
                    f"{self.short_port(port):<20} {state.mac:<17} {status} "
                    f"[{bar}] {state.progress:3d}%  {state.message}"
                )
                if state.error:
                    lines.append(f"  └─ {state.error}")

        lines.extend(["─" * 96, f"状态：{self.last_event}", self.shutdown_hint])
        sys.stdout.write("\033[2J\033[H" + "\n".join(lines) + "\n")
        sys.stdout.flush()


class ProcessRegistry:
    """Tracks child process groups so a second Ctrl+C can stop them all."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.processes: dict[str, subprocess.Popen[str]] = {}

    def register(self, port: str, process: subprocess.Popen[str]) -> None:
        with self.lock:
            self.processes[port] = process

    def unregister(self, port: str, process: subprocess.Popen[str]) -> None:
        with self.lock:
            if self.processes.get(port) is process:
                self.processes.pop(port, None)

    def terminate_all(self, grace_seconds: float = 1.5) -> int:
        with self.lock:
            processes = list(self.processes.values())
        for process in processes:
            self._signal_group(process, signal.SIGTERM)

        deadline = time.monotonic() + grace_seconds
        while time.monotonic() < deadline and any(process.poll() is None for process in processes):
            time.sleep(0.05)

        for process in processes:
            if process.poll() is None:
                self._signal_group(process, signal.SIGKILL)
        return len(processes)

    @staticmethod
    def _signal_group(process: subprocess.Popen[str], sig: signal.Signals) -> None:
        if process.poll() is not None:
            return
        try:
            os.killpg(os.getpgid(process.pid), sig)
        except ProcessLookupError:
            pass


class MacRegistry:
    """Atomically reserves MAC addresses for the lifetime of this process."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.claims: dict[str, tuple[str, bool]] = {}

    def claim(self, mac: str, port: str) -> str | None:
        normalized = mac.lower()
        with self.lock:
            existing = self.claims.get(normalized)
            if existing is not None:
                return existing[0]
            self.claims[normalized] = (port, True)
            return None

    def complete(self, mac: str, port: str) -> None:
        normalized = mac.lower()
        with self.lock:
            existing = self.claims.get(normalized)
            if existing is not None and existing[0] == port:
                self.claims[normalized] = (port, False)

    def reset_inactive(self) -> int:
        """Clear completed claims while preserving devices currently in progress."""
        with self.lock:
            self.claims = {
                mac: claim for mac, claim in self.claims.items() if claim[1]
            }
            return len(self.claims)

    def count(self) -> int:
        with self.lock:
            return len(self.claims)


class TerminalKeys:
    """Read Ctrl+R without disabling the terminal's Ctrl+C signal handling."""

    def __init__(self, on_reset) -> None:
        self.on_reset = on_reset
        self.enabled = sys.stdin.isatty() and sys.stdout.isatty()
        self.fd: int | None = None
        self.original_attrs = None
        self.stop_event = threading.Event()
        self.thread: threading.Thread | None = None

    def start(self) -> None:
        if not self.enabled:
            return
        try:
            self.fd = sys.stdin.fileno()
            self.original_attrs = termios.tcgetattr(self.fd)
            tty.setcbreak(self.fd, termios.TCSANOW)
        except (OSError, termios.error):
            self.enabled = False
            return
        self.thread = threading.Thread(target=self._run, name="terminal-keys", daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.stop_event.set()
        if self.thread is not None:
            self.thread.join(timeout=0.4)
        if self.fd is not None and self.original_attrs is not None:
            try:
                termios.tcsetattr(self.fd, termios.TCSANOW, self.original_attrs)
            except (OSError, termios.error):
                pass
        self.fd = None
        self.original_attrs = None

    def _run(self) -> None:
        assert self.fd is not None
        while not self.stop_event.is_set():
            try:
                readable, _, _ = select.select([self.fd], [], [], 0.2)
                if readable and os.read(self.fd, 1) == b"\x12":
                    self.on_reset()
            except OSError:
                return


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=(
            "持续扫描 /dev/tty.usbmodem*，并发识别 ESP32-S3，默认从 0x0 烧录完整 "
            "merged 固件；--ota 从 0x10000 烧录 esp-miner.bin。"
        )
    )
    parser.add_argument("firmware", help="完整 merged 固件或 ota/esp-miner.bin 路径")
    parser.add_argument("--baud", type=int, default=DEFAULT_BAUD, help="烧录波特率，默认 460800")
    parser.add_argument(
        "--ota",
        action="store_true",
        help="将 ota/esp-miner.bin 写入 factory@0x10000，成功后清除 otadata",
    )
    parser.add_argument(
        "--test-duplicate",
        action="store_true",
        help="测试重复 MAC 路径：识别成功后禁止烧录，只执行硬复位",
    )
    parser.add_argument(
        "--poll-interval",
        type=float,
        default=DEFAULT_POLL_INTERVAL,
        help="设备扫描间隔秒数，默认 1.0",
    )
    return parser.parse_args()


def read_firmware_bytes(firmware: Path, offset: int, size: int) -> bytes:
    with firmware.open("rb") as stream:
        stream.seek(offset)
        return stream.read(size)


def is_ota_app_image(firmware: Path) -> bool:
    header = read_firmware_bytes(firmware, 0, 0x24)
    return (
        len(header) >= 0x24
        and header[0] == ESP_IMAGE_MAGIC
        and header[0x20:0x24] == ESP_APP_DESC_MAGIC
    )


def validate_args(args: argparse.Namespace) -> FirmwareImage:
    firmware = Path(args.firmware).expanduser().resolve()
    if not firmware.is_file():
        raise ValueError(f"固件不存在或不是普通文件: {firmware}")
    if firmware.stat().st_size == 0:
        raise ValueError(f"固件为空: {firmware}")
    if args.baud <= 0:
        raise ValueError("--baud 必须大于 0")
    if args.poll_interval <= 0:
        raise ValueError("--poll-interval 必须大于 0")

    if args.ota:
        if not is_ota_app_image(firmware):
            raise ValueError("--ota 指定的文件不是有效 ESP32 app 镜像")
        if firmware.stat().st_size > FACTORY_APP_SIZE:
            raise ValueError(
                f"OTA app 大小 {firmware.stat().st_size} 超过 factory 分区 {FACTORY_APP_SIZE} 字节"
            )
        return FirmwareImage(
            path=firmware,
            image_type="ota",
            flash_address=FACTORY_APP_ADDRESS,
            reset_otadata=True,
        )

    return FirmwareImage(
        path=firmware,
        image_type="merged",
        flash_address=0,
        reset_otadata=False,
    )


def append_python_candidate(candidates: list[list[str]], path: str | Path | None) -> None:
    if not path:
        return
    python = Path(path).expanduser()
    if python.is_file() and os.access(python, os.X_OK):
        command = [str(python), "-m", "esptool"]
        if command not in candidates:
            candidates.append(command)


def esptool_candidates() -> list[list[str]]:
    candidates: list[list[str]] = []
    if importlib.util.find_spec("esptool") is not None:
        candidates.append([sys.executable, "-m", "esptool"])
    for name in ("esptool", "esptool.py"):
        executable = shutil.which(name)
        if executable and [executable] not in candidates:
            candidates.append([executable])
    append_python_candidate(candidates, os.environ.get("ESPTOOL_PYTHON"))
    if os.environ.get("IDF_PYTHON_ENV_PATH"):
        append_python_candidate(candidates, Path(os.environ["IDF_PYTHON_ENV_PATH"]) / "bin/python")
    if os.environ.get("IDF_PATH"):
        for python in sorted(Path(os.environ["IDF_PATH"]).glob("python_env/idf*_env/bin/python"), reverse=True):
            append_python_candidate(candidates, python)
    home = Path.home()
    for pattern in (
        home / "project/work/sdk/esp32-sdk/esp-idf/esp-idf/python_env/idf*_env/bin/python",
        home / "project/work/sdk/esp32-sdk/esp-idf-*-tools/python_env/idf*_env/bin/python",
    ):
        for python_name in sorted(glob.glob(str(pattern)), reverse=True):
            append_python_candidate(candidates, python_name)
    return candidates


def find_esptool() -> tuple[list[str], str]:
    errors: list[str] = []
    for command in esptool_candidates():
        try:
            result = subprocess.run(
                command + ["version"],
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                timeout=10,
                check=False,
            )
        except (OSError, subprocess.SubprocessError) as exc:
            errors.append(f"{' '.join(command)}: {exc}")
            continue
        if result.returncode == 0:
            lines = result.stdout.strip().splitlines()
            return command, lines[-1] if lines else "unknown"
        errors.append(f"{' '.join(command)}: exit={result.returncode}")
    detail = "\n".join(errors) if errors else "未发现任何候选命令"
    raise RuntimeError(
        "找不到可用的 esptool。请导出 ESP-IDF 环境，或设置 "
        "ESPTOOL_PYTHON=/path/to/python。\n" + detail
    )


def port_in_use(port: str) -> tuple[bool, str]:
    """Check port ownership without opening or resetting the serial device."""
    lsof = shutil.which("lsof")
    if lsof is None:
        return False, ""
    paths = [port]
    if port.startswith("/dev/tty."):
        paths.append("/dev/cu." + port.removeprefix("/dev/tty."))
    elif port.startswith("/dev/cu."):
        paths.append("/dev/tty." + port.removeprefix("/dev/cu."))
    try:
        result = subprocess.run(
            [lsof, "-n", "-P", "-Fpc", "--", *paths],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=2,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return False, ""
    # lsof may return 1 when one of the tty/cu aliases is unused even though
    # it printed a valid owner for the other alias. Output is authoritative.
    if not result.stdout.strip():
        return False, ""

    pid = ""
    command = ""
    for line in result.stdout.splitlines():
        if line.startswith("p") and not pid:
            pid = line[1:]
        elif line.startswith("c") and not command:
            command = line[1:]
    owner = command or "其他进程"
    if pid:
        owner += f" (PID {pid})"
    return True, owner


def is_port_busy_error(error: Exception) -> bool:
    text = str(error).lower()
    return any(
        marker in text
        for marker in (
            "resource busy",
            "device or resource busy",
            "port is busy",
            "could not exclusively lock port",
        )
    )


def spawn_process(command: list[str], port: str, registry: ProcessRegistry) -> subprocess.Popen[str]:
    process = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
        start_new_session=True,
    )
    registry.register(port, process)
    return process


def extract_mac(output: str) -> str | None:
    match = re.search(r"\bMAC:\s*([0-9a-fA-F:]{17})", output)
    return match.group(1) if match else None


def apply_esptool_line(dashboard: Dashboard, port: str, line: str) -> None:
    mac = extract_mac(line)
    if mac:
        dashboard.update(port, mac=mac, message="已读取设备信息")
        return
    progress = re.search(r"Writing at 0x[0-9a-fA-F]+\.\.\. \((\d+) %\)", line)
    if progress:
        dashboard.update(port, status="WRITING", progress=int(progress.group(1)), message="正在写入 Flash")
    elif "Connecting" in line:
        dashboard.update(port, status="CONNECT", message="正在连接")
    elif "Chip is ESP32-S3" in line:
        dashboard.update(port, status="IDENTIFIED", message="ESP32-S3 已识别")
    elif "Flash will be erased" in line:
        dashboard.update(port, status="ERASING", message="正在擦除 Flash")
    elif line.startswith("Compressed "):
        dashboard.update(port, status="WRITING", progress=0, message="固件已压缩，开始写入")
    elif "Hash of data verified" in line:
        dashboard.update(port, status="VERIFY", progress=100, message="正在校验固件")
    elif line.startswith("Wrote "):
        dashboard.update(port, status="VERIFY", progress=100, message="正在校验固件")
    elif "Hard resetting" in line:
        dashboard.update(port, status="RESET", progress=100, message="正在硬复位启动")


def identify_port(
    esptool: list[str], port: str, dashboard: Dashboard,
    registry: ProcessRegistry, force_stop: threading.Event,
) -> str | None:
    dashboard.update(port, status="DETECT", message="正在识别芯片")
    command = esptool + [
        "--chip", "auto", "--port", port,
        "--before", "default_reset", "--after", "no_reset", "chip_id",
    ]
    try:
        process = spawn_process(command, port, registry)
    except OSError as exc:
        raise RuntimeError(f"无法启动芯片识别: {exc}") from exc
    try:
        try:
            output, _ = process.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            output, _ = process.communicate()
            raise RuntimeError("芯片识别超时")
    finally:
        registry.unregister(port, process)

    if force_stop.is_set():
        raise RuntimeError("用户强制停止")
    output = output or ""
    mac = extract_mac(output)
    if mac:
        dashboard.update(port, mac=mac)
    if process.returncode != 0:
        last_line = output.strip().splitlines()[-1] if output.strip() else "未知错误"
        raise RuntimeError(f"识别失败: {last_line}")
    if "esp32s3" not in output.lower().replace("-", ""):
        dashboard.update(port, status="SKIPPED", message="不是 ESP32-S3", error="跳过非目标芯片")
        return None
    if mac is None:
        raise RuntimeError("已识别 ESP32-S3，但未读取到 MAC 地址")
    dashboard.update(port, status="IDENTIFIED", message="ESP32-S3 已识别")
    return mac.lower()


def build_write_flash_command(
    esptool: list[str], port: str, firmware: FirmwareImage, baud: int,
) -> list[str]:
    return esptool + [
        "--chip", "esp32s3", "--port", port, "--baud", str(baud),
        "--before", "default_reset", "--after", "hard_reset",
        "write_flash", hex(firmware.flash_address), str(firmware.path),
    ]


def build_otadata_erase_command(esptool: list[str], port: str, baud: int) -> list[str]:
    return esptool + [
        "--chip", "esp32s3", "--port", port, "--baud", str(baud),
        "--before", "default_reset", "--after", "hard_reset",
        "erase_region", hex(OTADATA_ADDRESS), hex(OTADATA_SIZE),
    ]


def flash_firmware(
    esptool: list[str], port: str, firmware: FirmwareImage, baud: int,
    dashboard: Dashboard, registry: ProcessRegistry, force_stop: threading.Event,
) -> None:
    command = build_write_flash_command(esptool, port, firmware, baud)
    dashboard.update(
        port,
        status="CONNECT",
        progress=0,
        message=f"准备烧录 {firmware.image_type}@0x{firmware.flash_address:x}，波特率 {baud}",
    )
    try:
        process = spawn_process(command, port, registry)
    except OSError as exc:
        raise RuntimeError(f"无法启动 esptool: {exc}") from exc

    try:
        assert process.stdout is not None
        for raw_line in process.stdout:
            line = raw_line.rstrip("\r\n")
            if line:
                apply_esptool_line(dashboard, port, line)
        return_code = process.wait()
    finally:
        registry.unregister(port, process)

    if force_stop.is_set():
        raise RuntimeError("用户强制停止")
    if return_code != 0:
        raise RuntimeError(f"esptool 退出码 {return_code}")

    if firmware.reset_otadata:
        reset_ota_boot_state(esptool, port, baud, dashboard, registry, force_stop)


def reset_ota_boot_state(
    esptool: list[str], port: str, baud: int,
    dashboard: Dashboard, registry: ProcessRegistry, force_stop: threading.Event,
) -> None:
    """Erase otadata only after the replacement factory app was written successfully."""
    command = build_otadata_erase_command(esptool, port, baud)
    dashboard.update(
        port,
        status="RESET",
        progress=100,
        message="OTA app 已写入，正在清除 OTA 启动状态并切换到 factory",
    )
    try:
        process = spawn_process(command, port, registry)
    except OSError as exc:
        raise RuntimeError(f"无法启动 otadata 清除: {exc}") from exc
    try:
        try:
            output, _ = process.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            output, _ = process.communicate()
            raise RuntimeError("清除 otadata 超时；OTA app 已写入，但启动分区未切换")
    finally:
        registry.unregister(port, process)

    if force_stop.is_set():
        raise RuntimeError("用户强制停止；OTA app 已写入，但 otadata 处理状态未知")
    if process.returncode != 0:
        lines = (output or "").strip().splitlines()
        detail = lines[-1] if lines else f"esptool 退出码 {process.returncode}"
        raise RuntimeError(f"清除 otadata 失败；OTA app 已写入但尚未切换启动分区: {detail}")


def start_existing_firmware(
    esptool: list[str], port: str, registry: ProcessRegistry,
    force_stop: threading.Event,
) -> None:
    """Leave USB download mode using an on-chip reset independent of RTS/DTR."""
    command = esptool + [
        "--chip", "esp32s3", "--port", port,
        "--before", "no_reset", "--after", "watchdog_reset", "chip_id",
    ]
    try:
        process = spawn_process(command, port, registry)
    except OSError as exc:
        raise RuntimeError(f"无法启动设备复位: {exc}") from exc
    try:
        try:
            output, _ = process.communicate(timeout=20)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(os.getpgid(process.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            output, _ = process.communicate()
            raise RuntimeError("设备启动复位超时")
    finally:
        registry.unregister(port, process)

    if force_stop.is_set():
        raise RuntimeError("用户强制停止")
    if process.returncode != 0:
        last_line = (output or "").strip().splitlines()
        detail = last_line[-1] if last_line else f"esptool 退出码 {process.returncode}"
        raise RuntimeError(f"设备启动复位失败: {detail}")


def process_port(
    esptool: list[str], port: str, firmware: FirmwareImage, baud: int,
    dashboard: Dashboard, registry: ProcessRegistry, mac_registry: MacRegistry,
    force_stop: threading.Event, test_duplicate: bool = False,
) -> None:
    mac: str | None = None
    claimed = False
    error: Exception | None = None
    try:
        busy, owner = port_in_use(port)
        if busy:
            dashboard.update(
                port,
                status="BUSY",
                message="串口已被占用，未打开",
                error=f"占用进程：{owner}；释放后将自动恢复",
                busy_auto_recover=True,
            )
            return
        mac = identify_port(esptool, port, dashboard, registry, force_stop)
        if mac is None:
            return
        if test_duplicate:
            owner = port
            duplicate_detail = "测试模式强制判定为重复 MAC；未执行烧录"
        else:
            owner = mac_registry.claim(mac, port)
            dashboard.set_mac_count(mac_registry.count())
        if owner is not None:
            if not test_duplicate:
                if owner == port:
                    duplicate_detail = "MAC 已在本次会话处理；按 Ctrl+R 重置"
                else:
                    duplicate_detail = (
                        f"相同 MAC 已由 {Dashboard.short_port(owner)} 处理；"
                        "按 Ctrl+R 重置"
                    )
            dashboard.update(port, status="RESET", message="MAC 已处理，正在执行芯片内部复位")
            try:
                start_existing_firmware(esptool, port, registry, force_stop)
            except Exception as exc:
                dashboard.update(
                    port,
                    status="FAILED",
                    message="重复 MAC 已跳过烧录，但芯片内部复位失败",
                    error=f"{duplicate_detail}；{exc}",
                )
                return
            dashboard.update(
                port,
                status="DUPLICATE",
                message="MAC 已处理，跳过烧录，已执行芯片内部复位",
                error=duplicate_detail,
            )
            return
        claimed = True
        flash_firmware(
            esptool, port, firmware, baud, dashboard, registry, force_stop,
        )
    except Exception as exc:
        error = exc
    finally:
        if claimed and mac is not None:
            mac_registry.complete(mac, port)
            dashboard.set_mac_count(mac_registry.count())

    if error is None:
        dashboard.update(port, status="DONE", progress=100, message="烧录完成，设备已启动", error="")
    elif is_port_busy_error(error):
        dashboard.update(
            port,
            status="BUSY",
            message="串口已被占用，未强制打开",
            error=f"{error}；释放后按 Ctrl+R 重试",
            busy_auto_recover=False,
        )
    else:
        status = "ABORTED" if force_stop.is_set() else "FAILED"
        message = "已强制停止" if force_stop.is_set() else "处理失败"
        dashboard.update(port, status=status, message=message, error=str(error))


def wait_for_workers(
    workers: dict[str, threading.Thread], dashboard: Dashboard,
    registry: ProcessRegistry, force_stop: threading.Event,
) -> bool:
    active = [worker for worker in workers.values() if worker.is_alive()]
    if not active:
        dashboard.event("没有在途任务，程序退出")
        return False

    dashboard.set_shutdown_hint(f"已停止扫描，等待 {len(active)} 个任务完成；再次按 Ctrl+C 强制停止")
    try:
        while any(worker.is_alive() for worker in active):
            for worker in active:
                worker.join(timeout=0.1)
    except KeyboardInterrupt:
        force_stop.set()
        dashboard.set_shutdown_hint("正在强制停止所有识别/烧录进程……")
        count = registry.terminate_all()
        dashboard.event(f"已向 {count} 个活动 esptool 进程发送终止信号")
        for worker in active:
            worker.join()
        return True
    dashboard.event("所有在途任务已安全结束")
    return False


def monitor_and_flash(
    esptool: list[str], esptool_version: str,
    firmware: FirmwareImage, baud: int, interval: float, test_duplicate: bool = False,
) -> bool:
    dashboard = Dashboard(firmware, esptool_version, test_duplicate)
    registry = ProcessRegistry()
    mac_registry = MacRegistry()
    force_stop = threading.Event()
    reset_event = threading.Event()
    workers: dict[str, threading.Thread] = {}

    def reset_mac_history() -> None:
        remaining = mac_registry.reset_inactive()
        dashboard.set_mac_count(remaining)
        reset_event.set()
        dashboard.event("Ctrl+R：已清除非活动 MAC，已完成设备将重新排队")

    terminal_keys = TerminalKeys(reset_mac_history)
    terminal_keys.start()

    try:
        while True:
            ports = tuple(sorted(glob.glob(PORT_PATTERN)))
            port_set = set(ports)

            if reset_event.is_set():
                pending_terminal_workers = False
                for port, worker in list(workers.items()):
                    status = dashboard.status(port)
                    if status not in TERMINAL_STATUSES | {"BUSY"}:
                        continue
                    if worker.is_alive():
                        pending_terminal_workers = True
                        continue
                    del workers[port]
                    dashboard.reset(port)
                if not pending_terminal_workers:
                    reset_event.clear()

            for port, worker in list(workers.items()):
                if port not in port_set and not worker.is_alive():
                    del workers[port]
                    dashboard.remove(port)
                    continue
                if (
                    not worker.is_alive()
                    and dashboard.busy_auto_recover_enabled(port)
                ):
                    occupied, _ = port_in_use(port)
                    if dashboard.observe_busy_port(port, occupied):
                        del workers[port]
                        dashboard.reset(port)
            for port in ports:
                if port in workers:
                    continue
                dashboard.add(port)
                worker = threading.Thread(
                    target=process_port,
                    args=(
                        esptool, port, firmware, baud, dashboard,
                        registry, mac_registry, force_stop, test_duplicate,
                    ),
                    name=f"flash-{Path(port).name}", daemon=False,
                )
                workers[port] = worker
                worker.start()
            time.sleep(interval)
    except KeyboardInterrupt:
        terminal_keys.close()
        dashboard.event("第一次 Ctrl+C：已停止扫描新设备")
        forced = wait_for_workers(workers, dashboard, registry, force_stop)
        dashboard.close()
        return forced
    finally:
        terminal_keys.close()
        dashboard.close()


def main() -> int:
    try:
        args = parse_args()
        firmware = validate_args(args)
        esptool, esptool_version = find_esptool()
        forced = monitor_and_flash(
            esptool, esptool_version, firmware, args.baud,
            args.poll_interval, args.test_duplicate,
        )
        return 130 if forced else 0
    except KeyboardInterrupt:
        print("\n已强制停止。", file=sys.stderr)
        return 130
    except (ValueError, RuntimeError) as exc:
        print(f"错误: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
