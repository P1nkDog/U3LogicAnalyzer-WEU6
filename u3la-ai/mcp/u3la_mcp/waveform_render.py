"""High-contrast dark engineering digital waveform PNG renderer using Pillow."""

from __future__ import annotations

import math
from pathlib import Path
from typing import Any

from PIL import Image, ImageDraw, ImageFont

from .session_store import normalize_physical_channel


# Dark engineering palette
BG_COLOR = (13, 17, 23, 255)
HEADER_BG = (22, 27, 34, 255)
GUTTER_BG = (18, 23, 31, 255)
ROW_ALT_BG = (16, 21, 29, 255)
BORDER_COLOR = (48, 54, 61, 255)
ROW_DIVIDER = (31, 38, 48, 255)
GRID_COLOR = (36, 44, 56, 255)
TEXT_PRIMARY = (230, 237, 243, 255)
TEXT_SECONDARY = (139, 148, 158, 255)
TEXT_MUTED = (110, 118, 129, 255)

CHANNEL_COLORS = [
    (88, 166, 255),   # Cyan-Blue
    (63, 185, 80),    # Emerald
    (240, 136, 62),   # Amber
    (188, 140, 255),  # Violet
    (247, 120, 186),  # Pink
    (57, 197, 207),   # Teal
    (227, 179, 65),   # Gold
    (255, 123, 114),  # Coral
]

DECODE_COLORS = {
    "write": (56, 139, 253),   # Blue
    "read": (46, 160, 67),     # Green
    "uart": (210, 153, 34),    # Gold
    "default": (163, 113, 247),  # Purple
}


