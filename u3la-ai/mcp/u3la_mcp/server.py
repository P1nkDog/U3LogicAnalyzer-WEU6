"""Standard stdio MCP Server exposing u3la-engine tools to AI agents."""

from __future__ import annotations

from pathlib import Path
from typing import Any

try:
    from mcp.server.fastmcp import FastMCP  # mcp 1.x
except ImportError:
    from mcp.server.mcpserver import MCPServer as FastMCP  # mcp 2.x

from .engine_client import EngineClient, log_stderr
from .session_store import SessionStore
from .waveform_render import render_waveform_png


mcp = FastMCP("u3la-logic-analyzer")
_engine = EngineClient()
_store = SessionStore()


def get_engine() -> EngineClient:
    return _engine


def get_store() -> SessionStore:
    return _store


def _missing_capture_error(capture_id: str) -> dict[str, Any]:
    return {
        "ok": False,
        "error": "CAPTURE_NOT_FOUND",
        "message": f"Unknown capture_id '{capture_id}'. Call la_list_captures() to inspect active sessions.",
    }


@mcp.tool()
def la_info(driver: str = "wch-ch32h417", conn: str | None = None) -> dict[str, Any]:
    """Query connected CH32H417WEU6 (or demo) logic analyzer hardware capabilities, USB speed, firmware version, and DAC threshold."""
    return _engine.info(driver=driver, conn=conn)


@mcp.tool()
def la_capture(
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
    aliases: dict[str, str] | None = None,
) -> dict[str, Any]:
    """Capture logic or ADC waveform into the managed LRU .sr cache and return a capture_id, QPC timing anchor, trust envelope, and channel health summary."""
    cid = _store.next_capture_id()
    out_sr = _store.allocate_managed_sr_path(cid)

    resolved_keep = _store.resolve_channel_list(keep_channels, aliases or {}) if keep_channels else None

    res = _engine.capture(
        out_sr,
        mode=mode,
        samplerate=samplerate,
        duration_ms=duration_ms,
        samples=samples,
        channels=channels,
        keep_channels=resolved_keep,
        threshold_v=threshold_v,
        trigger=trigger,
        pretrigger_pct=pretrigger_pct,
        timeout_ms=timeout_ms,
        adc_channel=adc_channel,
        adc_bits=adc_bits,
        adc_ratio=adc_ratio,
        driver=driver,
    )
    if not res.get("ok"):
        return res

    session = _store.register(
        out_sr,
        managed=True,
        capture_id=cid,
        samplerate_hz=res.get("samplerate_hz"),
        timing=res.get("timing"),
        trust=res.get("trust"),
        aliases=aliases,
    )
    res["capture_id"] = session.capture_id
    res["file_path"] = str(session.file_path)
    return _store.annotate_result(res, session.aliases)


@mcp.tool()
def la_register_capture(
    file_path: str,
    aliases: dict[str, str] | None = None,
) -> dict[str, Any]:
    """Register an existing offline .sr file into the session store and assign a capture_id (original file is never deleted on LRU eviction)."""
    p = Path(file_path).resolve()
    if not p.is_file():
        return {
            "ok": False,
            "error": "FILE_NOT_FOUND",
            "message": f"Capture file does not exist: {p}",
        }

    session = _store.register(p, managed=False, aliases=aliases)
    return {
        "ok": True,
        **session.to_summary(),
    }


@mcp.tool()
def la_list_captures() -> dict[str, Any]:
    """List all active .sr capture sessions currently tracked in the LRU session store."""
    captures = _store.list_all()
    return {
        "ok": True,
        "cache_dir": str(_store.cache_dir),
        "max_entries": _store.max_entries,
        "count": len(captures),
        "captures": captures,
    }


@mcp.tool()
def la_set_aliases(capture_id: str, aliases: dict[str, str]) -> dict[str, Any]:
    """Bind or update semantic pin aliases (e.g. {'D0': 'TP_SCL', 'D1': 'TP_SDA'}) for a capture session."""
    session = _store.set_aliases(capture_id, aliases)
    if session is None:
        return _missing_capture_error(capture_id)
    return {
        "ok": True,
        "capture_id": session.capture_id,
        "aliases": dict(session.aliases),
    }


@mcp.tool()
def la_discover(
    capture_id: str,
    start_ms: float | None = None,
    end_ms: float | None = None,
) -> dict[str, Any]:
    """Run blind 16-channel profiling, I2C/SPI/UART protocol candidate scoring, and burst causality timeline on a capture."""
    session = _store.get(capture_id)
    if session is None:
        return _missing_capture_error(capture_id)

    res = _engine.discover(session.file_path, start_ms=start_ms, end_ms=end_ms)
    if res.get("ok") and res.get("samplerate_hz") and not session.samplerate_hz:
        session.samplerate_hz = res.get("samplerate_hz")
    res["capture_id"] = session.capture_id
    return _store.annotate_result(res, session.aliases)


