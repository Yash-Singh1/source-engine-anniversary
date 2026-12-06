#!/usr/bin/env python3
"""Contact sheets: sheet.py OUTPUT.jpg [--columns N] IMAGE|DIR..."""
import argparse
from pathlib import Path

from PIL import Image, ImageDraw


def sheet(images, output, columns=4, size=(400, 225), labels=None):
    rows = (len(images) + columns - 1) // columns
    canvas = Image.new("RGB", (columns * size[0], rows * (size[1] + 16)), (20, 20, 20))
    draw = ImageDraw.Draw(canvas)
    for i, path in enumerate(images):
        x, y = i % columns * size[0], i // columns * (size[1] + 16)
        with Image.open(path) as image:
            canvas.paste(image.convert("RGB").resize(size, Image.LANCZOS), (x, y))
        label = labels[i] if labels else f"{Path(path).parent.name}/{Path(path).stem}"
        draw.text((x + 4, y + size[1] + 2), label, fill=(255, 255, 0))
    Path(output).parent.mkdir(parents=True, exist_ok=True)
    canvas.save(output, quality=85)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output")
    parser.add_argument("images", nargs="+", type=Path)
    parser.add_argument("--columns", type=int, default=4)
    args = parser.parse_args()
    images = []
    for item in args.images:
        images += sorted(item.glob("*.jpg")) if item.is_dir() else [item]
    sheet(images, args.output, args.columns)


if __name__ == "__main__":
    main()