def _load_font(size: int, bold: bool = False) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    """Load a crisp TrueType font on Windows/Linux/macOS with safe fallback."""
    candidates: list[str] = []
    if bold:
        candidates.extend([
            r"C:\Windows\Fonts\consolab.ttf",
            r"C:\Windows\Fonts\segoeuib.ttf",
            r"C:\Windows\Fonts\arialbd.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        ])
    else:
        candidates.extend([
            r"C:\Windows\Fonts\consola.ttf",
            r"C:\Windows\Fonts\segoeui.ttf",
            r"C:\Windows\Fonts\arial.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        ])
    for path in candidates:
        if Path(path).is_file():
            try:
                return ImageFont.truetype(path, size=size)
            except OSError:
                continue
    return ImageFont.load_default()


def _text_size(draw: ImageDraw.ImageDraw, text: str, font: Any) -> tuple[int, int]:
    bbox = draw.textbbox((0, 0), text, font=font)
    return int(bbox[2] - bbox[0]), int(bbox[3] - bbox[1])


def _nice_tick_step(span: float, target_ticks: int = 8) -> float:
    if span <= 0:
        return 1.0
    raw = span / max(2, target_ticks)
    exp = math.floor(math.log10(raw))
    base = 10.0 ** exp
    frac = raw / base
    if frac <= 1.0:
        nice = 1.0
    elif frac <= 2.0:
        nice = 2.0
    elif frac <= 2.5:
        nice = 2.5
    elif frac <= 5.0:
        nice = 5.0
    else:
        nice = 10.0
    return nice * base


def _format_time_label(t_ms: float, span_ms: float) -> str:
    if span_ms < 0.15:
        return f"{t_ms * 1000.0:.1f} us"
    if span_ms < 1.5:
        return f"{t_ms:.3f} ms"
    if span_ms < 20.0:
        return f"{t_ms:.2f} ms"
    return f"{t_ms:.1f} ms"


def _format_samplerate(hz: int | float | None) -> str:
    if not hz:
        return "N/A"
    hz = float(hz)
    if hz >= 1e6:
        val = hz / 1e6
        return f"{val:.3g} MHz"
    if hz >= 1e3:
        val = hz / 1e3
        return f"{val:.3g} kHz"
    return f"{hz:.0f} Hz"


def _extract_decode_items(
    decode_data: dict[str, Any] | None,
    win_start_ms: float,
    win_end_ms: float,
) -> tuple[str, list[dict[str, Any]]]:
    """Normalize decode output into renderable pills overlapping [win_start_ms, win_end_ms]."""
    if not decode_data or not decode_data.get("ok"):
        return "", []

    decoder_name = str(decode_data.get("decoder", "decode")).upper()
    items: list[dict[str, Any]] = []

    if isinstance(decode_data.get("transactions"), list):
        for tx in decode_data["transactions"]:
            s_ms = float(tx.get("start_ms", 0.0))
            e_ms = float(tx.get("end_ms", s_ms))
            if e_ms < win_start_ms or s_ms > win_end_ms:
                continue
            tx_type = str(tx.get("type", "")).lower()
            prefix = "W" if tx_type == "write" else ("R" if tx_type == "read" else tx_type.upper())
            addr = str(tx.get("address", "?"))
            data_bytes = [str(b).replace("0x", "").replace("0X", "") for b in tx.get("data", [])]
            acks = tx.get("acks", [])
            ack_tag = "ACK" if (acks and all(acks)) else ("NACK" if acks else "")
            data_str = " ".join(data_bytes)
            label = f"{prefix} {addr}: {data_str}".strip()
            if ack_tag:
                label = f"{label} [{ack_tag}]"
            color = DECODE_COLORS.get(tx_type, DECODE_COLORS["default"])
            items.append({
                "start_ms": s_ms,
                "end_ms": e_ms,
                "label": label,
                "color": color,
            })
        return f"{decoder_name} TX", items

    if isinstance(decode_data.get("frames"), list):
        for fr in decode_data["frames"]:
            s_ms = float(fr.get("start_ms", 0.0))
            e_ms = float(fr.get("end_ms", s_ms))
            if e_ms < win_start_ms or s_ms > win_end_ms:
                continue
            ch = str(fr.get("channel", "rx")).upper()
            ascii_txt = str(fr.get("ascii", "")).replace("\n", "\\n").replace("\r", "\\r")
            label = f'{ch}: "{ascii_txt}"' if ascii_txt else f"{ch}: {fr.get('hex', '')}"
            items.append({
                "start_ms": s_ms,
                "end_ms": e_ms,
                "label": label,
                "color": DECODE_COLORS["uart"],
            })
        return f"{decoder_name} FRAME", items

    if isinstance(decode_data.get("annotations"), list):
        for ann in decode_data["annotations"]:
            s_ms = float(ann.get("start_ms", 0.0))
            e_ms = float(ann.get("end_ms", s_ms))
            if e_ms < win_start_ms or s_ms > win_end_ms:
                continue
            text = str(ann.get("text", "")).strip()
            items.append({
                "start_ms": s_ms,
                "end_ms": e_ms,
                "label": text,
                "color": DECODE_COLORS["default"],
            })
        return f"{decoder_name} ANN", items

    return "", []


def _parse_channel_index(ch_name: str) -> int:
    norm = normalize_physical_channel(ch_name)
    if norm.startswith("D") and norm[1:].isdigit():
        return int(norm[1:])
    return 0


def render_waveform_png(
    slice_data: dict[str, Any],
    output_path: str | Path,
    *,
    title: str = "u3la Waveform",
    channels_order: list[str] | None = None,
    aliases: dict[str, str] | None = None,
    decode_data: dict[str, Any] | None = None,
    width: int = 1400,
) -> dict[str, Any]:
    """Render digital slice events + optional protocol decode bars into a crisp PNG."""
    aliases = aliases or {}
    width = max(800, min(4096, int(width)))

    win_start_ms = float(slice_data.get("window_start_ms", 0.0))
    win_end_ms = float(slice_data.get("window_end_ms", win_start_ms + 1.0))
    span_ms = max(1e-9, win_end_ms - win_start_ms)
    samplerate_hz = slice_data.get("samplerate_hz")
    initial_levels: dict[str, int] = dict(slice_data.get("initial_levels", {}))
    events: list[dict[str, Any]] = list(slice_data.get("events", []))

    # Determine channel ordering
    if channels_order:
        ch_list = [normalize_physical_channel(c) for c in channels_order]
        # Keep only channels present in initial_levels if available
        if initial_levels:
            ch_list = [c for c in ch_list if c in initial_levels] or list(initial_levels.keys())
    else:
        ch_list = sorted(initial_levels.keys(), key=_parse_channel_index)

    if not ch_list:
        return {
            "ok": False,
            "error": "NO_CHANNELS_TO_RENDER",
            "message": "Slice result contains no channels to render.",
        }

    decode_lane_title, decode_items = _extract_decode_items(decode_data, win_start_ms, win_end_ms)

    # Layout constants
    header_h = 46
    ruler_h = 30
    row_h = 64
    footer_h = 28
    gutter_w = 196
    right_pad = 24
    plot_x0 = gutter_w
    plot_x1 = width - right_pad
    plot_w = max(200, plot_x1 - plot_x0)

    font_title = _load_font(15, bold=True)
    font_sub = _load_font(12, bold=False)
    font_ch = _load_font(13, bold=True)
    font_ch_sub = _load_font(11, bold=False)
    font_ruler = _load_font(11, bold=False)
    font_pill = _load_font(12, bold=True)

    # Pre-layout decode items onto non-overlapping sub-tracks so labels never collide
    probe_img = Image.new("RGBA", (10, 10))
    probe_draw = ImageDraw.Draw(probe_img)

    def _t_to_x(t_ms: float) -> float:
        frac = (t_ms - win_start_ms) / span_ms
        return plot_x0 + max(0.0, min(1.0, frac)) * plot_w

    decode_tracks: list[list[dict[str, Any]]] = []
    if decode_items:
        # Sort by start time
        sorted_items = sorted(decode_items, key=lambda it: (it["start_ms"], it["end_ms"]))
        track_ends: list[float] = []
        for it in sorted_items:
            sx = _t_to_x(it["start_ms"])
            ex = _t_to_x(it["end_ms"])
            if ex - sx < 4.0:
                ex = min(float(plot_x1), sx + 4.0)
            tw, _ = _text_size(probe_draw, it["label"], font_pill)
            pill_w = max(ex - sx, tw + 16.0)
            # Center callout pill over [sx, ex] if wider than actual span, clamped to plot bounds
            if pill_w > (ex - sx):
                cx = (sx + ex) * 0.5
                px0 = max(float(plot_x0), min(float(plot_x1) - pill_w, cx - pill_w * 0.5))
                px1 = px0 + pill_w
                is_callout = True
            else:
                px0, px1 = sx, ex
                is_callout = False

            # Assign to first non-overlapping track (with 8 px gap)
            placed = False
            for t_idx, last_end in enumerate(track_ends):
                if px0 >= last_end + 8.0:
                    decode_tracks[t_idx].append({
                        **it,
                        "sx": sx,
                        "ex": ex,
                        "px0": px0,
                        "px1": px1,
                        "is_callout": is_callout,
                    })
                    track_ends[t_idx] = px1
                    placed = True
                    break
            if not placed:
                decode_tracks.append([{
                    **it,
                    "sx": sx,
                    "ex": ex,
                    "px0": px0,
                    "px1": px1,
                    "is_callout": is_callout,
                }])
                track_ends.append(px1)

    decode_track_h = 34
    decode_band_h = (16 + len(decode_tracks) * decode_track_h) if decode_tracks else 0
    total_h = header_h + ruler_h + len(ch_list) * row_h + decode_band_h + footer_h

    img = Image.new("RGBA", (width, total_h), BG_COLOR)
    overlay = Image.new("RGBA", (width, total_h), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)
    odraw = ImageDraw.Draw(overlay)

    # 1. Header bar
    draw.rectangle([(0, 0), (width, header_h)], fill=HEADER_BG)
    draw.line([(0, header_h), (width, header_h)], fill=BORDER_COLOR, width=1)
    draw.text((16, 8), title, fill=TEXT_PRIMARY, font=font_title)
    meta_str = (
        f"Rate: {_format_samplerate(samplerate_hz)}  |  "
        f"Window: {win_start_ms:.3f} .. {win_end_ms:.3f} ms  "
        f"(Span: {span_ms * 1000.0:.1f} us)" if span_ms < 1.0
        else f"Rate: {_format_samplerate(samplerate_hz)}  |  "
             f"Window: {win_start_ms:.3f} .. {win_end_ms:.3f} ms  "
             f"(Span: {span_ms:.3f} ms)"
    )
    mw, _ = _text_size(draw, meta_str, font_sub)
    draw.text((width - right_pad - mw, 14), meta_str, fill=TEXT_SECONDARY, font=font_sub)

    # 2. Left gutter background & divider
    content_y0 = header_h
    content_y1 = total_h - footer_h
    draw.rectangle([(0, content_y0), (gutter_w, content_y1)], fill=GUTTER_BG)
    draw.line([(gutter_w, content_y0), (gutter_w, content_y1)], fill=BORDER_COLOR, width=1)

    # 3. Time ruler & dashed vertical gridlines
    ruler_y0 = header_h
    ruler_y1 = header_h + ruler_h
    draw.line([(0, ruler_y1), (width, ruler_y1)], fill=BORDER_COLOR, width=1)
    draw.text((16, ruler_y0 + 8), "CHANNEL / ALIAS", fill=TEXT_MUTED, font=font_ruler)

    tick_step = _nice_tick_step(span_ms, target_ticks=8)
    first_tick = math.ceil((win_start_ms - 1e-12) / tick_step) * tick_step
    t_cur = first_tick
    last_label_right = -1000.0
    while t_cur <= win_end_ms + 1e-12:
        x = int(round(_t_to_x(t_cur)))
        # Tick mark on ruler
        draw.line([(x, ruler_y1 - 6), (x, ruler_y1)], fill=TEXT_MUTED, width=1)
        # Dashed vertical gridline across waveform + decode area
        y_dash = ruler_y1 + 2
        while y_dash < content_y1:
            draw.line([(x, y_dash), (x, min(y_dash + 4, content_y1))], fill=GRID_COLOR, width=1)
            y_dash += 8
        # Label with collision check
        lbl = _format_time_label(t_cur, span_ms)
        lw, _ = _text_size(draw, lbl, font_ruler)
        lx = max(plot_x0 + 2, min(plot_x1 - lw, x - lw // 2))
        if lx >= last_label_right + 10:
            draw.text((lx, ruler_y0 + 7), lbl, fill=TEXT_SECONDARY, font=font_ruler)
            last_label_right = lx + lw
        t_cur += tick_step

    # 4. Channel rows & stepped digital waveforms
    wave_y0 = ruler_y1
    for idx, ch_name in enumerate(ch_list):
        ry0 = wave_y0 + idx * row_h
        ry1 = ry0 + row_h
        color = CHANNEL_COLORS[idx % len(CHANNEL_COLORS)]
        ch_bit = 1 << _parse_channel_index(ch_name)

        if idx % 2 == 1:
            draw.rectangle([(gutter_w + 1, ry0 + 1), (width, ry1 - 1)], fill=ROW_ALT_BG)
        draw.line([(0, ry1), (width, ry1)], fill=ROW_DIVIDER, width=1)

        # Left accent bar & label
        draw.rectangle([(0, ry0 + 6), (4, ry1 - 6)], fill=(*color, 255))
        alias = aliases.get(ch_name)
        if alias:
            draw.text((16, ry0 + 13), f"{ch_name} ({alias})", fill=TEXT_PRIMARY, font=font_ch)
            draw.text((16, ry0 + 34), f"bit {_parse_channel_index(ch_name)}", fill=TEXT_MUTED, font=font_ch_sub)
        else:
            draw.text((16, ry0 + 22), ch_name, fill=TEXT_PRIMARY, font=font_ch)

        y_high = ry0 + 14
        y_low = ry1 - 14

        # Subtle reference rails
        draw.line([(plot_x0, y_high), (plot_x1, y_high)], fill=(25, 31, 40, 255), width=1)
        draw.line([(plot_x0, y_low), (plot_x1, y_low)], fill=(25, 31, 40, 255), width=1)

        # Build transitions for this channel
        cur_level = 1 if int(initial_levels.get(ch_name, 0)) != 0 else 0
        ch_transitions: list[tuple[float, int]] = []
        for ev in events:
            t_ms = float(ev.get("time_ms", win_start_ms))
            if t_ms < win_start_ms or t_ms > win_end_ms:
                continue
            mask = int(ev.get("mask", 0))
            new_level = 1 if (mask & ch_bit) else 0
            if new_level != cur_level:
                ch_transitions.append((t_ms, new_level))
                cur_level = new_level

        # Track edge density per integer pixel column for burst/glitch highlight
        col_edges: dict[int, int] = {}
        for t_ms, _ in ch_transitions:
            px = int(round(_t_to_x(t_ms)))
            col_edges[px] = col_edges.get(px, 0) + 1

        # Draw high-density burst shading on overlay
        for px, cnt in col_edges.items():
            if cnt >= 2:
                odraw.rectangle(
                    [(px - 1, y_high), (px + 1, y_low)],
                    fill=(color[0], color[1], color[2], 70),
                )

        # Draw stepped waveform + subtle high-level fill
        level = 1 if int(initial_levels.get(ch_name, 0)) != 0 else 0
        prev_x = float(plot_x0)
        line_color = (*color, 255)
        fill_color = (color[0], color[1], color[2], 24)

        for t_ms, new_level in ch_transitions:
            nx = _t_to_x(t_ms)
            y_cur = y_high if level == 1 else y_low
            y_next = y_high if new_level == 1 else y_low
            if level == 1 and nx > prev_x:
                odraw.rectangle([(int(prev_x), y_high), (int(nx), y_low)], fill=fill_color)
            draw.line([(prev_x, y_cur), (nx, y_cur)], fill=line_color, width=2)
            draw.line([(nx, y_cur), (nx, y_next)], fill=line_color, width=2)
            prev_x = nx
            level = new_level

        # Final segment to window end
        y_cur = y_high if level == 1 else y_low
        if level == 1 and plot_x1 > prev_x:
            odraw.rectangle([(int(prev_x), y_high), (int(plot_x1), y_low)], fill=fill_color)
        draw.line([(prev_x, y_cur), (float(plot_x1), y_cur)], fill=line_color, width=2)

    # 5. Optional decode annotation band
    if decode_tracks:
        dy0 = wave_y0 + len(ch_list) * row_h
        dy1 = dy0 + decode_band_h
        draw.rectangle([(gutter_w + 1, dy0 + 1), (width, dy1 - 1)], fill=(15, 20, 28, 255))
        draw.line([(0, dy1), (width, dy1)], fill=BORDER_COLOR, width=1)
        draw.rectangle([(0, dy0 + 6), (4, dy1 - 6)], fill=(163, 113, 247, 255))
        draw.text((16, dy0 + 14), decode_lane_title, fill=TEXT_PRIMARY, font=font_ch)
        draw.text((16, dy0 + 34), f"{len(decode_items)} item(s)", fill=TEXT_MUTED, font=font_ch_sub)

        for t_idx, track in enumerate(decode_tracks):
            ty0 = dy0 + 8 + t_idx * decode_track_h
            ty1 = ty0 + 26
            for item in track:
                c = item["color"]
                sx, ex = item["sx"], item["ex"]
                px0, px1 = item["px0"], item["px1"]

                # If callout is wider than actual burst span, highlight true burst span with bright underline
                if item["is_callout"]:
                    odraw.rectangle(
                        [(int(sx), ty0 - 4), (max(int(sx) + 2, int(ex)), ty0)],
                        fill=(c[0], c[1], c[2], 230),
                    )

                odraw.rounded_rectangle(
                    [(int(px0), ty0), (int(px1), ty1)],
                    radius=5,
                    fill=(c[0], c[1], c[2], 64),
                    outline=(c[0], c[1], c[2], 220),
                    width=1,
                )
                lbl = item["label"]
                tw, th = _text_size(draw, lbl, font_pill)
                tx = int(px0 + max(6.0, ((px1 - px0) - tw) * 0.5))
                ty = int(ty0 + ((ty1 - ty0) - th) * 0.5) - 1
                odraw.text((tx, ty), lbl, fill=TEXT_PRIMARY, font=font_pill)

    # Composite alpha overlay onto base image
    img = Image.alpha_composite(img, overlay)
    draw = ImageDraw.Draw(img)

    # 6. Footer bar
    fy0 = total_h - footer_h
    draw.rectangle([(0, fy0), (width, total_h)], fill=HEADER_BG)
    draw.line([(0, fy0), (width, fy0)], fill=BORDER_COLOR, width=1)
    trunc_note = "  [TRUNCATED]" if slice_data.get("truncated") else ""
    footer_left = (
        f"Channels: {len(ch_list)}  |  Slice events: {len(events)}{trunc_note}"
        + (f"  |  Decoded: {len(decode_items)} ({decode_lane_title})" if decode_tracks else "")
    )
    draw.text((16, fy0 + 7), footer_left, fill=TEXT_SECONDARY, font=font_ruler)
    footer_right = "u3la-mcp Waveform Renderer"
    frw, _ = _text_size(draw, footer_right, font_ruler)
    draw.text((width - right_pad - frw, fy0 + 7), footer_right, fill=TEXT_MUTED, font=font_ruler)

    out_path = Path(output_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    img.convert("RGB").save(out_path, format="PNG", optimize=True)

    return {
        "ok": True,
        "output_path": str(out_path.resolve()),
        "width": width,
        "height": total_h,
        "file_size_bytes": out_path.stat().st_size,
        "channels_rendered": ch_list,
        "events_rendered": len(events),
        "decode_items_rendered": len(decode_items),
        "window_start_ms": win_start_ms,
        "window_end_ms": win_end_ms,
    }
