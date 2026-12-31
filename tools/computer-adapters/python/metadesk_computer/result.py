"""Provisional Item 2 result decoder. No vendor-specific fields here."""
import json
import re
from dataclasses import dataclass
from typing import Any


class AdapterError(ValueError):
    """Stop the current turn; earlier input may already have taken effect."""


@dataclass(frozen=True)
class Observation:
    screenshot_id: str
    width: int
    height: int


def parse_result(value: Any, *, expect_image: bool):
    if not isinstance(value, dict) or value.get("isError", False) is not False or "error" in value:
        raise AdapterError("Metadesk refused or failed the call")
    blocks = value.get("content")
    if not isinstance(blocks, list) or any(not isinstance(b, dict) for b in blocks):
        raise AdapterError("Invalid MCP content")
    texts = [b.get("text") for b in blocks if b.get("type") == "text"]
    if not texts and "structuredContent" not in value:
        raise AdapterError("Missing Metadesk metadata")
    try:
        metadata = value["structuredContent"] if "structuredContent" in value else (
            json.loads(texts[0]) if texts else {})
    except (TypeError, ValueError) as exc:
        raise AdapterError("Invalid Metadesk metadata") from exc
    if (not isinstance(metadata, dict) or "error" in metadata
            or metadata.get("ok", True) is not True
            or metadata.get("effect") not in (None, "unverified", "verified")
            or metadata.get("state") not in (None, "ready", "ok")
            or metadata.get("status") not in (None, "ready", "ok", "completed")):
        raise AdapterError("Metadesk did not confirm completion")
    if not expect_image:
        # No observation is advanced unless the image is shared with the model.
        return metadata, None, None
    images = [b for b in blocks if b.get("type") == "image"]
    sid, w, h = (metadata.get(k) for k in ("screenshot_id", "width", "height"))
    if (len(images) != 1 or images[0].get("mimeType") != "image/png"
            or not isinstance(images[0].get("data"), str) or not images[0]["data"]
            or len(images[0]["data"]) % 4
            or not re.fullmatch(r"[A-Za-z0-9+/]+={0,2}", images[0]["data"])
            or not isinstance(sid, str) or not 1 <= len(sid.encode()) <= 128
            or "\0" in sid or type(w) is not int or type(h) is not int
            or not (1 <= w <= 1568 and 1 <= h <= 1568)):
        raise AdapterError("Expected an inline PNG and its screenshot metadata")
    return metadata, Observation(sid, w, h), images[0]["data"]
