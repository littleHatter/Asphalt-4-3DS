"""Write a separate main.bar with English loading hints for 3DS controls."""
import argparse
import struct
import zlib
from pathlib import Path

STEER = "STEER WITH THE CIRCLE PAD OR D-PAD."
NITRO = "PRESS A, X OR R TO USE NITRO. YOU CAN USE UP TO THREE BOOSTS AT ONCE."
DRIFT = "BRAKE WITH B, Y OR L WHILE TURNING TO DRIFT.\nCOUNTERSTEER TO CONTROL THE DRIFT."
REPLACEMENTS = {
    159: ("TOUCH SCREEN TO CONTINUE", "PRESS A TO CONTINUE"),
    160: ("TOUCH SCREEN TO SKIP", "PRESS A TO SKIP"),
    541: ("SCREEN TAP", "STEERING"),
    542: ("TAP THE SCREEN LEFT OR RIGHT IN THE DIRECTION YOU WANT TO STEER.", STEER),
    544: ("TOUCH <BOOST_ICON> TO USE THE NITRO.", NITRO),
    546: ("WHILE IN A IN TURN, TOUCH AND HOLD THE DIRECTION TO PERFORM A DRIFT.\n\nWHILE DRIFTING, TOUCH LEFT/RIGHT TO CONTROL YOUR CAR.", DRIFT),
    561: ("ACCELEROMETER", "STEERING"),
    562: ("GENTLY TILT YOUR iPHONE LEFT OR RIGHT TO TURN IN THAT DIRECTION.", STEER),
    564: ("QUICKLY TILT YOUR iPHONE FORWARD TO BOOST. YOU CAN USE UP TO 3 BOOSTS AT A TIME.", NITRO),
    566: ("WHILE IN A TURN, NUDGE THE iPHONE IN THE DIRECTION OF THE TURN TO DRIFT.\nTO CONTROL YOUR CAR OR BIKE WHILE DRIFTING, TILT THE iPHONE IN THE OPPOSITE DIRECTION OF THE DRIFT.", DRIFT),
}


def update_text(data):
    count, = struct.unpack_from("<I", data)
    if count != 784:
        raise ValueError("Unexpected English string count")
    offsets = (*struct.unpack_from(f"<{count}I", data, 4), len(data))
    start = 4 + count * 4
    if offsets[0] != start or any(b < a or (b - a) % 2 for a, b in zip(offsets, offsets[1:])):
        raise ValueError("Invalid language string offsets")
    items = [data[a:b] for a, b in zip(offsets, offsets[1:])]
    for index, (original, replacement) in REPLACEMENTS.items():
        expected = (original + "\0").encode("utf-16le")
        new = (replacement + "\0").encode("utf-16le")
        if items[index] not in (expected, new):
            raise ValueError(f"Unexpected text in entry {index}")
        items[index] = new
    table = bytearray(struct.pack("<I", count))
    for item in items:
        table.extend(struct.pack("<I", start))
        start += len(item)
    return bytes(table) + b"".join(items)


def update_archive(data):
    table_size, payload_size = struct.unpack_from("<II", data)
    payload_start = 8 + table_size
    if payload_start + payload_size != len(data):
        raise ValueError("Unexpected BAR archive size")
    offset = 8
    entries = []
    while offset < payload_start:
        name_end = data.index(0, offset, payload_start)
        stored_offset, = struct.unpack_from(">I", data, name_end + 1)
        entries.append((data[offset:name_end], stored_offset))
        offset = name_end + 5
    if offset != payload_start:
        raise ValueError("Invalid BAR index")
    changed = False
    index = bytearray()
    payload = bytearray()
    for (name, location), (_, stop) in zip(entries, entries[1:] + [(b"", payload_size)]):
        compression = location & 0x80000000
        begin, end = location & 0x7fffffff, stop & 0x7fffffff
        if not 0 <= begin <= end <= payload_size:
            raise ValueError("Invalid BAR payload offsets")
        raw = data[payload_start + begin:payload_start + end]
        if name.lower() == b"game\\langen.txt":
            plain = zlib.decompress(raw[4:]) if compression else raw
            revised = update_text(plain)
            if revised != plain:
                raw = struct.pack(">I", len(revised)) + zlib.compress(revised) if compression else revised
            changed = True
        index.extend(name + b"\0" + struct.pack(">I", len(payload) | compression))
        payload.extend(raw)
    if not changed:
        raise ValueError("English language entry was missing")
    return struct.pack("<II", len(index), len(payload)) + index + payload


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original_main_bar", type=Path)
    parser.add_argument("output_main_bar", type=Path)
    args = parser.parse_args()
    if args.original_main_bar.resolve() == args.output_main_bar.resolve():
        parser.error("Use a separate output path to preserve the original archive")
    revised = update_archive(args.original_main_bar.read_bytes())
    with args.output_main_bar.open("xb") as output:
        output.write(revised)
