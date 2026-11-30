"""Guardians.exe's icon (guardians.ico, built into the exe by guardians.rc): a stylized italic G whose crossbar becomes
a lightning bolt striking down to the left, in an electric cyan-to-violet gradient with a glow, on a dark tile.
Drawn at 4096 px (corners rounded by blurring and re-cutting the shape) and scaled down for each size; 16 to 32 px come
from a plainer, larger drawing. Every size is stored as a PNG. Needs Pillow.
    python make_icon.py <folder> [previews]    writes <folder>/guardians.ico (and preview PNGs with "previews")"""
import io, struct, sys, pathlib
from PIL import Image, ImageChops, ImageDraw, ImageFilter

out = pathlib.Path(sys.argv[1])
want_previews = len(sys.argv) > 2
N = 4096

def hexrgb(s):
    return tuple(int(s[i:i + 2], 16) for i in (1, 3, 5))

def gradient(size, stops, direction):
    """a linear gradient through (position 0..1, '#rrggbb') stops along direction (dx, dy)"""
    w, h = size
    small = Image.new('RGB', (256, 256))
    px = small.load()
    dx, dy = direction
    for y in range(256):
        for x in range(256):
            t = (x / 255 * dx + y / 255 * dy) / (abs(dx) + abs(dy))
            t = min(max(t, 0.0), 1.0)
            for (t0, c0), (t1, c1) in zip(stops, stops[1:]):
                if t0 <= t <= t1:
                    f = (t - t0) / (t1 - t0) if t1 > t0 else 0
                    a, b = hexrgb(c0), hexrgb(c1)
                    px[x, y] = tuple(round(p + (q - p) * f) for p, q in zip(a, b))
                    break
    return small.resize((w, h), Image.BICUBIC)

def g_mask(box, rounding):
    """the G in box (x0, y0, x1, y1): drawn upright in 0..104 units, slanted, then its corners rounded"""
    slant = 0.24                                      # italic: x moves right by this much per unit up

    def tf(pts):
        x0, y0, x1, y1 = box
        k = (y1 - y0) / 104.0
        width = (104 + 104 * slant) * k
        ox = x0 + ((x1 - x0) - width) / 2
        return [(ox + (x + (104 - y) * slant) * k, y0 + y * k) for x, y in pts]

    m = Image.new('L', (N, N), 0)
    d = ImageDraw.Draw(m)
    # the C: a rounded frame open to the right (top bar, left stroke, a short bottom stroke)
    c = Image.new('L', (N, N), 0)
    dc = ImageDraw.Draw(c)
    steps = 24
    def rounded(x0, y0, x1, y1, r):                   # a rounded rectangle as points (so it can be slanted)
        pts = []
        import math
        for cx, cy, a0 in ((x1 - r, y0 + r, -90), (x1 - r, y1 - r, 0), (x0 + r, y1 - r, 90), (x0 + r, y0 + r, 180)):
            for i in range(steps + 1):
                a = math.radians(a0 + 90 * i / steps)
                pts.append((cx + r * math.cos(a), cy + r * math.sin(a)))
        return pts
    dc.polygon(tf(rounded(0, 0, 96, 70, 22)), fill=255)
    dc.polygon(tf([(22, 20), (140, 20), (140, 50), (22, 50)]), fill=0)        # the counter, open to the right
    dc.polygon(tf([(54, 50), (140, 50), (140, 90), (54, 90)]), fill=0)        # the bottom stroke stops here
    dc.polygon(tf([(92, -5), (140, -5), (140, 20), (86, 20)]), fill=0)        # the top bar's end, cut on a slant
    m = ImageChops.lighter(m, c)
    # the bolt: the crossbar's wedge pointing right, its tail striking down to the left through the bottom stroke
    d = ImageDraw.Draw(m)
    d.polygon(tf([(44, 34), (108, 34), (26, 108), (36, 58)]), fill=255)
    # a notch into the crossbar's left end: the lightning's zigzag
    d.polygon(tf([(44, 34), (64, 34), (49, 47)]), fill=0)
    if rounding:
        m = m.filter(ImageFilter.GaussianBlur(rounding)).point(lambda v: 255 if v >= 128 else 0)
    return m

