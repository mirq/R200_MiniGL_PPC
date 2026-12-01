#!/usr/bin/env python3
"""The picture examples/r200_dxt_probe.c must show, and a screenshot check.

    dxt_probe_expect.py <1|5> <size> --write expected.png
    dxt_probe_expect.py <1|5> <size> --compare screenshot.png [--tolerance N]

The blocks are built with the probe's formulas and decoded as S3TC defines
them. The comparison covers the 384x384 square at 64,64 of a 640x480
screenshot and allows for a 16-bit screen: the default tolerance is 12 per
8-bit channel. Exit status 0 when at least 99% of the pixels are inside it.
"""
import argparse
import sys

from PIL import Image

SQUARE = 384
ORIGIN = 64
BACKGROUND = (255, 0, 255)


def colour_block(bx, by, dxt1):
    c0 = (((bx * 5 + 3) & 31) << 11) | (((by * 7 + 1) & 63) << 5) | ((bx + by * 3) & 31)
    c1 = c0 ^ 0x5A5A
    if dxt1:
        four = ((bx + by) & 1) != 0
        if four != (c0 > c1):
            c0, c1 = c1, c0
    indices = [[(px + py + bx) & 3 for px in range(4)] for py in range(4)]
    return c0, c1, indices


def alpha_block(bx, by):
    a0 = (bx * 16 + 8) & 255
    a1 = (by * 16 + 4) & 255
    eight = ((bx ^ by) & 1) != 0
    if eight != (a0 > a1):
        a0, a1 = a1, a0
    indices = [[(px + 2 * py + by) & 7 for px in range(4)] for py in range(4)]
    return a0, a1, indices


def rgb565(c):
    r, g, b = c >> 11, (c >> 5) & 63, c & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def palette(c0, c1, dxt1):
    p0, p1 = rgb565(c0), rgb565(c1)
    if not dxt1 or c0 > c1:
        p2 = tuple((2 * a + b) // 3 for a, b in zip(p0, p1))
        p3 = tuple((a + 2 * b) // 3 for a, b in zip(p0, p1))
        return [p0 + (255,), p1 + (255,), p2 + (255,), p3 + (255,)]
    p2 = tuple((a + b) // 2 for a, b in zip(p0, p1))
    return [p0 + (255,), p1 + (255,), p2 + (255,), (0, 0, 0, 0)]


def alphas(a0, a1):
    if a0 > a1:
        return [a0, a1] + [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
    return [a0, a1] + [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]


def decode(kind, size):
    """The size x size image as rows of (r, g, b, a)."""
    dxt1 = kind == 1
    image = [[None] * size for _ in range(size)]
    for by in range(size // 4):
        for bx in range(size // 4):
            c0, c1, indices = colour_block(bx, by, dxt1)
            colours = palette(c0, c1, dxt1)
            if not dxt1:
                a0, a1, alpha_indices = alpha_block(bx, by)
                table = alphas(a0, a1)
            for py in range(4):
                for px in range(4):
                    r, g, b, a = colours[indices[py][px]]
                    if not dxt1:
                        a = table[alpha_indices[py][px]]
                    image[by * 4 + py][bx * 4 + px] = (r, g, b, a)
    return image


def expected(kind, size):
    image = decode(kind, size)
    out = Image.new("RGB", (640, 480), BACKGROUND)
    pixels = out.load()
    for y in range(SQUARE):
        ty = int((y + 0.5) * size / SQUARE)
        for x in range(SQUARE):
            r, g, b, a = image[ty][int((x + 0.5) * size / SQUARE)]
            pixels[ORIGIN + x, ORIGIN + y] = tuple(
                (c * a + back * (255 - a) + 127) // 255 for c, back in zip((r, g, b), BACKGROUND))
    return out


def compare(kind, size, path, tolerance):
    want = expected(kind, size).load()
    shot = Image.open(path).convert("RGB")
    if shot.size != (640, 480):
        sys.exit(f"{path}: {shot.size[0]}x{shot.size[1]}, expected 640x480")
    got = shot.load()
    step = SQUARE / size
    inside = total = worst = 0
    error_sum = 0
    for y in range(SQUARE):
        for x in range(SQUARE):
            # Texel edges fall on or between screen pixels; skip the pixels a
            # half-pixel offset would move to the neighbouring texel.
            fx, fy = (x + 0.5) % step, (y + 0.5) % step
            if step > 2 and (min(fx, step - fx) < 1 or min(fy, step - fy) < 1):
                continue
            error = max(abs(a - b) for a, b in zip(want[ORIGIN + x, ORIGIN + y], got[ORIGIN + x, ORIGIN + y]))
            total += 1
            error_sum += error
            worst = max(worst, error)
            inside += error <= tolerance
    share = 100.0 * inside / total
    print(f"DXT{kind} {size}x{size}: {inside}/{total} pixels within {tolerance} ({share:.2f}%), "
          f"mean error {error_sum / total:.2f}, worst {worst}")
    return share >= 99.0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("kind", type=int, choices=(1, 5))
    parser.add_argument("size", type=int)
    parser.add_argument("--write")
    parser.add_argument("--compare")
    parser.add_argument("--tolerance", type=int, default=12)
    args = parser.parse_args()
    if args.size < 16 or args.size > 512 or args.size & (args.size - 1):
        sys.exit("size: a power of two from 16 to 512")
    if args.write:
        expected(args.kind, args.size).save(args.write)
    if args.compare and not compare(args.kind, args.size, args.compare, args.tolerance):
        sys.exit(1)


if __name__ == "__main__":
    main()
