"""Write a San Francisco compatibility archive from the supported IPA."""
import argparse
from hashlib import sha256
from pathlib import Path
import struct
from zipfile import ZipFile
import zlib

EXPECTED_HASH = "6916edc9a772b4979bff39466b00a0ba688317974b6a56513d2abd74dc66e8aa"
MEMBER = "Payload/ASPHALT4.app/tracksl.bar"
TARGETS = {b"tracks\\track10\\8690_sf_legion_honor.rle",
           b"tracks\\track10\\8694_sf_tramwayposts.rle"}


def expand_placeholders(data):
    table_size, payload_size = struct.unpack_from("<II", data)
    base = 8 + table_size
    if base + payload_size != len(data):
        raise ValueError("Unexpected BAR length")
    entries = []
    pos = 8
    while pos < base:
        end = data.index(0, pos, base)
        entries.append((data[pos:end], struct.unpack_from(">I", data, end + 1)[0]))
        pos = end + 5
    index, payload = bytearray(), bytearray()
    changed = set()
    for (name, start), (_, end) in zip(entries, entries[1:] + [(b"", payload_size)]):
        flag = start & 0x80000000
        raw = data[base + (start & 0x7fffffff):base + (end & 0x7fffffff)]
        if name.lower() in TARGETS:
            texture = bytearray(zlib.decompress(raw[4:]) if flag else raw)
            if (len(texture) != 96 or struct.unpack_from("<3H", texture) != (7, 2, 2)
                    or struct.unpack_from("<2I", texture, 16) != (2, 2)
                    or texture[56:60] != b"PVR!"):
                raise ValueError(f"Unexpected placeholder header: {name!r}")
            struct.pack_into("<2H", texture, 2, 8, 8)
            struct.pack_into("<2I", texture, 16, 8, 8)
            raw = struct.pack(">I", len(texture)) + zlib.compress(texture) if flag else texture
            changed.add(name.lower())
        index.extend(name + b"\0" + struct.pack(">I", len(payload) | flag))
        payload.extend(raw)
    if changed != TARGETS:
        raise ValueError("Both San Francisco placeholders are required")
    return struct.pack("<II", len(index), len(payload)) + index + payload


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ipa", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    with ZipFile(args.ipa) as archive:
        original = archive.read(MEMBER)
    if sha256(original).hexdigest() != EXPECTED_HASH:
        parser.error("Unsupported stock tracksl.bar")
    with args.output.open("xb") as output:
        output.write(expand_placeholders(original))
