from __future__ import annotations

import os
import subprocess
import threading
import time
from typing import Any

try:
    import psutil
except ImportError:
    psutil = None  # type: ignore[assignment]


def _format_rate(bps: float) -> str:
    kbps = max(0.0, bps / 1024.0)
    if kbps >= 1024.0:
        return f"{kbps / 1024.0:.1f} MB/s"
    return f"{int(round(kbps))} KB/s"


def _read_windows_temp_c() -> int | None:
    if os.name != "nt":
        return None
    try:
        flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        proc = subprocess.run(
            [
                "powershell",
                "-NoProfile",
                "-Command",
                "Get-CimInstance -ClassName Win32_PerfFormattedData_Counters_ThermalZoneInformation "
                "-ErrorAction SilentlyContinue | Select-Object -ExpandProperty Temperature",
            ],
            capture_output=True,
            text=True,
            timeout=5.0,
            creationflags=flags,
        )
        if proc.returncode != 0 or not proc.stdout.strip():
            return None
        temps_c: list[int] = []
        for line in proc.stdout.splitlines():
            raw = line.strip()
            if not raw:
                continue
            try:
                val = float(raw)
            except ValueError:
                continue
            # Windows reports ThermalZoneInformation.Temperature in Kelvin (e.g. 273..395)
            if 280.0 <= val <= 395.0:
                temps_c.append(int(round(val - 273.15)))
            elif 20.0 <= val <= 115.0:
                temps_c.append(int(round(val)))
        return max(temps_c) if temps_c else None
    except Exception:
        return None


