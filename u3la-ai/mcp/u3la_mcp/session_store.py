"""LRU .sr session cache and bidirectional channel semantic alias management."""

from __future__ import annotations

from collections import OrderedDict
import configparser
from dataclasses import dataclass, field
import os
from pathlib import Path
import re
import tempfile
import time
from typing import Any
import zipfile


_PHYS_CH_RE = re.compile(r"^[dD](\d+)$")
_SR_RATE_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)\s*([gGmMkK]?)\s*[hH][zZ]?\s*$")


def _read_sr_samplerate_hz(file_path: Path) -> int | None:
    """Read [device 1] samplerate from a .sr ZIP archive's metadata file."""
    try:
        with zipfile.ZipFile(file_path, "r") as zf:
            if "metadata" not in zf.namelist():
                return None
            raw = zf.read("metadata").decode("utf-8", errors="replace")
        parser = configparser.ConfigParser(interpolation=None)
        parser.read_string(raw)
        if not parser.has_section("device 1"):
            return None
        rate_str = parser.get("device 1", "samplerate", fallback="").strip()
        if not rate_str:
            return None
        m = _SR_RATE_RE.match(rate_str)
        if not m:
            return None
        val = float(m.group(1))
        unit = m.group(2).lower()
        mult = {"g": 1e9, "m": 1e6, "k": 1e3, "": 1.0}[unit]
        return int(round(val * mult))
    except Exception:
        return None


def normalize_physical_channel(name: str) -> str:
    """Normalize 'd0' -> 'D0'; return stripped token if not a D<n> channel."""
    token = name.strip()
    m = _PHYS_CH_RE.match(token)
    if m:
        return f"D{int(m.group(1))}"
    return token


@dataclass
class CaptureSession:
    capture_id: str
    file_path: Path
    managed: bool
    created_at: float = field(default_factory=time.time)
    samplerate_hz: int | None = None
    timing: dict[str, Any] | None = None
    trust: dict[str, Any] | None = None
    aliases: dict[str, str] = field(default_factory=dict)  # physical ("D0") -> semantic ("TP_SCL")

    def to_summary(self) -> dict[str, Any]:
        return {
            "capture_id": self.capture_id,
            "file_path": str(self.file_path),
            "exists": self.file_path.is_file(),
            "managed": self.managed,
            "created_at": round(self.created_at, 3),
            "samplerate_hz": self.samplerate_hz,
            "timing": self.timing,
            "trust": self.trust,
            "aliases": dict(self.aliases),
        }


