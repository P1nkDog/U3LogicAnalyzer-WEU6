"""Subprocess IPC client wrapping the pure-C u3la-engine CLI."""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any


_RATE_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([kKmMgG]?)(?:[hH][zZ])?\s*$")


def _parse_rate_hz(rate: str | int | float | None) -> float | None:
    if rate is None:
        return None
    if isinstance(rate, (int, float)):
        return float(rate) if rate > 0 else None
    m = _RATE_RE.match(str(rate))
    if not m:
        return None
    val = float(m.group(1))
    unit = m.group(2).lower()
    mult = {"": 1.0, "k": 1e3, "m": 1e6, "g": 1e9}[unit]
    hz = val * mult
    return hz if hz > 0 else None


class EngineClient:
    """Safe, structured JSON IPC wrapper for u3la-engine.exe."""

    def __init__(self, engine_bin: str | Path | None = None, timeout_s: float = 120.0) -> None:
        self._explicit_bin = Path(engine_bin) if engine_bin else None
        self._timeout_s = timeout_s

    def resolve_engine_bin(self) -> Path | None:
        """Locate u3la-engine binary by priority: env -> explicit -> common local paths -> PATH."""
        env_bin = os.environ.get("U3LA_ENGINE_BIN", "").strip()
        if env_bin:
            p = Path(env_bin)
            if p.is_file():
                return p

        if self._explicit_bin and self._explicit_bin.is_file():
            return self._explicit_bin

        exe_name = "u3la-engine.exe" if os.name == "nt" else "u3la-engine"
        module_dir = Path(__file__).resolve().parent
        u3la_ai_dir = module_dir.parent.parent  # .../u3la-ai
        candidates = [
            u3la_ai_dir / "engine" / "build" / exe_name,
            u3la_ai_dir / "engine" / "build" / "Release" / exe_name,
            u3la_ai_dir / "bin" / exe_name,
            Path.cwd() / exe_name,
        ]
        for cand in candidates:
            if cand.is_file():
                return cand

        which_path = shutil.which(exe_name) or shutil.which("u3la-engine")
        if which_path:
            return Path(which_path)

        return None

    def _run(self, args: list[str], timeout_s: float | None = None) -> dict[str, Any]:
        """Execute u3la-engine and strictly parse stdout JSON without raising."""
        engine_path = self.resolve_engine_bin()
        if engine_path is None:
            return {
                "ok": False,
                "error": "ENGINE_NOT_FOUND",
                "message": (
                    "Could not locate u3la-engine executable. "
                    "Set U3LA_ENGINE_BIN environment variable to the full path of u3la-engine.exe."
                ),
            }

        cmd = [str(engine_path), *args]
        effective_timeout = timeout_s if timeout_s is not None else self._timeout_s

        try:
            proc = subprocess.run(
                cmd,
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
                timeout=effective_timeout,
                cwd=str(engine_path.parent),
            )
        except subprocess.TimeoutExpired as exc:
            return {
                "ok": False,
                "error": "ENGINE_TIMEOUT",
                "message": f"u3la-engine timed out after {effective_timeout:.1f}s.",
                "command": args[:2],
                "engine_stderr": (exc.stderr or "") if isinstance(exc.stderr, str) else "",
            }
        except OSError as exc:
            return {
                "ok": False,
                "error": "ENGINE_EXEC_FAILED",
                "message": f"Failed to execute u3la-engine: {exc}",
                "engine_path": str(engine_path),
            }

        stdout_text = (proc.stdout or "").strip()
        stderr_text = (proc.stderr or "").strip()

        if not stdout_text:
            return {
                "ok": False,
                "error": "ENGINE_EMPTY_STDOUT",
                "message": f"u3la-engine exited with code {proc.returncode} and empty stdout.",
                "exit_code": proc.returncode,
                "engine_stderr": stderr_text,
            }

        try:
            payload = json.loads(stdout_text)
        except json.JSONDecodeError as exc:
            return {
                "ok": False,
                "error": "ENGINE_INVALID_JSON",
                "message": f"Failed to parse u3la-engine stdout as JSON: {exc}",
                "exit_code": proc.returncode,
                "raw_stdout_preview": stdout_text[:500],
                "engine_stderr": stderr_text,
            }

        if not isinstance(payload, dict):
            return {
                "ok": False,
                "error": "ENGINE_UNEXPECTED_JSON",
                "message": "u3la-engine returned non-object JSON.",
                "exit_code": proc.returncode,
                "engine_stderr": stderr_text,
            }

        if stderr_text:
            payload["engine_stderr"] = stderr_text
        if proc.returncode != 0 and payload.get("ok") is True:
            payload["ok"] = False
            payload["exit_code"] = proc.returncode
        return payload

    def info(self, driver: str = "wch-ch32h417", conn: str | None = None) -> dict[str, Any]:
        args = ["info", "--driver", driver]
        if conn:
            args.extend(["--conn", conn])
        return self._run(args)

    def capture(
        self,
        output_path: str | Path,
        *,
        mode: str = "logic",
        samplerate: str = "20M",
        duration_ms: float | None = 100.0,
        samples: int | None = None,
        channels: int = 16,
        keep_channels: str | None = None,
        threshold_v: float | None = None,
        trigger: str | None = None,
        pretrigger_pct: int = 10,
        timeout_ms: int = 3000,
        adc_channel: int = 0,
        adc_bits: int = 10,
        adc_ratio: float = 1.0,
        driver: str = "wch-ch32h417",
    ) -> dict[str, Any]:
        args = [
            "capture",
            "--driver",
            driver,
            "--mode",
            mode,
            "--samplerate",
            str(samplerate),
            "--output",
            str(output_path),
        ]
        if samples is not None:
            args.extend(["--samples", str(int(samples))])
        elif duration_ms is not None:
            args.extend(["--duration-ms", f"{float(duration_ms):g}"])

        if mode == "logic":
            args.extend(["--channels", str(int(channels))])
            if keep_channels:
                args.extend(["--keep-channels", keep_channels])
            if threshold_v is not None:
                args.extend(["--threshold-v", f"{float(threshold_v):.4f}"])
            if trigger:
                args.extend(["--trigger", trigger])
                args.extend(["--pretrigger-pct", str(int(pretrigger_pct))])
        elif mode == "adc":
            args.extend(["--adc-channel", str(int(adc_channel))])
            args.extend(["--adc-bits", str(int(adc_bits))])
            args.extend(["--adc-ratio", f"{float(adc_ratio):g}"])

        if timeout_ms is not None:
            args.extend(["--timeout-ms", str(int(timeout_ms))])

        # Allow generous subprocess timeout beyond trigger wait + estimated capture duration
        est_capture_s = 0.0
        if samples is not None:
            rate_hz = _parse_rate_hz(samplerate)
            if rate_hz:
                est_capture_s = float(samples) / rate_hz
        elif duration_ms is not None:
            est_capture_s = float(duration_ms) / 1000.0

        run_timeout = max(
            self._timeout_s,
            ((timeout_ms or 0) / 1000.0) + est_capture_s + 60.0,
        )
        return self._run(args, timeout_s=run_timeout)

    def discover(
        self,
        file_path: str | Path,
        *,
        start_ms: float | None = None,
        end_ms: float | None = None,
    ) -> dict[str, Any]:
        args = ["discover", str(file_path)]
        if start_ms is not None:
            args.extend(["--start-ms", f"{float(start_ms):.6f}"])
        if end_ms is not None:
            args.extend(["--end-ms", f"{float(end_ms):.6f}"])
        return self._run(args)

    def measure(
        self,
        file_path: str | Path,
        *,
        channels: str | None = None,
        start_ms: float | None = None,
        end_ms: float | None = None,
        delay: str | None = None,
    ) -> dict[str, Any]:
        args = ["measure", str(file_path)]
        if channels:
            args.extend(["--channels", channels])
        if start_ms is not None:
            args.extend(["--start-ms", f"{float(start_ms):.6f}"])
        if end_ms is not None:
            args.extend(["--end-ms", f"{float(end_ms):.6f}"])
        if delay:
            args.extend(["--delay", delay])
        return self._run(args)

    def decode(
        self,
        file_path: str | Path,
        *,
        decoder: str,
        channels: str,
        options: str | None = None,
        start_ms: float | None = None,
        end_ms: float | None = None,
        offset: int = 0,
        limit: int = 200,
        raw: bool = False,
    ) -> dict[str, Any]:
        args = [
            "decode",
            str(file_path),
            "--decoder",
            decoder,
            "--channels",
            channels,
            "--offset",
            str(int(offset)),
            "--limit",
            str(int(limit)),
        ]
        if options:
            args.extend(["--options", options])
        if start_ms is not None:
            args.extend(["--start-ms", f"{float(start_ms):.6f}"])
        if end_ms is not None:
            args.extend(["--end-ms", f"{float(end_ms):.6f}"])
        if raw:
            args.append("--raw")
        return self._run(args)

    def slice(
        self,
        file_path: str | Path,
        *,
        start_ms: float,
        end_ms: float,
        channels: str | None = None,
        max_events: int = 2000,
    ) -> dict[str, Any]:
        args = [
            "slice",
            str(file_path),
            "--start-ms",
            f"{float(start_ms):.6f}",
            "--end-ms",
            f"{float(end_ms):.6f}",
            "--max-events",
            str(int(max_events)),
        ]
        if channels:
            args.extend(["--channels", channels])
        return self._run(args)


def log_stderr(msg: str) -> None:
    """Write diagnostic message strictly to stderr to avoid polluting MCP stdio."""
    print(f"[u3la-mcp] {msg}", file=sys.stderr, flush=True)
