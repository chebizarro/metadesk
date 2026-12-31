"""Read just the first marker row from the host's 8-bit RGB PNG."""
import struct
import zlib


def check_markers(png, width, height, colors):
    if png[24:29] != b"\x08\x02\x00\x00\x00":  # depth, RGB, compression, filter, no interlace
        raise ValueError("Fixture marker requires an 8-bit RGB screenshot")
    row_bytes = 3 * width
    row_index = round((height - 1) * 0.03)
    chunks = bytearray()
    offset = 8
    while offset + 12 <= len(png):
        size, kind = struct.unpack_from(">I4s", png, offset)
        if offset + 12 + size > len(png):
            raise ValueError("Truncated PNG chunk")
        if kind == b"IDAT":
            chunks.extend(png[offset + 8:offset + 8 + size])
        offset += 12 + size
        if kind == b"IEND":
            break
    raw = zlib.decompressobj().decompress(chunks, (row_bytes + 1) * (row_index + 1))
    if len(raw) != (row_bytes + 1) * (row_index + 1):
        raise ValueError("Truncated PNG marker row")
    prev = bytearray(row_bytes)
    for offset in range(0, len(raw), row_bytes + 1):
        mode = raw[offset]
        row = bytearray(raw[offset + 1:offset + 1 + row_bytes])
        if mode not in (0, 1, 2, 3, 4):
            raise ValueError("Invalid PNG row filter")
        if mode:
            for p in range(row_bytes):
                left, above = (row[p - 3] if p >= 3 else 0), prev[p]
                if mode == 1:
                    adjust = left
                elif mode == 2:
                    adjust = above
                elif mode == 3:
                    adjust = (left + above) // 2
                else:
                    diag = prev[p - 3] if p >= 3 else 0
                    da, db, dc = abs(above - diag), abs(left - diag), abs(left + above - 2 * diag)
                    adjust = left if da <= db and da <= dc else above if db <= dc else diag
                row[p] = (row[p] + adjust) & 255
        prev = row
    for at, color in zip((0.03, 0.97), colors, strict=True):
        p = 3 * round((width - 1) * at)
        if any(abs(actual - expected) > 24 for actual, expected in zip(row[p:p + 3], color, strict=True)):
            raise ValueError("Fixture marker missing in latest screenshot")
