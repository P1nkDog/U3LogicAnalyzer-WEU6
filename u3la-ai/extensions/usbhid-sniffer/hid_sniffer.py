"""Independent USB HID sniffer CLI skeleton with Windows QPC time anchoring.

Completely decoupled from `u3la-ai/engine/` and `u3la-ai/mcp/`.
Supports `--mock-test` for hardware-free verification and optional lazy `hidapi` import for live capture.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
import time
from typing import Any

from qpc_align import query_qpc_counter, query_qpc_frequency


def _parse_hex_u16(val: str) -> int:
    return int(val, 16) if val.lower().startswith("0x") else int(val, 10)


def run_mock_capture(vid: int, pid: int, duration_ms: float) -> dict[str, Any]:
    """Generate deterministic QPC-anchored mock HID report trace for offline alignment testing."""
    freq_hz = query_qpc_frequency()
    unix_start_us = int(time.time() * 1_000_000)
    qpc_before = query_qpc_counter()

    # Simulate 100 us startup overhead + 3 periodic HID reports (at 2.35 ms, 3.42 ms, 4.38 ms)
    ticks_per_us = freq_hz / 1_000_000.0
    qpc_first = qpc_before + int(round(100.0 * ticks_per_us))
    offsets_us = [2350.0, 3420.0, 4380.0]
    payloads = [
        "01 A5 5A 10 20 00 00 00",
        "01 A6 5B 12 22 00 00 00",
        "01 A7 5C 14 24 00 00 00",
    ]
    hid_events: list[dict[str, Any]] = []
    for idx, (off_us, hex_str) in enumerate(zip(offsets_us, payloads)):
        hid_events.append({
            "seq": idx,
            "qpc_ticks": qpc_first + int(round(off_us * ticks_per_us)),
            "report_id": 1,
            "length": 8,
            "data_hex": hex_str,
            "note": "mock_hid_report",
        })

    qpc_after = qpc_first + int(round(max(duration_ms, 5.0) * 1000.0 * ticks_per_us))
    return {
        "schema_version": "1.0",
        "source": "usbhid-sniffer-mock",
        "device": {
            "vid": f"0x{vid:04X}",
            "pid": f"0x{pid:04X}",
            "product": "Mock HID Device (8kHz/1kHz Test)",
        },
        "timing": {
            "qpc_frequency_hz": freq_hz,
            "qpc_before_start": qpc_before,
            "qpc_first_packet": qpc_first,
            "qpc_after_stop": qpc_after,
            "unix_start_us": unix_start_us,
        },
        "hid_events": hid_events,
    }


def run_live_capture(vid: int, pid: int, duration_ms: float) -> dict[str, Any]:
    """Capture live USB HID input reports using optional lazy-loaded `hid` (hidapi) library."""
    try:
        import hid  # type: ignore[import-not-found]
    except ImportError:
        return {
            "ok": False,
            "error": "HIDAPI_NOT_INSTALLED",
            "message": "Optional dependency 'hidapi' is not installed. Run `pip install hidapi` or use `--mock-test`.",
        }

    freq_hz = query_qpc_frequency()
    unix_start_us = int(time.time() * 1_000_000)
    qpc_before = query_qpc_counter()
    qpc_first = 0
    hid_events: list[dict[str, Any]] = []

    dev = hid.device()
    try:
        dev.open(vid, pid)
        dev.set_nonblocking(True)
        product = dev.get_product_string() or "Unknown HID Device"
        deadline = time.perf_counter() + (duration_ms / 1000.0)
        seq = 0
        while time.perf_counter() < deadline:
            data = dev.read(64)
            if data:
                now_qpc = query_qpc_counter()
                if qpc_first == 0:
                    qpc_first = now_qpc
                hid_events.append({
                    "seq": seq,
                    "qpc_ticks": now_qpc,
                    "report_id": int(data[0]) if data else 0,
                    "length": len(data),
                    "data_hex": " ".join(f"{b:02X}" for b in data),
                })
                seq += 1
            else:
                time.sleep(0.0002)
    except OSError as exc:
        return {
            "ok": False,
            "error": "HID_OPEN_OR_READ_FAILED",
            "message": str(exc),
        }
    finally:
        try:
            dev.close()
        except Exception:
            pass

    qpc_after = query_qpc_counter()
    return {
        "schema_version": "1.0",
        "source": "usbhid-sniffer",
        "device": {
            "vid": f"0x{vid:04X}",
            "pid": f"0x{pid:04X}",
            "product": product,
        },
        "timing": {
            "qpc_frequency_hz": freq_hz,
            "qpc_before_start": qpc_before,
            "qpc_first_packet": qpc_first,
            "qpc_after_stop": qpc_after,
            "unix_start_us": unix_start_us,
        },
        "hid_events": hid_events,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Independent QPC-anchored USB HID sniffer (decoupled extension for u3la-ai)."
    )
    parser.add_argument("--vid", default="0x054C", help="USB Vendor ID (hex or dec, default 0x054C)")
    parser.add_argument("--pid", default="0x0CE6", help="USB Product ID (hex or dec, default 0x0CE6)")
    parser.add_argument("--duration-ms", type=float, default=100.0, help="Capture duration in ms")
    parser.add_argument("--output", type=str, default=None, help="Output JSON file path (stdout if omitted)")
    parser.add_argument("--mock-test", action="store_true", help="Run hardware-free mock capture")
    args = parser.parse_args(argv)

    vid = _parse_hex_u16(args.vid)
    pid = _parse_hex_u16(args.pid)

    result = (
        run_mock_capture(vid, pid, args.duration_ms)
        if args.mock_test
        else run_live_capture(vid, pid, args.duration_ms)
    )

    encoded = json.dumps(result, indent=2, ensure_ascii=False)
    if args.output:
        out_path = Path(args.output)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(encoded + "\n", encoding="utf-8")
    else:
        print(encoded)

    return 0 if result.get("ok", True) else 1


if __name__ == "__main__":
    sys.exit(main())
