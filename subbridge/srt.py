"""Subtitle history -> SubRip (.srt), e.g. for a stream's VOD. Times count from the session's first subtitle (or t0)."""
from __future__ import annotations


def _ts(s: float) -> str:
    ms = max(0, int(round(s * 1000)))
    return f"{ms // 3600000:02d}:{ms // 60000 % 60:02d}:{ms // 1000 % 60:02d},{ms % 1000:03d}"


def to_srt(rows: list[dict], t0: float | None = None, original: bool = False) -> str:
    rows = [r for r in rows if r.get("text") and r.get("_t")]
    rows.sort(key=lambda r: r["_t"])
    if not rows:
        return ""
    t0 = rows[0]["_t"] if t0 is None else t0
    out = []
    for i, r in enumerate(rows):
        start = r["_t"] - t0
        # shown until the next line, but at least ~reading time and at most 7 s
        read = min(7.0, max(1.5, 0.8 + len(r["text"]) / 17))
        nxt = rows[i + 1]["_t"] - t0 if i + 1 < len(rows) else float("inf")
        end = max(start + 0.5, min(start + read, nxt - 0.05))
        who = r.get("zone_name") or r.get("speaker") or ""
        text = (f"{who}: " if who else "") + r["text"]
        if original and r.get("original"):
            text += "\n" + r["original"]
        out.append(f"{len(out) + 1}\n{_ts(start)} --> {_ts(end)}\n{text}\n")
    return "\n".join(out)