class SessionStore:
    """Manage .sr capture sessions with LRU eviction and channel alias resolution."""

    def __init__(self, cache_dir: str | Path | None = None, max_entries: int = 20) -> None:
        env_dir = os.environ.get("U3LA_CACHE_DIR", "").strip()
        if cache_dir is not None:
            self.cache_dir = Path(cache_dir)
        elif env_dir:
            self.cache_dir = Path(env_dir)
        else:
            self.cache_dir = Path(tempfile.gettempdir()) / "u3la_cache"
        self.cache_dir.mkdir(parents=True, exist_ok=True)

        self.max_entries = max(1, int(max_entries))
        self._sessions: OrderedDict[str, CaptureSession] = OrderedDict()
        self._seq = 0

    def next_capture_id(self) -> str:
        self._seq += 1
        return f"cap_{self._seq:03d}"

    def allocate_managed_sr_path(self, capture_id: str) -> Path:
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        return self.cache_dir / f"{capture_id}.sr"

    def allocate_render_path(self, capture_id: str, suffix: str = "wave") -> Path:
        render_dir = self.cache_dir / "renders"
        render_dir.mkdir(parents=True, exist_ok=True)
        ts = int(time.time() * 1000)
        return render_dir / f"{capture_id}_{suffix}_{ts}.png"

    def _evict_if_needed(self) -> None:
        while len(self._sessions) > self.max_entries:
            _, evicted = self._sessions.popitem(last=False)
            if evicted.managed and evicted.file_path.is_file():
                try:
                    evicted.file_path.unlink()
                except OSError:
                    pass

    @staticmethod
    def _clean_aliases(aliases: dict[str, str] | None) -> dict[str, str]:
        cleaned: dict[str, str] = {}
        if not aliases:
            return cleaned
        for phys, alias in aliases.items():
            phys_norm = normalize_physical_channel(str(phys))
            alias_str = str(alias).strip()
            if phys_norm and alias_str:
                cleaned[phys_norm] = alias_str
        return cleaned

    def register(
        self,
        file_path: str | Path,
        *,
        managed: bool = False,
        capture_id: str | None = None,
        samplerate_hz: int | None = None,
        timing: dict[str, Any] | None = None,
        trust: dict[str, Any] | None = None,
        aliases: dict[str, str] | None = None,
    ) -> CaptureSession:
        cid = capture_id or self.next_capture_id()
        resolved_path = Path(file_path).resolve()
        if samplerate_hz is None and resolved_path.is_file():
            samplerate_hz = _read_sr_samplerate_hz(resolved_path)
        session = CaptureSession(
            capture_id=cid,
            file_path=resolved_path,
            managed=managed,
            samplerate_hz=samplerate_hz,
            timing=timing,
            trust=trust,
            aliases=self._clean_aliases(aliases),
        )
        self._sessions[cid] = session
        self._sessions.move_to_end(cid)
        self._evict_if_needed()
        return session

    def get(self, capture_id: str) -> CaptureSession | None:
        session = self._sessions.get(capture_id)
        if session is not None:
            self._sessions.move_to_end(capture_id)
        return session

    def list_all(self) -> list[dict[str, Any]]:
        return [s.to_summary() for s in self._sessions.values()]

    def set_aliases(self, capture_id: str, aliases: dict[str, str]) -> CaptureSession | None:
        session = self.get(capture_id)
        if session is None:
            return None
        for phys, alias in self._clean_aliases(aliases).items():
            session.aliases[phys] = alias
        return session

    # --- Bidirectional alias resolution helpers ---

    @staticmethod
    def _reverse_alias_map(aliases: dict[str, str]) -> dict[str, str]:
        """Build case-insensitive alias -> physical channel lookup."""
        rev: dict[str, str] = {}
        for phys, alias in aliases.items():
            rev[alias.strip().lower()] = normalize_physical_channel(phys)
        return rev

    @classmethod
    def resolve_channel_token(cls, token: str, aliases: dict[str, str]) -> str:
        t = token.strip()
        if not t:
            return t
        rev = cls._reverse_alias_map(aliases)
        if t.lower() in rev:
            return rev[t.lower()]
        return normalize_physical_channel(t)

    @classmethod
    def resolve_channel_list(cls, channels: str | None, aliases: dict[str, str]) -> str | None:
        """Resolve 'TP_SCL,TP_SDA' -> 'D0,D1'."""
        if not channels:
            return channels
        parts = [cls.resolve_channel_token(p, aliases) for p in channels.split(",") if p.strip()]
        return ",".join(parts)

    @classmethod
    def resolve_channel_mapping(cls, mapping: str, aliases: dict[str, str]) -> str:
        """Resolve 'scl=TP_SCL,sda=TP_SDA' -> 'scl=D0,sda=D1'."""
        resolved_pairs: list[str] = []
        for item in mapping.split(","):
            item = item.strip()
            if not item:
                continue
            if "=" in item:
                pin, ch = item.split("=", 1)
                resolved_pairs.append(f"{pin.strip()}={cls.resolve_channel_token(ch, aliases)}")
            else:
                resolved_pairs.append(cls.resolve_channel_token(item, aliases))
        return ",".join(resolved_pairs)

    @classmethod
    def resolve_delay_spec(cls, delay: str | None, aliases: dict[str, str]) -> str | None:
        """Resolve 'TP_INT:falling->TP_SCL:falling' -> 'D3:falling->D0:falling'."""
        if not delay:
            return delay
        if "->" not in delay:
            return delay
        lhs, rhs = delay.split("->", 1)

        def _resolve_endpoint(ep: str) -> str:
            ep = ep.strip()
            if ":" in ep:
                ch, edge = ep.split(":", 1)
                return f"{cls.resolve_channel_token(ch, aliases)}:{edge.strip()}"
            return cls.resolve_channel_token(ep, aliases)

        return f"{_resolve_endpoint(lhs)}->{_resolve_endpoint(rhs)}"

    @classmethod
    def annotate_result(cls, payload: dict[str, Any], aliases: dict[str, str]) -> dict[str, Any]:
        """Attach semantic 'alias' fields to engine JSON results without mutating original keys."""
        if not aliases or not isinstance(payload, dict):
            return payload

        def _lookup(ch_name: Any) -> str | None:
            if not isinstance(ch_name, str):
                return None
            return aliases.get(normalize_physical_channel(ch_name))

        # 1. 'channels' list (discover / measure / capture)
        channels = payload.get("channels")
        if isinstance(channels, list):
            for entry in channels:
                if isinstance(entry, dict):
                    ch_key = entry.get("name") or entry.get("channel")
                    alias = _lookup(ch_key)
                    if alias:
                        entry["alias"] = alias

        # 2. 'burst_timeline' in discover
        bursts = payload.get("burst_timeline")
        if isinstance(bursts, list):
            for b in bursts:
                if not isinstance(b, dict):
                    continue
                if isinstance(b.get("channels"), list):
                    b["channel_aliases"] = [
                        _lookup(c) or c for c in b["channels"]
                    ]
                if isinstance(b.get("active_channels"), list):
                    b["active_channel_aliases"] = [
                        _lookup(c) or c for c in b["active_channels"]
                    ]

        # 3. 'protocol_candidates' in discover
        candidates = payload.get("protocol_candidates")
        if isinstance(candidates, list):
            for cand in candidates:
                if not isinstance(cand, dict):
                    continue
                if isinstance(cand.get("pins"), dict):
                    cand["pin_aliases"] = {
                        pin: (_lookup(ch) or ch) for pin, ch in cand["pins"].items()
                    }
                if isinstance(cand.get("channels"), str):
                    parts = []
                    for item in cand["channels"].split(","):
                        item = item.strip()
                        if "=" in item:
                            pin, ch = item.split("=", 1)
                            parts.append(f"{pin.strip()}={_lookup(ch) or ch.strip()}")
                        elif item:
                            parts.append(_lookup(item) or item)
                    if parts:
                        cand["channels_alias"] = ",".join(parts)

        # 4. 'delay' in measure
        delay_obj = payload.get("delay")
        if isinstance(delay_obj, dict):
            for src_key, dst_key in (("from_channel", "from_alias"), ("to_channel", "to_alias")):
                alias = _lookup(delay_obj.get(src_key))
                if alias:
                    delay_obj[dst_key] = alias
            spec = delay_obj.get("spec")
            if isinstance(spec, str) and "->" in spec:
                lhs, rhs = spec.split("->", 1)

                def _alias_ep(ep: str) -> str:
                    ep = ep.strip()
                    if ":" in ep:
                        ch, edge = ep.split(":", 1)
                        return f"{_lookup(ch) or ch.strip()}:{edge.strip()}"
                    return _lookup(ep) or ep

                delay_obj["spec_alias"] = f"{_alias_ep(lhs)}->{_alias_ep(rhs)}"

        # 5. 'initial_levels' in slice
        init_levels = payload.get("initial_levels")
        if isinstance(init_levels, dict):
            payload["channel_aliases"] = {
                ch: aliases[normalize_physical_channel(ch)]
                for ch in init_levels
                if normalize_physical_channel(ch) in aliases
            }

        payload["aliases"] = dict(aliases)
        return payload
