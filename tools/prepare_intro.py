"""Prepare the Asphalt 4 intro from your own iOS game archive using FFmpeg."""
import argparse
from pathlib import Path
from shutil import copyfileobj
from struct import pack
import subprocess
from tempfile import TemporaryDirectory
from zipfile import ZipFile

FRAME_BYTES = 360 * 240 * 2
FPS = 20
RATE = 24000


def prepare(ipa, output, ffmpeg):
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=output.parent) as folder:
        root = Path(folder)
        movie, video, audio = (root / name for name in ('asphalt4.mp4', 'frames.raw', 'sound.pcm'))
        with ZipFile(ipa) as source:
            matches = [name for name in source.namelist()
                       if name.startswith('Payload/') and name.lower().endswith('/asphalt4.mp4')]
            if len(matches) != 1:
                raise ValueError('Expected exactly one asphalt4.mp4 in the IPA')
            with source.open(matches[0]) as src, movie.open('wb') as dest:
                copyfileobj(src, dest)

        command = [ffmpeg, '-nostdin', '-hide_banner', '-loglevel', 'error', '-i', str(movie)]
        subprocess.run(command + [
            '-map', '0:v:0', '-an', '-vf',
            'fps=20,scale=360:240:flags=lanczos,transpose=clock',
            '-pix_fmt', 'rgb565le', '-f', 'rawvideo', str(video)
        ], check=True)
        frames, fraction = divmod(video.stat().st_size, FRAME_BYTES)
        if fraction or not 0 < frames <= FPS * 90:
            raise ValueError('Unexpected intro frame count')
        samples = frames * RATE // FPS
        subprocess.run(command + [
            '-map', '0:a:0', '-vn', '-ar', str(RATE), '-ac', '2',
            '-af', f'aresample={RATE},apad,atrim=end_sample={samples}',
            '-f', 's16le', str(audio)
        ], check=True)
        if audio.stat().st_size != samples * 4:
            raise ValueError('Unexpected intro audio length')
        packed = root / 'intro.a4v'
        with packed.open('wb') as dest:
            dest.write(pack('<4sII', b'A4V1', frames, samples))
            for part in (audio, video):
                with part.open('rb') as src:
                    copyfileobj(src, dest)
        packed.replace(output)
        print(f'{output}: {frames} frames, {frames / FPS:.2f} s, {output.stat().st_size / 2**20:.1f} MiB')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ipa', type=Path)
    parser.add_argument('output', type=Path, nargs='?',
                        default=Path('3ds/Asphalt4/intro.a4v'))
    parser.add_argument('--ffmpeg', default='ffmpeg')
    args = parser.parse_args()
    prepare(args.ipa, args.output, args.ffmpeg)
