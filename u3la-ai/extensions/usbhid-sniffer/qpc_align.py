"""Microsecond-level QPC time anchor utilities and HID-to-logic waveform alignment."""

from __future__ import annotations

import ctypes
import json
import os
import statistics
import time
from typing import Any


def query_qpc_frequency() -> int:
    """Return Windows QueryPerformanceFrequency (Hz); fallback to 1e9 on non-Windows."""
    if os.name == "nt":
        freq = ctypes.c_int64()
        if ctypes.windll.kernel32.QueryPerformanceFrequency(ctypes.byref(freq)):
            return int(freq.value)
    return 1_000_000_000


def query_qpc_counter() -> int:
    """Return Windows QueryPerformanceCounter ticks; fallback to perf_counter_ns."""
    if os.name == "nt":
        counter = ctypes.c_int64()
        if ctypes.windll.kernel32.QueryPerformanceCounter(ctypes.byref(counter)):
            return int(counter.value)
    return time.perf_counter_ns()


def qpc_ticks_to_us(delta_ticks: int, qpc_frequency_hz: int) -> float:
    if qpc_frequency_hz <= 0:
        raise ValueError("qpc_frequency_hz must be positive")
    return (float(delta_ticks) * 1_000_000.0) / float(qpc_frequency_hz)


def align_hid_to_logic(
    la_timing: dict[str, Any],
    hid_events: list[dict[str, Any]],
    logic_events_ms: list[float],
    *,
    anchor_mode: str = "first_packet",
) -> dict[str, Any]:
    """Map external HID QPC timestamps onto the logic analyzer waveform time axis (ms/us)
    and compute end-to-end latency from each logic bus event to the earliest subsequent HID report.

    Parameters
    ----------
    la_timing:
        Timing anchor dict from `u3la-engine capture` (requires `qpc_frequency_hz`,
        `qpc_before_start`, `qpc_first_packet`).
    hid_events:
        List of external HID event dicts, each containing `qpc_ticks` (and optional `seq`, `data_hex`).
    logic_events_ms:
        Timestamps (in ms) of logic analyzer bus events (e.g. FPC INT falling edges or I2C transfers).
    anchor_mode:
        'first_packet' (default, uses `qpc_first_packet` if > 0 else `qpc_before_start`)
        or 'before_start'.
    """
    freq_hz = int(la_timing.get("qpc_frequency_hz", 0))
    if freq_hz <= 0:
        return {
            "ok": False,
            "error": "INVALID_QPC_FREQUENCY",
            "message": "la_timing.qpc_frequency_hz must be a positive integer.",
        }

    qpc_first = int(la_timing.get("qpc_first_packet", 0))
    qpc_before = int(la_timing.get("qpc_before_start", 0))
    if anchor_mode == "first_packet" and qpc_first > 0:
        anchor_ticks = qpc_first
        anchor_used = "qpc_first_packet"
    else:
        anchor_ticks = qpc_before
        anchor_used = "qpc_before_start"

    aligned_hid: list[dict[str, Any]] = []
    for idx, ev in enumerate(hid_events):
        ticks = int(ev["qpc_ticks"])
        rel_us = qpc_ticks_to_us(ticks - anchor_ticks, freq_hz)
        aligned_hid.append({
            "seq": int(ev.get("seq", idx)),
            "qpc_ticks": ticks,
            "la_time_us": round(rel_us, 3),
            "la_time_ms": round(rel_us / 1000.0, 6),
            "length": int(ev.get("length", 0)),
            "data_hex": str(ev.get("data_hex", "")),
        })

    aligned_hid.sort(key=lambda item: item["la_time_us"])

    pairs: list[dict[str, Any]] = []
    latencies_us: list[float] = []
    for logic_ms in logic_events_ms:
        logic_us = float(logic_ms) * 1000.0
        matched = next((h for h in aligned_hid if h["la_time_us"] >= logic_us), None)
        if matched is not None:
            lat_us = round(matched["la_time_us"] - logic_us, 3)
            latencies_us.append(lat_us)
            pairs.append({
                "logic_time_ms": round(float(logic_ms), 6),
                "hid_seq": matched["seq"],
                "hid_time_ms": matched["la_time_ms"],
                "latency_us": lat_us,
            })
        else:
            pairs.append({
                "logic_time_ms": round(float(logic_ms), 6),
                "hid_seq": None,
                "hid_time_ms": None,
                "latency_us": None,
            })

    stats: dict[str, Any]
    if latencies_us:
        stats = {
            "matched_count": len(latencies_us),
            "unmatched_count": len(logic_events_ms) - len(latencies_us),
            "min_us": round(min(latencies_us), 3),
            "avg_us": round(sum(latencies_us) / len(latencies_us), 3),
            "p50_us": round(statistics.median(latencies_us), 3),
            "max_us": round(max(latencies_us), 3),
        }
    else:
        stats = {
            "matched_count": 0,
            "unmatched_count": len(logic_events_ms),
            "min_us": None,
            "avg_us": None,
            "p50_us": None,
            "max_us": None,
        }

    return {
        "ok": True,
        "qpc_frequency_hz": freq_hz,
        "anchor_used": anchor_used,
        "anchor_ticks": anchor_ticks,
        "aligned_hid_events": aligned_hid,
        "event_pairs": pairs,
        "latency_stats_us": stats,
    }


if __name__ == "__main__":
    # Quick standalone QPC verification
    freq = query_qpc_frequency()
    t0 = query_qpc_counter()
    sample_timing = {
        "qpc_frequency_hz": 10_000_000,
        "qpc_before_start": 100_000_000,
        "qpc_first_packet": 100_001_000,
        "qpc_after_stop": 100_201_000,
        "unix_start_us": int(time.time() * 1_000_000),
    }
    # Logic events at 2.000 ms, 3.000 ms, 4.000 ms; HID arrives 350 us, 420 us, 380 us later
    sample_hid = [
        {"seq": 0, "qpc_ticks": 100_001_000 + 23_500, "length": 8, "data_hex": "01 A5 5A 00 00 00 00 00"},
        {"seq": 1, "qpc_ticks": 100_001_000 + 34_200, "length": 8, "data_hex": "01 A6 5B 00 00 00 00 00"},
        {"seq": 2, "qpc_ticks": 100_001_000 + 43_800, "length": 8, "data_hex": "01 A7 5C 00 00 00 00 00"},
    ]
    res = align_hid_to_logic(sample_timing, sample_hid, [2.0, 3.0, 4.0])
    res["host_qpc_frequency_hz"] = freq
    res["host_qpc_sample_ticks"] = t0
    print(json.dumps(res, indent=2))