class PcMonitorService:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._started = False
        self._thread: threading.Thread | None = None
        self._last_net_bytes: tuple[int, int, float] | None = None
        self._cached_temp_c: int | None = None
        self._cycle_count = 0
        self._temp_thread_busy = False
        self._pushed_stats: dict[str, Any] | None = None
        self._pushed_at: float = 0.0
        self._stats: dict[str, Any] = {
            "online": True,
            "source": "local",
            "cpu_pct": 0,
            "ram_pct": 0,
            "disk_pct": 0,
            "temp_c": None,
            "battery_pct": None,
            "battery_plugged": None,
            "metric4_label": "Temp",
            "metric4_val": "--",
            "metric4_pct": 0,
            "metric4_warn": False,
            "net_down_bps": 0,
            "net_up_bps": 0,
            "net_down_text": "0 KB/s",
            "net_up_text": "0 KB/s",
            "ts": 0,
        }

    def start(self) -> None:
        with self._lock:
            if self._started:
                return
            self._started = True
            if psutil is not None:
                # Prime non-blocking CPU percent & network counters
                try:
                    psutil.cpu_percent(interval=None)
                    net = psutil.net_io_counters()
                    self._last_net_bytes = (net.bytes_recv, net.bytes_sent, time.monotonic())
                except Exception:
                    pass
            self._thread = threading.Thread(target=self._poll_loop, daemon=True, name="pc_monitor")
            self._thread.start()

    def _build_metric4(self, temp_c: int | None, battery_pct: int | None) -> tuple[str, str, int, bool]:
        if temp_c is not None:
            t_clamped = max(0, min(100, int(temp_c)))
            return "Temp", f"{int(temp_c)}°C", t_clamped, temp_c >= 80
        if battery_pct is not None:
            b_clamped = max(0, min(100, int(battery_pct)))
            return "Pin", f"{b_clamped}%", b_clamped, b_clamped <= 20
        return "Temp", "--", 0, False

    def _refresh_temp_async(self) -> None:
        if self._temp_thread_busy:
            return
        self._temp_thread_busy = True

        def _worker() -> None:
            try:
                val = _read_windows_temp_c()
                if val is not None:
                    self._cached_temp_c = val
            finally:
                self._temp_thread_busy = False

        threading.Thread(target=_worker, daemon=True, name="pc_temp").start()

    def _collect_once(self) -> None:
        if psutil is None:
            return
        try:
            cpu_pct = max(0, min(100, int(round(psutil.cpu_percent(interval=None)))))
            ram_pct = max(0, min(100, int(round(psutil.virtual_memory().percent))))
            disk_path = "C:\\" if os.name == "nt" else "/"
            disk_pct = max(0, min(100, int(round(psutil.disk_usage(disk_path).percent))))

            now = time.monotonic()
            net = psutil.net_io_counters()
            down_bps = 0.0
            up_bps = 0.0
            if self._last_net_bytes is not None:
                prev_recv, prev_sent, prev_t = self._last_net_bytes
                dt = max(0.1, now - prev_t)
                down_bps = max(0.0, (net.bytes_recv - prev_recv) / dt)
                up_bps = max(0.0, (net.bytes_sent - prev_sent) / dt)
            self._last_net_bytes = (net.bytes_recv, net.bytes_sent, now)

            battery_pct: int | None = None
            battery_plugged: bool | None = None
            try:
                bat = psutil.sensors_battery()
                if bat is not None:
                    battery_pct = max(0, min(100, int(round(bat.percent))))
                    battery_plugged = bool(bat.power_plugged)
            except Exception:
                pass

            if (self._cycle_count % 5) == 0:
                self._refresh_temp_async()
            self._cycle_count += 1

            m4_label, m4_val, m4_pct, m4_warn = self._build_metric4(self._cached_temp_c, battery_pct)
            snapshot = {
                "online": True,
                "source": "local",
                "cpu_pct": cpu_pct,
                "ram_pct": ram_pct,
                "disk_pct": disk_pct,
                "temp_c": self._cached_temp_c,
                "battery_pct": battery_pct,
                "battery_plugged": battery_plugged,
                "metric4_label": m4_label,
                "metric4_val": m4_val,
                "metric4_pct": m4_pct,
                "metric4_warn": m4_warn,
                "net_down_bps": int(down_bps),
                "net_up_bps": int(up_bps),
                "net_down_text": _format_rate(down_bps),
                "net_up_text": _format_rate(up_bps),
                "ts": int(time.time()),
            }
            with self._lock:
                self._stats = snapshot
        except Exception:
            pass

    def _poll_loop(self) -> None:
        while True:
            self._collect_once()
            time.sleep(2.0)

    def update_pushed(self, payload: dict[str, Any]) -> None:
        cpu_pct = max(0, min(100, int(payload.get("cpu_pct", 0) or 0)))
        ram_pct = max(0, min(100, int(payload.get("ram_pct", 0) or 0)))
        disk_pct = max(0, min(100, int(payload.get("disk_pct", 0) or 0)))
        raw_temp = payload.get("temp_c")
        temp_c = int(round(float(raw_temp))) if raw_temp is not None else None
        raw_bat = payload.get("battery_pct")
        battery_pct = max(0, min(100, int(round(float(raw_bat))))) if raw_bat is not None else None
        m4_label, m4_val, m4_pct, m4_warn = self._build_metric4(temp_c, battery_pct)
        if payload.get("metric4_label"):
            m4_label = str(payload["metric4_label"])[:12]
        if payload.get("metric4_val"):
            m4_val = str(payload["metric4_val"])[:12]
        if payload.get("metric4_pct") is not None:
            m4_pct = max(0, min(100, int(payload["metric4_pct"])))
        if payload.get("metric4_warn") is not None:
            m4_warn = bool(payload["metric4_warn"])

        down_bps = max(0.0, float(payload.get("net_down_bps", 0) or 0))
        up_bps = max(0.0, float(payload.get("net_up_bps", 0) or 0))
        pushed = {
            "online": True,
            "source": "push",
            "cpu_pct": cpu_pct,
            "ram_pct": ram_pct,
            "disk_pct": disk_pct,
            "temp_c": temp_c,
            "battery_pct": battery_pct,
            "battery_plugged": payload.get("battery_plugged"),
            "metric4_label": m4_label,
            "metric4_val": m4_val,
            "metric4_pct": m4_pct,
            "metric4_warn": m4_warn,
            "net_down_bps": int(down_bps),
            "net_up_bps": int(up_bps),
            "net_down_text": str(payload.get("net_down_text") or _format_rate(down_bps)),
            "net_up_text": str(payload.get("net_up_text") or _format_rate(up_bps)),
            "ts": int(time.time()),
        }
        with self._lock:
            self._pushed_stats = pushed
            self._pushed_at = time.monotonic()

    def get_stats(self) -> dict[str, Any]:
        self.start()
        with self._lock:
            if self._pushed_stats is not None and (time.monotonic() - self._pushed_at) <= 12.0:
                return dict(self._pushed_stats)
            return dict(self._stats)


pc_monitor = PcMonitorService()
