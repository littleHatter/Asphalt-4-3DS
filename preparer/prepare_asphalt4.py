"""Prepare Asphalt 4 on an SD card from the verified iOS 1.3.8 IPA."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
from zipfile import BadZipFile, ZipFile

from prepare_intro import prepare as prepare_intro
from prepare_loading_hints import REPLACEMENTS, update_archive
from prepare_music import convert_music
from prepare_sf import expand_placeholders
from prepare_ui import prepare as prepare_ui

RESOURCES = Path(__file__).resolve().parent
BUNDLE = "Payload/ASPHALT4.app/"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def restore(executable, manifest):
    fingerprint = digest(executable)
    if fingerprint == manifest["restored"]:
        return executable
    if len(executable) != manifest["size"] or fingerprint != manifest["stock"]:
        raise ValueError("Unsupported executable. Select the verified iOS 1.3.8 IPA.")
    output = bytearray(executable)
    for offset, expected, replacement in manifest["changes"]:
        if output[offset] != expected:
            raise ValueError("Patch input does not match the expected byte")
        output[offset] = replacement
    if digest(output) != manifest["restored"]:
        raise ValueError("Restored executable failed verification")
    return output


def default_ffmpeg():
    bundled = RESOURCES / "ffmpeg.exe"
    return str(bundled) if bundled.is_file() else "ffmpeg"


def prepare(ipa, root, ffmpeg, progress=print):
    parent = root / "3ds"
    destination = parent / "Asphalt4"
    if destination.exists():
        raise ValueError(f"{destination} already exists. Choose an empty staging folder.")
    if not shutil.which(ffmpeg):
        raise ValueError("FFmpeg was not found. Supply it with --ffmpeg.")
    manifest = json.loads((RESOURCES / "manifest.json").read_text())
    with ZipFile(ipa) as archive:
        names = archive.namelist()
        for name in ("ASPHALT4", *manifest["assets"]):
            if names.count(BUNDLE + name) != 1:
                raise ValueError(f"Expected one copy of {name} in the IPA.")
        executable = restore(archive.read(BUNDLE + "ASPHALT4"), manifest)
        parent.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(prefix=".asphalt4-", dir=parent) as stage:
            game = Path(stage) / "Asphalt4"
            bundle = game / "ASPHALT4.app"
            bundle.mkdir(parents=True)
            progress("Restored executable verified. Checking original game data.")
            (game / "ASPHALT4").write_bytes(executable)
            for name, expected in manifest["assets"].items():
                data = archive.read(BUNDLE + name)
                if digest(data) != expected:
                    raise ValueError(f"Unexpected contents in {name}.")
                if name.endswith(".bar"):
                    if name == "main.bar":
                        original, _ = REPLACEMENTS[544]
                        REPLACEMENTS[544] = (original, "HOLD A TO ACCELERATE. DOUBLE-TAP A OR PRESS X OR R TO BOOST.")
                        REPLACEMENTS[564] = (REPLACEMENTS[564][0], REPLACEMENTS[544][1])
                        data = update_archive(data)
                    elif name == "tracksl.bar":
                        progress("Applying the San Francisco course fix.")
                        data = expand_placeholders(data)
                    (bundle / name).write_bytes(data)
            progress("Preparing interface textures and soundtrack.")
            prepare_ui(ipa, game / "ui-baked")
            convert_music(ipa, game / "music", ffmpeg)
            progress("Preparing opening movie.")
            prepare_intro(ipa, game / "intro.a4v", ffmpeg)
            shutil.copy2(RESOURCES / "Asphalt4.3dsx", game)
            shutil.copytree(RESOURCES / "race-ui", game / "race-ui")
            game.rename(destination)
    progress(f"Ready: {destination}")
    return destination


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ipa", type=Path)
    parser.add_argument("output", type=Path, help="An empty staging folder or the SD card root")
    parser.add_argument("--ffmpeg", default=default_ffmpeg())
    args = parser.parse_args()
    try:
        prepare(args.ipa, args.output, args.ffmpeg)
    except (OSError, ValueError, KeyError, BadZipFile, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Preparation failed: {error}\n")