@mcp.tool()
def la_measure(
    capture_id: str,
    channels: str | None = None,
    start_ms: float | None = None,
    end_ms: float | None = None,
    delay: str | None = None,
) -> dict[str, Any]:
    """Measure pulse widths, periods, frequencies, and inter-channel edge delays (supports channel semantic aliases).

    Note: `delay` must include explicit edge qualifiers on both endpoints in the form
    `<chA:rising|falling|edge->chB:rising|falling|edge>`, e.g. `D3:falling->D0:falling`
    or `TP_INT:falling->TP_SCL:falling`.
    """
    session = _store.get(capture_id)
    if session is None:
        return _missing_capture_error(capture_id)

    resolved_channels = _store.resolve_channel_list(channels, session.aliases)
    resolved_delay = _store.resolve_delay_spec(delay, session.aliases)

    res = _engine.measure(
        session.file_path,
        channels=resolved_channels,
        start_ms=start_ms,
        end_ms=end_ms,
        delay=resolved_delay,
    )
    res["capture_id"] = session.capture_id
    return _store.annotate_result(res, session.aliases)


@mcp.tool()
def la_decode(
    capture_id: str,
    decoder: str,
    channels: str,
    options: str | None = None,
    start_ms: float | None = None,
    end_ms: float | None = None,
    offset: int = 0,
    limit: int = 200,
    raw: bool = False,
) -> dict[str, Any]:
    """Decode protocols via libsigrokdecode (132 decoders) with I2C/UART transaction aggregation and alias-aware channel mapping."""
    session = _store.get(capture_id)
    if session is None:
        return _missing_capture_error(capture_id)

    resolved_mapping = _store.resolve_channel_mapping(channels, session.aliases)
    res = _engine.decode(
        session.file_path,
        decoder=decoder,
        channels=resolved_mapping,
        options=options,
        start_ms=start_ms,
        end_ms=end_ms,
        offset=offset,
        limit=limit,
        raw=raw,
    )
    res["capture_id"] = session.capture_id
    res["resolved_channels"] = resolved_mapping
    return _store.annotate_result(res, session.aliases)


@mcp.tool()
def la_slice(
    capture_id: str,
    start_ms: float,
    end_ms: float,
    channels: str | None = None,
    max_events: int = 2000,
) -> dict[str, Any]:
    """Export compressed digital edge transition events for a time window and channel subset (supports channel semantic aliases)."""
    session = _store.get(capture_id)
    if session is None:
        return _missing_capture_error(capture_id)

    resolved_channels = _store.resolve_channel_list(channels, session.aliases)
    res = _engine.slice(
        session.file_path,
        start_ms=start_ms,
        end_ms=end_ms,
        channels=resolved_channels,
        max_events=max_events,
    )
    res["capture_id"] = session.capture_id
    return _store.annotate_result(res, session.aliases)


@mcp.tool()
def la_render_png(
    capture_id: str,
    start_ms: float,
    end_ms: float,
    channels: str | None = None,
    decoder: str | None = None,
    decoder_channels: str | None = None,
    decoder_options: str | None = None,
    output_path: str | None = None,
    width: int = 1400,
) -> dict[str, Any]:
    """Render a crisp dark-theme PNG waveform view for a time window, optionally overlaying decoded protocol transaction bars."""
    session = _store.get(capture_id)
    if session is None:
        return _missing_capture_error(capture_id)

    resolved_channels = _store.resolve_channel_list(channels, session.aliases)
    ch_order = [c.strip() for c in resolved_channels.split(",") if c.strip()] if resolved_channels else None

    # Use a generous event cap for visual rendering
    slice_res = _engine.slice(
        session.file_path,
        start_ms=start_ms,
        end_ms=end_ms,
        channels=resolved_channels,
        max_events=20000,
    )
    if not slice_res.get("ok"):
        return slice_res

    decode_res: dict[str, Any] | None = None
    if decoder and decoder_channels:
        resolved_dec_map = _store.resolve_channel_mapping(decoder_channels, session.aliases)
        # Decode from start of capture up to end_ms so stateful decoders (I2C/SPI/UART)
        # preserve idle/framing context across narrow zoom windows; the renderer filters
        # overlay pills strictly to [start_ms, end_ms].
        decode_res = _engine.decode(
            session.file_path,
            decoder=decoder,
            channels=resolved_dec_map,
            options=decoder_options,
            start_ms=None,
            end_ms=end_ms,
            limit=500,
        )

    out_file = Path(output_path) if output_path else _store.allocate_render_path(session.capture_id)
    title = f"{session.capture_id} — {session.file_path.name}"
    render_res = render_waveform_png(
        slice_res,
        out_file,
        title=title,
        channels_order=ch_order,
        aliases=session.aliases,
        decode_data=decode_res,
        width=width,
    )
    render_res["capture_id"] = session.capture_id
    return render_res


def main() -> None:
    log_stderr("Starting u3la-logic-analyzer MCP server (stdio)...")
    mcp.run(transport="stdio")


if __name__ == "__main__":
    main()
