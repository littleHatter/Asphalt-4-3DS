"""Convert exported Asphalt 4 UI sheets to editable PNGs and back (requires Pillow)."""
import argparse
from pathlib import Path
import struct
from PIL import Image

def original(path):
    data = path.read_bytes()
    width, height = struct.unpack_from('<II', data)
    if not (0 < width <= 1024 and 0 < height <= 1024 and len(data) == 8 + 4 * width * height):
        raise ValueError(f'Invalid atlas: {path}')
    return Image.frombytes('RGBA', (width, height), data[8:])

def convert(args):
    args.output.mkdir(parents=True, exist_ok=True)
    suffix = '*.rgba' if args.mode == 'export' else '*.png'
    files = sorted(args.input.glob(suffix))
    if not files:
        raise SystemExit(f'No {suffix} files in {args.input}')
    for path in files:
        if args.mode == 'export':
            original(path).save(args.output / (path.stem + '.png'))
        else:
            expected = original(args.originals / (path.stem + '.rgba')).size
            with Image.open(path) as image:
                if image.size != expected:
                    raise ValueError(f'{path}: expected {expected}, got {image.size}')
                pixels = image.convert('RGBA').tobytes()
            (args.output / (path.stem + '.rgba')).write_bytes(struct.pack('<II', *expected) + pixels)

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest='mode', required=True)
    for command in ('export', 'pack'):
        mode = modes.add_parser(command)
        mode.add_argument('input', type=Path)
        mode.add_argument('output', type=Path)
        if command == 'pack':
            mode.add_argument('--originals', type=Path, required=True)
    convert(parser.parse_args())
