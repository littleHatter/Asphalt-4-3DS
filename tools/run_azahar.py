#!/usr/bin/env python3
"""Run the probe through a Linux Azahar Libretro core with an isolated SD."""
import argparse
import ctypes as c
import shutil
import zipfile
from pathlib import Path
from tempfile import TemporaryDirectory

class Game(c.Structure):
    _fields_ = [("path", c.c_char_p), ("data", c.c_void_p),
                ("size", c.c_size_t), ("meta", c.c_char_p)]

class Variable(c.Structure):
    _fields_ = [("key", c.c_char_p), ("value", c.c_char_p)]

# Centers measured within the 480x320 touchHLE game viewport.
JOYPAD = dict(B=0, Y=1, SELECT=2, START=3, LEFT=6, RIGHT=7, A=8, X=9, L=10, R=11)
RACE_TAP_TARGETS = {"title": (240, 259), "race": (208, 290), "car": (450, 87), "ready": (312, 279)}


def race_tap(frame, target):
    x, y = RACE_TAP_TARGETS[target]
    return frame, 40 + round(x * 320 / 480), 240 + round(y * 240 / 320)


def run(core_path, app, frames, output, guest, ipa_path, taps, title_tap, keys, music, dsp_firmware, hle_dsp_fixture):
    core = c.CDLL(str(core_path.resolve()))
    core.retro_load_game.argtypes = [c.POINTER(Game)]
    core.retro_load_game.restype = c.c_bool
    settings = {b"citra_graphics_api": b"Software", b"citra_is_new_3ds": b"New 3DS",
                b"citra_audio_emulation": b"HLE (Fast)"}
    pixel_format = 0
    sampled_frames = []
    frame_number = 0
    video_reported = False

    def video(data, width, height, pitch):
        nonlocal frame_number, video_reported
        frame_number += 1
        if not data or data == c.c_void_p(-1).value or (width, height) != (400, 480):
            return
        step = 4 if pixel_format == 1 else 2
        raw = c.string_at(data, pitch * height)
        samples = []
        for y in (20, 70, 100, 170, 220):
            for x in (20, 100, 150, 300, 380):
                pos = y * pitch + x * step
                value = int.from_bytes(raw[pos:pos + step], "little")
                if pixel_format == 1:
                    samples.append(((value >> 16) & 255, (value >> 8) & 255, value & 255))
                elif pixel_format == 2:
                    samples.append((((value >> 11) & 31) * 255 // 31,
                                    ((value >> 5) & 63) * 255 // 63, (value & 31) * 255 // 31))
                else:
                    samples.append((((value >> 10) & 31) * 255 // 31,
                                    ((value >> 5) & 31) * 255 // 31, (value & 31) * 255 // 31))
        sampled_frames.append((frame_number, samples))
        if ipa_path and not video_reported and any(color not in ((0, 0, 0), (192, 48, 128)) for color in samples):
            print(f"VIDEO first sampled non-black top LCD frame {frame_number}: {samples}", flush=True)
            video_reported = True

    emulated_frame = 0
    title_pressed = False

    audio_blocks = 0
    audio_nonzero = 0

    def audio_batch(data, count):
        nonlocal audio_blocks, audio_nonzero
        audio_blocks += 1
        if any(c.string_at(data, count * 4)):
            audio_nonzero += 1
        return count

    def input_state(port, device, index, button):
        if port or index:
            return 0
        if device == 1:
            return int(any(key == button and first <= emulated_frame < first + length
                           for first, key, length in keys))
        if device != 6:
            return 0
        if title_pressed:
            return {0: 0, 1: 16384, 2: 1}.get(button, 0)
        for first, x, y in taps:
            if first <= emulated_frame < first + 8:
                return {0: x * 65534 // 399 - 32767,
                        1: y * 65534 // 479 - 32767, 2: 1}.get(button, 0)
        return 0

    with TemporaryDirectory(prefix="asphalt-render-") as tmp:
        directory = tmp.encode()

        def environment(cmd, data):
            nonlocal pixel_format
            if cmd in (9, 30, 31):
                c.cast(data, c.POINTER(c.c_char_p))[0] = directory
            elif cmd == 15:
                var = c.cast(data, c.POINTER(Variable)).contents
                if var.key not in settings:
                    return False
                var.value = settings[var.key]
            elif cmd == 10:
                pixel_format = c.cast(data, c.POINTER(c.c_int))[0]
            elif cmd == 16:
                pass
            elif cmd in (17, 51):
                c.cast(data, c.POINTER(c.c_bool))[0] = False
            elif cmd == 52:
                c.cast(data, c.POINTER(c.c_uint))[0] = 0
            else:
                return False
            return True

        callbacks = {
            "environment": (c.CFUNCTYPE(c.c_bool, c.c_uint, c.c_void_p), environment),
            "video_refresh": (c.CFUNCTYPE(None, c.c_void_p, c.c_uint, c.c_uint, c.c_size_t),
                              video),
            "audio_sample": (c.CFUNCTYPE(None, c.c_int16, c.c_int16), lambda *args: None),
            "audio_sample_batch": (c.CFUNCTYPE(c.c_size_t, c.c_void_p, c.c_size_t),
                                   audio_batch),
            "input_poll": (c.CFUNCTYPE(None), lambda: None),
            "input_state": (c.CFUNCTYPE(c.c_int16, *([c.c_uint] * 4)), input_state),
        }
        retained = []
        for name, (signature, function) in callbacks.items():
            callback = signature(function)
            retained.append(callback)
            getattr(core, "retro_set_" + name)(callback)

        folder = Path(tmp) / "Azahar/sdmc/3ds/Asphalt4"
        folder.mkdir(parents=True)
        (folder / "profile-enable-log.txt").touch()
        shutil.copyfile(guest, folder / "ASPHALT4")
        if ipa_path:
            bundle = folder / "ASPHALT4.app"
            bundle.mkdir()
            with zipfile.ZipFile(ipa_path) as ipa:
                for member in ipa.infolist():
                    prefix = "Payload/ASPHALT4.app/"
                    name = member.filename.removeprefix(prefix)
                    if member.filename.startswith(prefix) and "/" not in name and name.endswith(".bar"):
                        with ipa.open(member) as inp, (bundle / name).open("wb") as out:
                            shutil.copyfileobj(inp, out)
        dsp_path = folder.parent / "dspfirm.cdc"
        if dsp_firmware:
            shutil.copyfile(dsp_firmware, dsp_path)
        elif hle_dsp_fixture:
            # This fixture is for an isolated HLE session only. HLE implements the
            # DSP interface itself while libctru requires a file before opening it.
            dsp_path.write_bytes(bytes(0xC288))
        if music:
            shutil.copytree(music, folder / "music")
        log = folder / "render.log"
        core.retro_init()
        try:
            if not core.retro_load_game(c.byref(Game(str(app.resolve()).encode(), None, 0, None))):
                raise SystemExit("Azahar could not load the 3DSX")
            try:
                for emulated_frame in range(frames):
                    core.retro_run()
                    current = log.read_text() if log.exists() else ""
                    title_pressed = (title_tap and "INTRO skip requested" in current and
                                     "TOUCH press" not in current)
                    if current and emulated_frame % 15 == 0:
                        output.write_text(current)
                    if "\nRESULT " in current:
                        for _ in range(4):
                            core.retro_run()
                        break
            finally:
                core.retro_unload_game()
        finally:
            core.retro_deinit()
        result = log.read_text() if log.exists() else "No SD log produced.\n"
        if not ipa_path and "\nRESULT PASS " in result:
            control = next((n for n, samples in sampled_frames if
                            all(all(abs(a - b) <= 4 for a, b in zip(color, (192, 48, 128)))
                                for color in samples)), None)
            black, yellow, green, red, blue = ((0, 0, 0), (255, 255, 0), (0, 255, 0),
                                                (255, 0, 0), (0, 0, 255))
            outside = [black] * 5
            upper = [black, yellow, yellow, green, black]
            lower = [black, red, red, blue, black]
            expected = outside + upper + upper + lower + outside
            colored = next(((n, samples) for n, samples in sampled_frames if
                            control and n > control and samples == expected), None)
            result += f"VIDEO 25 exact top-LCD samples in row order; control={control}; guest={colored}\n"
            if not colored:
                output.write_text(result)
                print(result, end="")
                return 3
        result += f"AUDIO frontend blocks={audio_blocks} nonzero={audio_nonzero}\n"
        output.write_text(result)
        print(result, end="")
        if "\nRESULT PASS " in result:
            return 0
        return 1 if "\nRESULT FAIL " in result else 2

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("core", type=Path)
    parser.add_argument("app", type=Path)
    parser.add_argument("guest", type=Path)
    parser.add_argument("--ipa", type=Path)
    parser.add_argument("--frames", type=int, default=240)
    parser.add_argument("--output", type=Path, default=Path("azahar-render.log"))
    parser.add_argument("--title-tap", action="store_true",
                        help="Press the touchscreen after the intro skip and release once logged")
    parser.add_argument("--tap", nargs=3, type=int, action="append", default=[],
                        metavar=("FRAME", "X", "Y"), help="Tap in the 400x480 emulator layout")
    parser.add_argument("--race-tap", nargs=2, action="append", default=[],
                        metavar=("FRAME", "TARGET"),
                        help="Tap title, race, car, or ready once that screen is visible")
    parser.add_argument("--key", nargs=3, action="append", default=[],
                        metavar=("FRAME", "BUTTON", "FRAMES"))
    parser.add_argument("--music", type=Path, help="Directory of converted PCM tracks")
    dsp = parser.add_mutually_exclusive_group()
    dsp.add_argument("--dsp-firmware", type=Path)
    dsp.add_argument("--hle-dsp-fixture", action="store_true",
                     help="Use a synthetic component in the isolated HLE test SD")
    args = parser.parse_args()
    keys = []
    for frame, name, length in args.key:
        if not frame.isdecimal() or name not in JOYPAD or not length.isdecimal() or int(length) < 1:
            parser.error("--key expects a nonnegative frame, known button and positive duration")
        keys.append((int(frame), JOYPAD[name], int(length)))
    for frame, target in args.race_tap:
        if not frame.isdecimal() or target not in RACE_TAP_TARGETS:
            parser.error("--race-tap requires a nonnegative frame and title, race, car, or ready")
        args.tap.append(race_tap(int(frame), target))
    for frame, x, y in args.tap:
        if frame < 0 or not 40 <= x < 360 or not 240 <= y < 480:
            parser.error("tap must be on the bottom screen at a nonnegative frame")
    raise SystemExit(run(args.core, args.app, args.frames, args.output, args.guest, args.ipa, args.tap, args.title_tap, keys, args.music,
                         args.dsp_firmware, args.hle_dsp_fixture))
