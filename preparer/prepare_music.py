#!/usr/bin/env python3
"""Convert the ten original music tracks to the 3DS player's PCM format."""
import argparse
from pathlib import Path
import shutil
import subprocess
from media_process import run_ffmpeg
from tempfile import TemporaryDirectory
from zipfile import ZipFile

TRACKS = ("m_title", "m_menu", "m_win", "m_lose", *(f"m_bgm{i}" for i in range(1, 7)))


def convert_music(ipa_path, folder, ffmpeg="ffmpeg"):
    if not shutil.which(ffmpeg):
        raise ValueError(f"FFmpeg not found: {ffmpeg}")
    folder.mkdir(parents=True, exist_ok=True)
    with ZipFile(ipa_path) as ipa, TemporaryDirectory(dir=folder) as temp:
        stage = Path(temp)
        source = stage / "track.m4a"
        for track in TRACKS:
            with ipa.open(f"Payload/ASPHALT4.app/{track}.m4a") as inp, source.open("wb") as out:
                shutil.copyfileobj(inp, out)
            output = stage / f"{track}.pcm"
            run_ffmpeg([ffmpeg, "-nostdin", "-loglevel", "error", "-y", "-i", str(source),
                            "-map", "0:a:0", "-ac", "2", "-ar", "32000",
                            "-c:a", "pcm_s16le", "-f", "s16le", str(output)])
            size = output.stat().st_size
            if size == 0 or size % 4:
                raise ValueError(f"Invalid PCM output for {track}")
        for track in TRACKS:
            filename = f"{track}.pcm"
            (stage / filename).replace(folder / filename)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ipa", type=Path)
    parser.add_argument("folder", type=Path, help="The music directory beside the 3DSX")
    parser.add_argument("--ffmpeg", default="ffmpeg")
    args = parser.parse_args()
    try:
        convert_music(args.ipa, args.folder, args.ffmpeg)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Music conversion failed: {error}\n")
    print(f"Converted {len(TRACKS)} tracks into {args.folder}")
