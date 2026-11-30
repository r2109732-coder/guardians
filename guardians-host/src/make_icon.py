"""Guardians.exe's icon (guardians.ico, built into the exe by guardians.rc): a stylized G - octagonal and chamfered,
with a cut terminal and a slanted bar - on a dark tile. Drawn at 4096 px and scaled down for each size (16 to 32 px from
a bolder drawing); every size is stored as a PNG. Needs Pillow.
    python make_icon.py <folder> [previews]    writes <folder>/guardians.ico (and preview PNGs with "previews")"""
import io, struct, sys, pathlib
from PIL import Image, ImageDraw, ImageFilter

out = pathlib.Path(sys.argv[1])
want_previews = len(sys.argv) > 2
S = 4                       # drawn in 1024 units at 4x
N = 1024 * S

def P(pts):
    return [(x * S, y * S) for x, y in pts]

def octagon(c, h, k):
    return [(c - h + k, c - h), (c + h - k, c - h), (c + h, c - h + k), (c + h, c + h - k),
            (c + h - k, c + h), (c - h + k, c + h), (c - h, c + h - k), (c - h, c - h + k)]

def vgrad(size, stops):
    """a vertical gradient through (position 0..1, (r, g, b)) stops"""
    w, h = size
    col = Image.new('RGB', (1, h))
    px = col.load()
    for y in range(h):
        t = y / (h - 1)
        for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
            if t0 <= t <= t1:
                f = (t - t0) / (t1 - t0) if t1 > t0 else 0
                px[0, y] = tuple(round(a + (b - a) * f) for a, b in zip(c0, c1))
                break
    return col.resize((w, h))

def hexrgb(s):
    return tuple(int(s[i:i + 2], 16) for i in (1, 3, 5))

def master(small=False):
    img = Image.new('RGBA', (N, N), (0, 0, 0, 0))
    # the tile: a rounded square, dark steel, lighter at the top
    m = 24 if small else 40
    tile = Image.new('L', (N, N), 0)
    ImageDraw.Draw(tile).rounded_rectangle([m * S, m * S, (1024 - m) * S, (1024 - m) * S], radius=(150 if small else 190) * S, fill=255)
    bg = vgrad((N, N), [(0, hexrgb('#243142')), (0.55, hexrgb('#121a24')), (1, hexrgb('#080b10'))])
    img.paste(bg, (0, 0), tile)
    if not small:   # a thin light rim
        rim = Image.new('L', (N, N), 0)
        ImageDraw.Draw(rim).rounded_rectangle([m * S, m * S, (1024 - m) * S, (1024 - m) * S], radius=190 * S, outline=255, width=6 * S)
        img.paste(Image.new('RGBA', (N, N), (120, 150, 180, 90)), (0, 0), rim)

    # the G
    c = 512
    R, t, k = (370, 150, 150) if small else (330, 120, 130)
    r = R - t
    ki = k - t * (2 ** 0.5 - 1)
    g = Image.new('L', (N, N), 0)
    d = ImageDraw.Draw(g)
    d.polygon(P(octagon(c, R, k)), fill=255)
    d.polygon(P(octagon(c, r, ki)), fill=0)
    bar_top = c - (10 if small else 20)
    cut = c - r + ki                                   # the terminal: cut level with the inner chamfer's end
    d.rectangle([(c + r - 2) * S, cut * S, (c + R + 4) * S, bar_top * S], fill=0)
    # the bar: from the right side to past the center, its left end slanted
    d.polygon(P([(c - (60 if small else 40), bar_top), (c + R, bar_top), (c + R, bar_top + t), (c - (60 if small else 40) + t * 0.6, bar_top + t)]), fill=255)

    face = vgrad((N, N), [(0, hexrgb('#f4fbff')), (0.42, hexrgb('#8fdcff')), (1, hexrgb('#1f78d6'))])
    if not small:   # a soft glow behind the G
        glow = g.filter(ImageFilter.GaussianBlur(28 * S))
        gl = Image.new('RGBA', (N, N), (70, 180, 255, 255))
        gl.putalpha(glow.point(lambda v: v * 0.55))
        img = Image.alpha_composite(img, gl)
    img.paste(face, (0, 0), g)
    return img

big = master()
small = master(small=True)
sizes = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
imgs = {s: (small if s <= 32 else big).resize((s, s), Image.LANCZOS) for s in sizes}

# the .ico: every size as a PNG
entries, blobs = [], []
for s in sizes:
    b = io.BytesIO()
    imgs[s].save(b, 'PNG', optimize=True)
    blobs.append(b.getvalue())
off = 6 + 16 * len(sizes)
hdr = struct.pack('<HHH', 0, 1, len(sizes))
for s, blob in zip(sizes, blobs):
    hdr += struct.pack('<BBBBHHII', s % 256, s % 256, 0, 0, 1, 32, len(blob), off)
    off += len(blob)
(out / 'guardians.ico').write_bytes(hdr + b''.join(blobs))

# previews: the large one, and the small sizes enlarged pixel for pixel
if want_previews:
    big.resize((512, 512), Image.LANCZOS).save(out / 'preview-512.png')
    row = Image.new('RGBA', (16 + sum(s * 4 + 16 for s in [16, 24, 32, 48]), 48 * 4 + 32), (40, 40, 40, 255))
    x = 16
    for s in [16, 24, 32, 48]:
        row.alpha_composite(imgs[s].resize((s * 4, s * 4), Image.NEAREST), (x, 16))
        x += s * 4 + 16
    row.save(out / 'preview-small.png')
print('guardians.ico:', len(hdr) + sum(map(len, blobs)), 'bytes')
