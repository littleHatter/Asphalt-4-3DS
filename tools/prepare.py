"""Fingerprint the restored IPA and generate a bounded Stage 2 startup manifest."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import zipfile

EXEC_SHA256 = "276d170663b358912567f7912597798ce71a0de846e90cfc4b3a0e58e40c8d0e"
# Absolute literals reviewed in the constructors, _main and initial delegate path.
# The neighbouring 0xffff constructor priority constants are left intact.
LITERALS = {
    0xf9c38: 0x1d8029,  # Restored shadow/nitro blend hook flag.
    0x5d740: 0x1d7558,
    0x5d744: 0x1d97a8,
    0x5d748: 0x1d98c4,
    0x5d74c: 0x1d755c,
    0x5d750: 0x1d98d0,
    0x5d754: 0x1d98cc,
    0x5d758: 0x1d98c8,
    0x5d75c: 0x1d97ac,
    0x5d760: 0x1d98c0,
    0x5d764: 0x1d98bc,
    0x5d768: 0x9e68c,
    0x5d76c: 0xfa098,
    0x5d770: 0x1d98b8,
    0x5d774: 0xfa110,
    0x5d778: 0x9e694,
    0x5d77c: 0x201074,
    0x5d780: 0x5d1d4,
    0x5d784: 0x9e67c,
    0x5d788: 0x9e668,
    0x1d98b8: 0x9e7d4,
    0x1d98bc: 0x9e7cc,
    0x1d98c0: 0x9e7c4,
    0x1d98c4: 0x9e7b4,
    0x1d98c8: 0x9e7a0,
    0x1d98cc: 0x9e794,
    0x1d98d0: 0x9e778,
    0x1d7558: 0x1d7550,
    0x1d755c: 0x1d7554,
    0xfa098: 0xfa1b8,
    0xfa110: 0xfa1b4,
    0x655c0: 0x201514,
    0x655c4: 0x1d9a10,
    0x655c8: 0x1d9a50,
    0x655cc: 0x1d97f4,
    0x655d0: 0x1d99f4,
    0x655d4: 0x1d97f8,
    0x655d8: 0x1d99f0,
    0x1d9a10: 0x9e708,
    0x1d9a50: 0x9e6b0,
    0x1d99f4: 0x9e6b8,
    0x1d99f0: 0x9f73c,
    0x5d278: 0x1d741e,
    0x5d27c: 0x9e620,
    0x5d280: 0x9e634,
    0x5d284: 0x9e650,
    0x1d97a8: 0x1d7694, 0x1d97f8: 0x1d7bc0,
    0x5d100: 0x201078,
    0x5d104: 0x9e5fc,
    0x5d108: 0x9e60c,
    0x5db24: 0x201488,
    0x5db28: 0x1d9970,
    0x5db2c: 0x1d97b4,
    0x5db30: 0x1d9964,
    0x5db34: 0x1d97b8,
    0x5db38: 0x1d9968,
    0x5db3c: 0xfa128,
    0x5db40: 0xfa124,
    0x5db44: 0x201480,
    0x5db48: 0xfa12c,
    0x5db4c: 0x20147c,
    0x5db50: 0x1d9960,
    0x5db54: 0x201484,
    0x5db58: 0x1d995c,
    0x5db5c: 0x1d97bc,
    0x5db60: 0x1d9958,
    0x5db64: 0x1d9954,
    0x5db68: 0x1d9950,
    0x1d9950: 0x9ea78,
    0x1d9954: 0x9ea68,
    0x1d9958: 0x9e6b0,
    0x1d995c: 0x9e748,
    0x1d9960: 0x9ea50,
    0x1d9964: 0x9ea30,
    0x1d9968: 0x9ea20,
    0x1d996c: 0x9ea0c,
    0x1d9970: 0x9ea00,
    0x5db7c: 0x1d994c,
    0x5db80: 0x201478,
    0x1d994c: 0x9ea8c,
    0x1d9948: 0x9eab0,
    0x5dc34: 0xfa008,
    0x5dc38: 0x201484,
    0x5dc3c: 0x1d9948,
    0x5db90: 0x9e938,
    0x5db98: 0x9e948,
    0x5dba0: 0x9e958,
    0x5dba8: 0x9e968,
    0x5dbb0: 0x9e978,
    0x5dbb8: 0x9e994,
    0x5dbc4: 0x9e9a4,
    0x3bf88: 0xfa230, 0x536d4: 0xfa0cc, 0xfa0cc: 0x200ee8,
    0x5d278: 0x1d741e, 0x5d27c: 0x9e620, 0x5d280: 0x9e634, 0x5d284: 0x9e650,
    0x5c438: 0x2014f8, 0x5c43c: 0x200ee8, 0x5c440: 0x9e5f8, 0x5c444: 0x2014f4,
    0x3be88: 0xfa230, 0x3be8c: 0x1d8b30,
    0x1c424: 0xfa028, 0x1c428: 0xfa050, 0x1c42c: 0x1d8a64,
    0x3bf14: 0xfa230, 0x3bf18: 0x1d8b30, 0x5c448: 0xfa054, 0x5c44c: 0xfa0f8, 0x5c450: 0xfa0ec,
    0xfa028: 0x1d95c0, 0xfa050: 0x1d95e4, 0xfa054: 0x1d7414, 0xfa0ec: 0x1d741e, 0xfa0f8: 0x1d8034,
    0x45ff0: 0x1d8c18, 0x45ff4: 0xfa0bc,
    0x95514: 0xfa054, 0x95518: 0x2021b0,
    0x5cae4: 0x200ee8,
    0x5cae8: 0xfa0ec,
    0x5caec: 0xfa0f4,
    0x5caf0: 0x1d7418,
    0x5caf4: 0x1d7419,
    0x5caf8: 0x2014f4,
    0x5cafc: 0xfa058,
    0x5cb00: 0xfa048,
    0x5cb04: 0x200ee4,
    0x5cb08: 0xfa0fc,
    0x5cb0c: 0xfa0f0,
    0x5cb10: 0xfa054,
    0x5cb14: 0x2014f0,
    0x5d288: 0x1d741d,
    0x5d28c: 0x1d741c,
    0xf99f0: 0x3bf1c,
    0xf99f4: 0x2014f0,
    0xf99f8: 0x1d8029,
    0x5dc44: 0xfa120,
    0x65780: 0x201514,
    0x65784: 0x1d99e4,
    0x1d99e4: 0x9f770,
    0x65604: 0x201514,
    0x65608: 0x1d99ec,
    0x1d99ec: 0x9f758,
    0x60db8: 0x1d97d4, 0x60dbc: 0x1d99c0, 0x60dc0: 0x1d7a84, 0x60dc4: 0x1d7a88,
    0x1d97d4: 0x1d78fc, 0x1d99c0: 0x9f04c, 0x1d7a84: 0x1d7910, 0x1d7a88: 0x1d7914,
    0x5c104: 0x9e5dc, 0x5c108: 0x9e5f0, 0x5c10c: 0x1d8d68,
    0x1fdc4: 0x9d390, 0x43098: 0x1d8be8, 0x4309c: 0xf2314, 0x430a0: 0xfa0b8,
    0x5b904: 0xfa064, 0x5b908: 0x9e5d8, 0x5b90c: 0xfa0e4, 0x5b910: 0x200ae4, 0x5b914: 0xfa0e8, 0x5b918: 0x9e5cc,
    0x2a18: 0xfa028,
    0x2a1c: 0xfa018,
    0x2a20: 0x1d892c,
    0x2904: 0x1d8934,
    0x2908: 0x9ce94,
    0x23e0: 0x1d8934,
    0x5bec4: 0x1d8d38,
    0x1d8934: 0x9cdc8,
    0x1d8938: 0x9cdd4,
    0x1d893c: 0x9cde0,
    0x1d8940: 0x9cdec,
    0x1d8944: 0x9cdf8,
    0x1d8948: 0x9ce04,
    0x1d894c: 0x9ce10,
    0x1d8950: 0x9ce1c,
    0x1d8954: 0x9ce28,
    0x1d8958: 0x9ce34,
    0x1d895c: 0x9ce40,
    0x1d8960: 0x9ce4c,
    0x1d8964: 0x9ce58,
    0x1d8968: 0x9ce64,
    0x1d896c: 0x9ce70,
    0x1d8970: 0x9ce7c,
    0x1d8974: 0x9ce88,
    0x2b18: 0xfa02c,
    0x290c: 0xfa014, 0x2910: 0xfa010, 0x2914: 0x9ceb4, 0x2c0c: 0xfa02c, 0x2d00: 0xfa02c,
    0x2d18: 0xfa028, 0x2d3c: 0xfa028, 0x2fb0: 0xfa020, 0x30f4: 0xfa030, 0x30f8: 0xfa020,
    0x3120: 0xfa018, 0x3124: 0xfa028, 0x3158: 0xfa018, 0x315c: 0xfa028,
    0x94050: 0x1d9ba8, 0x94054: 0x1d984c, 0x94058: 0x1d9ba4, 0x9405c: 0xfa19c,
    0x94060: 0x1d9b9c, 0x94064: 0x1d9b98, 0x1d9ba8: 0x9e6b0, 0x1d9ba4: 0x9ee8c,
    0x1d9b9c: 0xa0f38, 0x1d9b98: 0x9e708,
    0x1fdd8: 0x9d11c, 0x1fddc: 0x9d130,
    0x5280c: 0x1d7410,
    0x1d8bc4: 0x1d8ba8, 0x1d8bc8: 0x41ad4, 0x1d8bcc: 0x41ae4,
    0x1d8bd4: 0x1d8bb0, 0x1d8bd8: 0x41b00, 0x1d8bdc: 0x41b34,
    0x1d8be4: 0x1d8bb8, 0x1d8be8: 0x44548, 0x1d8bec: 0x4454c,
    0x44888: 0x1d8be8, 0x1fdd0: 0xffb016,
    0x41ae0: 0x1d8bc8, 0x41afc: 0x1d8bc8, 0x41b30: 0x1d8bd8, 0x41b6c: 0x1d8bd8,
    0x430c0: 0x1d8bc8, 0x430d0: 0x1d8bd8, 0x44544: 0x1d8be8,
    0x421d4: 0xfa054,
    0xf9600: 0x1ea008, 0xf9604: 0x1e32a8, 0xf9670: 0x1f10e4,
    0xf96ac: 0x200ee8,
    0x5e4e0: 0x1d97c4, 0x5e4e4: 0x1d997c,
    0x5e4e8: 0x1d9cd0, 0x5e4ec: 0x1d9978,
    0x5d714: 0x1d741e, 0x5d718: 0x1d741d, 0x5d71c: 0x1d7424,
    0x5d720: 0x1d98e4, 0x5d724: 0x1d7420, 0x5d728: 0x1d97a0,
    0x5d72c: 0x1d98e0, 0x5d730: 0x1d9900, 0x5d734: 0x1d98dc,
    0x5d738: 0x1d98d8, 0x5d73c: 0x1d97a4,
    0x1d98e4: 0x9e724, 0x1d98e0: 0x9e73c, 0x1d9900: 0x9e6b0,
    0x1d98dc: 0x9e748, 0x1d98d8: 0x9e750,
    0x1d997c: 0x9ec94, 0x1d9978: 0x9e708, 0x1d9cd8: 0x9e6a4,
}

def require(condition, message):
    if not condition:
        raise ValueError(message)

def inventory(data, reference_rebases=()):
    def words(offset, count):
        return struct.unpack_from("<" + "I" * count, data, offset)

    magic, cpu, subtype, kind, count, span, flags = words(0, 7)
    require((magic, cpu, subtype, kind) == (0xfeedface, 12, 6, 2), "Wrong Mach-O kind")
    require(not flags & 0x200000, "Unexpected PIE")
    cursor, sections, segments = 28, {}, {}
    symbols = indirect = None
    libraries = []
    for _ in range(count):
        cmd, size = words(cursor, 2)
        require(size >= 8 and cursor + size <= 28 + span, "Bad command extent")
        if cmd == 1:
            raw, va, length, offset, stored, _, _, nsect, _ = struct.unpack_from(
                "<16s8I", data, cursor + 8)
            segments[raw.rstrip(b"\0").decode()] = (va, length, offset, stored)
            require(56 + 68 * nsect <= size, "Bad section table")
            for i in range(nsect):
                name, segment, *fields = struct.unpack_from(
                    "<16s16s9I", data, cursor + 56 + 68 * i)
                sections[(segment.rstrip(b"\0"), name.rstrip(b"\0"))] = fields
        elif cmd == 2:
            symbols = words(cursor + 8, 4)
        elif cmd == 0xb:
            indirect = words(cursor + 56, 2)
        elif cmd == 0x21:
            require(words(cursor + 16, 1) == (0,), "Executable is encrypted")
        elif cmd == 0xc:
            name_offset, = words(cursor + 8, 1)
            libraries.append(data[cursor + name_offset:cursor + size].split(b"\0", 1)[0].decode())
        cursor += size
    require(cursor == 28 + span and symbols and indirect, "Missing load tables")
    text, dat = (segments[key] for key in ("__TEXT", "__DATA"))
    require(text == (0x1000, 0xf9000, 0, 0xf9000) and
            dat == (0xfa000, 0x109000, 0xf9000, 0xe0000), "Unknown mapping")

    def section(seg, name):
        return sections[(seg.encode(), name.encode())]

    symoff, nsyms, stroff, strlen = symbols
    names = []
    entries = []
    for i in range(nsyms):
        idx, kind, sect, desc, va = struct.unpack_from("<IBBHI", data, symoff + i * 12)
        require(idx < strlen, "Invalid symbol name")
        end = data.index(0, stroff + idx, stroff + strlen)
        names.append(data[stroff + idx:end].decode("ascii"))
        entries.append((kind, sect, desc, va))
    indoff, indcount = indirect
    indexes = words(indoff, indcount)
    imports = []
    lazy = {}
    for seg, key, is_call in (("__DATA", "__la_symbol_ptr", True),
                              ("__DATA", "__nl_symbol_ptr", False)):
        addr, size, _, _, _, _, _, first, _ = section(seg, key)
        for i in range(size // 4):
            index = indexes[first + i]
            if index & 0xc0000000:
                continue
            slot = addr + i * 4
            imports.append((slot, names[index], is_call))
            if is_call:
                lazy[slot] = index
    # These ObjC/CF external data references use the dynamic external
    # relocation table, which is validated below before substituting tokens.
    address_refs = {0x1d97b4: "_OBJC_CLASS_$_NSDictionary",
                    0x1d97b8: "_OBJC_CLASS_$_NSNumber",
                    0x1d97bc: "_OBJC_CLASS_$_EAGLContext",
                    0x1d97ac: "_OBJC_CLASS_$_UIDevice",
                    0x1d97f4: "_OBJC_CLASS_$_NSString",
                    0x1d97a0: "_OBJC_CLASS_$_UIScreen",
                    0x1d97a4: "_OBJC_CLASS_$_UIWindow",
                    0x1d97c4: "_OBJC_CLASS_$_NSAutoreleasePool",
                    0x1d984c: "_OBJC_CLASS_$_NSAutoreleasePool",
                    0x1d9cd0: "___CFConstantStringClassReference"}
    external = {}
    cursor = 28
    for _ in range(count):
        cmd, size = words(cursor, 2)
        if cmd == 0xb:
            off, num = words(cursor + 64, 2)
            for i in range(num):
                addr, info = words(off + 8 * i, 2)
                if info >> 27 & 1 and info >> 25 & 3 == 2:
                    external[addr] = names[info & 0xffffff]
        cursor += size
    for addr, name in address_refs.items():
        require(external.get(addr) == name, f"Unexpected external fixup at {addr:x}")
    nonlazy = section("__DATA", "__nl_symbol_ptr")
    for addr, expected in ((0xfa124, "_kEAGLDrawablePropertyRetainedBacking"),
                           (0xfa128, "_kEAGLColorFormatRGBA8"),
                           (0xfa12c, "_kEAGLDrawablePropertyColorFormat")):
        require(names[indexes[nonlazy[7] + (addr - nonlazy[0]) // 4]] == expected,
                f"Unexpected drawable reference at {addr:x}")
    # UIViewEndRender loads through this indirect-table local pointer.
    present_ref = 0xfa008
    require(indexes[nonlazy[7] + (present_ref - nonlazy[0]) // 4] == 0x80000000,
            "Unexpected UIViewEndRender local reference")
    for addr, expected in ((0xfa064, "__ZNSs4_Rep20_S_empty_rep_storageE"),
                           (0xfa0e4, "__ZNSs4_Rep11_S_terminalE")):
        require(names[indexes[nonlazy[7] + (addr - nonlazy[0]) // 4]] == expected,
                "Unexpected COW string data import")
    rebases = dict(LITERALS)
    for i in range(nonlazy[1] // 4):
        if indexes[nonlazy[7] + i] != 0x80000000:
            continue
        address = nonlazy[0] + 4 * i
        value, = words(nonlazy[2] + 4 * i, 1)
        require(0x1000 <= value < 0x203000, "local indirect pointer outside mapped image")
        rebases[address] = value
    require(rebases[present_ref] == 0x1d7418, "Unexpected present guard")
    for name, address in (("__ZTV13CArchivedFile", 0x1d8d30), ("__ZTV8CWinFile", 0x1d8d60)):
        require(entries[names.index(name)][-1] == address, "Unexpected file vtable")
        for field in range(address + 4, address + 48, 4):
            value, = words(field - 0x1000, 1)
            require(0x2000 <= value < 0x203000, "Invalid file vtable pointer")
            rebases[field] = value
    start, size, offset, _, _, _, _, first, stride = section("__TEXT", "__symbol_stub4")
    require(stride == 12 and size % stride == 0, "Unknown ARM stub encoding")
    for i in range(size // stride):
        a, b, slot = words(offset + i * stride, 3)
        require((a, b) == (0xe59fc000, 0xe59cf000) and lazy.get(slot) == indexes[first+i],
                f"Unexpected import stub at {start+i*stride:x}")
        rebases[start + i * stride + 8] = slot
    addr, size, offset, *_ = section("__DATA", "__mod_init_func")
    constructors = words(offset, size // 4)
    require(constructors == (0xf9608, 0xf9674, 0xf96b0), "Unknown constructors")
    for i, val in enumerate(constructors):
        rebases[addr + i * 4] = val
    for address in reference_rebases:
        require(0x1000 <= address <= 0x1d9ffc and address % 4 == 0,
                f"Reference rebase outside file-backed mapped segments: {address:#x}")
        value, = words(address - 0x1000, 1)
        require(0x1000 <= value < 0x203000, f"Invalid reference pointer: {address:#x}")
        rebases.setdefault(address, value)
    for slot, value in rebases.items():
        require(words(slot - 0x1000, 1) == (value,), f"Unexpected literal at {slot:x}")
    main = entries[names.index("_main")][-1]
    require(main == 0x5e48c, "Unknown main entry")
    _, _, classlist, *_ = section("__DATA", "__objc_classlist")
    delegate_class, = words(classlist, 1)
    require(delegate_class == 0x1d753c, "Unexpected delegate class")
    ro = words(delegate_class - 0x1000, 5)[4] & ~3
    name, methods = words(ro - 0x1000 + 16, 2)
    require(data[name - 0x1000:].startswith(b"GLoftApp\0"), "Unexpected delegate name")
    stride, count = words(methods - 0x1000, 2)
    require(stride == 12 and count == 7, "Unexpected delegate methods")
    delegate = delegate_selector = 0
    for i in range(count):
        selector, signature, imp = words(methods - 0x1000 + 8 + 12 * i, 3)
        if data[selector - 0x1000:].startswith(b"applicationDidFinishLaunching:\0"):
            require(data[signature - 0x1000:].startswith(b"v12@0:4@8\0"), "Wrong delegate ABI")
            delegate, delegate_selector = imp, selector
    require(delegate == 0x5d498, "Unknown delegate entry")
    require(entries[names.index("__Z12OGLRefresh3Dv")][-1] == 0x5c2fc and
            entries[names.index("_UIViewEndRender")][-1] == 0x5dbdc, "Unknown render helpers")
    require(entries[names.index("__ZN7Lib3DGL15CreateGLTextureERjjjPKhjjjb")][-1] == 0x52810 and
            entries[names.index("__ZN7Lib3DGL26paint2DModuleImmediateModeEiiiijPKfi")][-1] == 0x536e4,
            "Unknown texture helpers")
    checksum = 2166136261
    for byte in data:
        checksum = ((checksum ^ byte) * 16777619) & 0xffffffff
    return {
        "segments": [text, dat], "size": len(data), "fnv": checksum,
        "rebases": sorted(rebases.items()), "constructors": constructors, "main": main, "delegate": delegate,
        "delegate_selector": delegate_selector,
        "plt": [(slot, name) for slot, name, is_call in imports if is_call],
        "imports": sorted(set(names[i] for i, entry in enumerate(entries) if entry[0] == 1)),
        "external_data_slots": len(external), "libraries": libraries,
    }

def header(meta):
    lines = ["/* Generated from the hash-pinned executable. */",
             f"#define EXPECTED_SIZE {meta['size']}u",
             f"#define EXPECTED_FNV {meta['fnv']:#x}u",
             f"#define GAME_MAIN {meta['main']:#x}u",
             f"#define GAME_DELEGATE {meta['delegate']:#x}u",
             f"#define GAME_DELEGATE_SELECTOR {meta['delegate_selector']:#x}u"]
    lines.extend(["#define GAME_CLEAR_HELPER 0x5c2fcu", "#define GAME_PRESENT_HELPER 0x5dbdcu"])
    lines.extend(["#define GAME_UPLOAD_HELPER 0x52810u", "#define GAME_QUAD_HELPER 0x536e4u"])
    lines.append("static const uint32_t segments[][4] = {")
    lines.extend("    {" + ", ".join(hex(i) for i in s) + "}," for s in meta["segments"])
    lines.append("};\nstatic const uint32_t relocations[][2] = {")
    lines.extend(f"    {{{a:#x}, {b:#x}}}," for a, b in meta["rebases"])
    lines.append("};\nstatic const uint32_t constructors[] = {" +
                 ", ".join(hex(x) for x in meta["constructors"]) + "};")
    lines.append("static const struct { uint32_t slot; const char *name; } calls[] = {")
    lines.extend(f"    {{{addr:#x}, {json.dumps(name)}}}," for addr, name in meta["plt"])
    return "\n".join(lines + ["};\n"])

if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("input", type=Path, help="Restored IPA or prepared ASPHALT4 executable")
    p.add_argument("--out", type=Path, default=Path("build"))
    p.add_argument("--reference-rebases", type=Path,
                   help="Optional RBS1 relocation data generated from the same executable")
    args = p.parse_args()
    if zipfile.is_zipfile(args.input):
        with zipfile.ZipFile(args.input) as ipa, ipa.open("Payload/ASPHALT4.app/ASPHALT4") as source:
            data = source.read(2060145)
    else:
        with args.input.open("rb") as source:
            data = source.read(2060145)
    require(hashlib.sha256(data).hexdigest() == EXEC_SHA256, "Unrecognised executable SHA-256")
    reference_rebases = ()
    if args.reference_rebases:
        raw = args.reference_rebases.read_bytes()
        require(len(raw) >= 8 and raw[:4] == b"RBS1", "Invalid RBS1 header")
        count, = struct.unpack_from("<I", raw, 4)
        require(len(raw) == 8 + 4 * count, "Invalid RBS1 size")
        reference_rebases = struct.unpack_from(f"<{count}I", raw, 8)
    meta = inventory(data, reference_rebases)
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / "guest.h").write_text(header(meta))
    (args.out / "ASPHALT4").write_bytes(data)
    (args.out / "inventory.json").write_text(json.dumps(meta, indent=2) + "\n")
    print(f"{len(meta['rebases'])} scoped rebases, {len(meta['plt'])} call slots, "
          f"{len(meta['imports'])} imports, {len(meta['constructors'])} initializers")
