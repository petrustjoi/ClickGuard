"""Render ClickGuard icons (app + paused tray variant) as multi-size .ico files.

Each size is rendered separately with supersampling and size-aware stroke
widths, so 16/20/24 px tray icons stay crisp instead of being blurry
downscales of a large image.
"""
import os
from PIL import Image, ImageDraw, ImageFilter

SIZES = [16, 20, 24, 32, 40, 48, 64, 96, 128, 256]
SS = 8  # supersampling factor

OUT = os.path.join(os.path.dirname(__file__), "..", "res")


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(len(a)))


def gradient(size, c1, c2):
    """Diagonal gradient top-left -> bottom-right."""
    g = Image.new("RGBA", (size, size))
    px = g.load()
    for y in range(size):
        for x in range(size):
            t = (x + y) / (2 * (size - 1))
            px[x, y] = lerp(c1, c2, t) + (255,)
    return g


def render(size, paused=False):
    S = size * SS
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))

    # --- background squircle -------------------------------------------
    if paused:
        c1, c2 = (122, 126, 140), (78, 82, 96)
    else:
        c1, c2 = (124, 108, 255), (46, 139, 255)
    pad = int(S * (0.04 if size >= 32 else 0.0))
    radius = int((S - 2 * pad) * 0.26)
    bgmask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(bgmask).rounded_rectangle(
        [pad, pad, S - pad - 1, S - pad - 1], radius=radius, fill=255)
    # gradient computed small then upscaled (fast + smooth)
    grad = gradient(64, c1, c2).resize((S, S), Image.BICUBIC)
    img.paste(grad, (0, 0), bgmask)

    # soft top sheen
    if size >= 32:
        sheen = Image.new("L", (S, S), 0)
        ImageDraw.Draw(sheen).ellipse(
            [-S * 0.3, -S * 0.75, S * 1.3, S * 0.42], fill=34)
        sheen = sheen.filter(ImageFilter.GaussianBlur(S * 0.06))
        sheen = Image.composite(sheen, Image.new("L", (S, S), 0), bgmask)
        white = Image.new("RGB", (S, S), (255, 255, 255))
        img = Image.alpha_composite(img, Image.merge("RGBA", (*white.split(), sheen)))

    # --- mouse ------------------------------------------------------------
    mw = S * (0.42 if size >= 24 else 0.50)
    mh = S * (0.60 if size >= 24 else 0.68)
    cx, cy = S / 2, S / 2 + S * 0.01
    x0, y0, x1, y1 = cx - mw / 2, cy - mh / 2, cx + mw / 2, cy + mh / 2
    body_r = mw / 2

    # drop shadow
    if size >= 32:
        sh = Image.new("L", (S, S), 0)
        off = S * 0.025
        ImageDraw.Draw(sh).rounded_rectangle(
            [x0, y0 + off, x1, y1 + off], radius=body_r, fill=90)
        sh = sh.filter(ImageFilter.GaussianBlur(S * 0.03))
        img = Image.alpha_composite(
            img, Image.merge("RGBA", (*Image.new("RGB", (S, S), (20, 16, 60)).split(), sh)))

    stroke = max(S * 0.035, SS * (1.25 if size <= 24 else 1.0))
    split_y = y0 + mh * 0.42

    body = Image.new("L", (S, S), 0)
    bd = ImageDraw.Draw(body)
    bd.rounded_rectangle([x0, y0, x1, y1], radius=body_r, fill=255)
    # carve the button seams
    bd.rectangle([x0 - 2, split_y - stroke / 2, x1 + 2, split_y + stroke / 2], fill=0)
    bd.rectangle([cx - stroke / 2, y0 - 2, cx + stroke / 2, split_y], fill=0)

    white = Image.new("RGBA", (S, S), (255, 255, 255, 255))
    img = Image.alpha_composite(img, Image.merge("RGBA", (*white.split()[:3], body)))

    # left button accent (the "guarded" button)
    lb = Image.new("L", (S, S), 0)
    ImageDraw.Draw(lb).rectangle([x0, y0, cx - stroke / 2, split_y - stroke / 2], fill=255)
    lb = Image.composite(lb, Image.new("L", (S, S), 0), body)
    accent = (170, 176, 190) if paused else (94, 234, 196)
    acc = Image.new("RGB", (S, S), accent)
    img = Image.alpha_composite(img, Image.merge("RGBA", (*acc.split(), lb)))

    # scroll wheel pill
    if size >= 32:
        ww, wh = stroke * 0.9, mh * 0.13
        wy = y0 + mh * 0.13
        wl = Image.new("L", (S, S), 0)
        ImageDraw.Draw(wl).rounded_rectangle(
            [cx - ww / 2 - stroke * 0.9, wy, cx + ww / 2 + stroke * 0.9, wy + wh],
            radius=stroke, fill=255)
        ImageDraw.Draw(wl).rectangle([0, 0, S, S], fill=None)
        wcol = Image.new("RGB", (S, S), (90, 96, 120) if paused else (88, 92, 210))
        img = Image.alpha_composite(img, Image.merge("RGBA", (*wcol.split(), wl)))

    return img.resize((size, size), Image.LANCZOS)


def build(name, paused):
    imgs = [render(s, paused) for s in SIZES]
    big = imgs[-1]
    big.save(os.path.join(OUT, name + ".ico"), format="ICO",
             sizes=[(s, s) for s in SIZES], append_images=imgs[:-1])
    render(512, paused).save(os.path.join(OUT, name + "_preview.png"))


if __name__ == "__main__":
    os.makedirs(OUT, exist_ok=True)
    build("app", False)
    build("paused", True)
    print("icons written to", os.path.abspath(OUT))
