"""Decode the Metadesk computer CallToolResult, independent of vendor wire shapes."""
import base64
import json
import re
import struct
import zlib
from dataclasses import dataclass
from typing import Any


class AdapterError(ValueError):
    """Stop the current turn; earlier input may already have taken effect."""

    def __init__(self, message: str, *, code=None, injection=None, admission_invalid_args=False):
        super().__init__(message)
        self.code = code
        self.injection = injection
        self.admission_invalid_args = admission_invalid_args


@dataclass(frozen=True)
class Observation:
    screenshot_id: str
    width: int
    height: int


PNG_BASE64_MAX = 4 * ((5 * 1024 * 1024 + 2) // 3)
RESOURCE_URI = r"metadesk://computer-image/[0-9a-f]{32}"


def _png_dimensions(data, w, h, injection=None):
    hdr = base64.b64decode(data[:32], validate=True)
    if (len(hdr) != 24 or hdr[:16] != b"\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR"
            or int.from_bytes(hdr[16:20], "big") != w or int.from_bytes(hdr[20:24], "big") != h):
        raise AdapterError("Observation PNG dimensions do not match Metadesk metadata", injection=injection)


def _validate_linked_png(data, w, h, injection):
    _png_dimensions(data, w, h, injection)
    png = memoryview(base64.b64decode(data, validate=True))
    offset, has_data = 8, False
    while offset + 12 <= len(png):
        size, kind = struct.unpack_from(">I4s", png, offset)
        end = offset + 8 + size
        if end + 4 > len(png):
            break
        if zlib.crc32(png[offset + 4:end]) != struct.unpack_from(">I", png, end)[0]:
            break
        if kind == b"IDAT" and size:
            has_data = True
        if kind == b"IEND":
            if not size and has_data and end + 4 == len(png):
                return
            break
        offset = end + 4
    raise AdapterError("Invalid or incomplete Metadesk PNG resource", injection=injection)


def _read_image(link, read_resource, injection):
    uri = link.get("uri")
    if (not isinstance(uri, str) or not re.fullmatch(RESOURCE_URI, uri)
            or link.get("mimeType") != "image/png"):
        raise AdapterError("Invalid Metadesk image resource link", injection=injection)
    if not callable(read_resource):
        raise AdapterError("Image resource link requires MCP resources/read", injection=injection)
    try:
        reply = read_resource(uri)
    except Exception as exc:
        raise AdapterError("Metadesk image resource read failed", injection=injection) from exc
    entries = reply.get("contents") if isinstance(reply, dict) and "error" not in reply else None
    if (not isinstance(entries, list) or len(entries) != 1 or not isinstance(entries[0], dict)
            or entries[0].get("uri") != uri or entries[0].get("mimeType") != "image/png"):
        raise AdapterError("Invalid Metadesk image resource result", injection=injection)
    return entries[0].get("blob")


def parse_result(value: Any, *, expect_image: bool, coordinate_reference: bool = True, read_resource=None):
    if not isinstance(value, dict) or "error" in value:
        raise AdapterError("Invalid MCP tool result")
    blocks = value.get("content")
    if not isinstance(blocks, list) or not blocks or not isinstance(blocks[0], dict):
        raise AdapterError("Missing Metadesk metadata")
    head = blocks[0]
    try:
        metadata = json.loads(head["text"]) if head.get("type") == "text" else None
    except (KeyError, TypeError, ValueError) as exc:
        raise AdapterError("Invalid Metadesk metadata") from exc
    if not isinstance(metadata, dict):
        raise AdapterError("Invalid Metadesk metadata")
    injection = metadata.get("injection")
    if value.get("isError", False) is True:
        raise AdapterError("Metadesk refused or failed the call",
                           code=metadata.get("code"), injection=injection,
                           admission_invalid_args=(metadata.get("state") == "failed"
                               and metadata.get("code") == "invalid_args" and "injection" not in metadata))
    effect = {"none": "none", "submitted": "unverified"}
    if (value.get("isError", False) is not False or metadata.get("state") != "ready"
            or "code" in metadata or "observation_code" in metadata
            or not isinstance(injection, str) or injection not in effect
            or metadata.get("effect") != effect[injection]):
        raise AdapterError("Metadesk did not confirm completion", injection=injection)
    if not expect_image:
        if len(blocks) != 1:
            raise AdapterError("Unexpected MCP content without a screenshot")
        return metadata, None, None
    image = blocks[1] if len(blocks) == 2 else None
    sid, w, h = (metadata.get(k) for k in ("screenshot_id", "width", "height"))
    scale = metadata.get("scale")
    if (not isinstance(image, dict) or image.get("type") not in ("image", "resource_link")
            or image.get("mimeType") != "image/png"
            or not isinstance(sid, str) or not 1 <= len(sid.encode()) <= 128 or "\0" in sid
            or type(w) is not int or type(h) is not int or not (1 <= w <= 1568 and 1 <= h <= 1568)
            or not isinstance(scale, dict) or any(type(scale.get(axis)) not in (int, float)
                   or not 0 < scale[axis] <= 1 for axis in ("x", "y"))
            or type(metadata.get("fresh")) is not bool
            or metadata.get("coordinate_reference") is not coordinate_reference):
        raise AdapterError("Expected an inline PNG and its screenshot metadata", injection=injection)
    linked = image["type"] == "resource_link"
    data = _read_image(image, read_resource, injection) if linked else image.get("data")
    if (not isinstance(data, str) or len(data) > PNG_BASE64_MAX or len(data) % 4
            or not re.fullmatch(r"[A-Za-z0-9+/]+={0,2}", data)):
        raise AdapterError("Expected an inline PNG and its screenshot metadata", injection=injection)
    if linked:
        _validate_linked_png(data, w, h, injection)
    return metadata, Observation(sid, w, h) if coordinate_reference else None, data


@dataclass(frozen=True)
class Mark:
    id: str
    role: str
    name: str
    bbox: tuple[int, int, int, int]


@dataclass(frozen=True)
class HybridObservation:
    observation: Observation
    a11y_status: str
    marks_truncated: bool
    marks: tuple[Mark, ...]
    image_data: str


def parse_observe_result(value: Any, *, read_resource=None) -> HybridObservation:
    """Read marks only from an explicit, full-image observe result."""
    meta, observation, image = parse_result(value, expect_image=True, read_resource=read_resource)
    _png_dimensions(image, observation.width, observation.height)
    status, truncated, marks = parse_marks(meta, observation)
    return HybridObservation(observation, status, truncated, marks, image)


def parse_marks(meta, observation):
    """Validate marks against an already decoded coordinate reference."""
    status, truncated, marks = (meta.get(k) for k in ("a11y_status", "marks_truncated", "marks"))
    invalid = "Invalid Metadesk observation marks"
    if (status not in ("ok", "unavailable") or type(truncated) is not bool
            or not isinstance(marks, list) or len(marks) > 50
            or (status == "unavailable" and (marks or truncated))):
        raise AdapterError(invalid)
    parsed, seen = [], set()
    for mark in marks:
        if not isinstance(mark, dict):
            raise AdapterError(invalid)
        ident, role, name, bbox = (mark.get(k) for k in ("id", "role", "name", "bbox"))
        if (not isinstance(ident, str) or not ident or "\0" in ident or ident in seen
                or not isinstance(role, str) or not role or not isinstance(name, str)
                or not isinstance(bbox, list) or len(bbox) != 4 or any(type(n) is not int for n in bbox)
                or not (0 <= bbox[0] < bbox[2] <= observation.width
                        and 0 <= bbox[1] < bbox[3] <= observation.height)):
            raise AdapterError(invalid)
        seen.add(ident)
        parsed.append(Mark(ident, role, name, tuple(bbox)))
    return status, truncated, tuple(parsed)