def tile(small):
    img = Image.new('RGBA', (N, N), (0, 0, 0, 0))
    m = int(N * (0.025 if small else 0.04))
    r = int(N * (0.16 if small else 0.19))
    shape = Image.new('L', (N, N), 0)
    ImageDraw.Draw(shape).rounded_rectangle([m, m, N - m, N - m], radius=r, fill=255)
    bg = gradient((N, N), [(0, '#141d38'), (0.5, '#0b1124'), (1, '#05070e')], (0.3, 1))
    img.paste(bg, (0, 0), shape)
    if not small:   # a faint blue light behind the letter, and a thin rim
        glow = Image.new('L', (N, N), 0)
        ImageDraw.Draw(glow).ellipse([N * 0.18, N * 0.14, N * 0.86, N * 0.86], fill=255)
        glow = glow.filter(ImageFilter.GaussianBlur(N * 0.12))
        glow = ImageChops.multiply(glow, shape).point(lambda v: v * 0.45)
        light = Image.new('RGBA', (N, N), hexrgb('#2a4cff') + (255,))
        light.putalpha(glow)
        img = Image.alpha_composite(img, light)
        rim = Image.new('L', (N, N), 0)
        ImageDraw.Draw(rim).rounded_rectangle([m, m, N - m, N - m], radius=r, outline=255, width=int(N * 0.006))
        img.paste(Image.new('RGBA', (N, N), (110, 150, 255, 70)), (0, 0), rim)
    return img

def icon(small):
    img = tile(small)
    pad = N * (0.13 if small else 0.18)
    g = g_mask((pad, pad * (0.95 if small else 0.92), N - pad, N - pad * (0.95 if small else 0.92)), N * (0.006 if small else 0.009))
    x0, y0, x1, y1 = g.getbbox()                     # the gradient spans the letter itself
    face = Image.new('RGB', (N, N))
    face.paste(gradient((x1 - x0, y1 - y0), [(0, '#7afcff'), (0.35, '#38a6ff'), (0.65, '#4a62ff'), (1, '#a24dff')], (0.45, 1)), (x0, y0))
    if not small:
        halo = g.filter(ImageFilter.GaussianBlur(N * 0.016)).point(lambda v: v * 0.5)
        gl = Image.new('RGBA', (N, N), hexrgb('#3aa8ff') + (255,))
        gl.putalpha(halo)
        img = Image.alpha_composite(img, gl)
    img.paste(face, (0, 0), g)
    if not small:   # a bright edge along the top of every stroke
        edge = ImageChops.subtract(g, ImageChops.offset(g, 0, int(N * 0.008)))
        img.paste(Image.new('RGBA', (N, N), (225, 250, 255, 255)), (0, 0), edge.point(lambda v: v * 0.55))
    return img

big = icon(False)
small = icon(True)
sizes = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
imgs = {s: (small if s <= 32 else big).resize((s, s), Image.LANCZOS) for s in sizes}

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

if want_previews:
    big.resize((512, 512), Image.LANCZOS).save(out / 'preview-512.png')
    row = Image.new('RGBA', (16 + sum(s * 4 + 16 for s in [16, 24, 32, 48]), 48 * 4 + 32), (40, 40, 40, 255))
    x = 16
    for s in [16, 24, 32, 48]:
        row.alpha_composite(imgs[s].resize((s * 4, s * 4), Image.NEAREST), (x, 16))
        x += s * 4 + 16
    row.save(out / 'preview-small.png')
print('guardians.ico:', len(hdr) + sum(map(len, blobs)), 'bytes')
