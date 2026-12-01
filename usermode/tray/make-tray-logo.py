"""Draw the charging case at Windows notification-area icon sizes."""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFilter


def charging_case(size):
    # The lid seam and the single status light must survive a 16 px rendering.
    scale = 16
    image = Image.new("RGBA", (size * scale, size * scale))
    draw = ImageDraw.Draw(image)
    unit = image.width / 16

    def box(*coords):
        return tuple(round(value * unit) for value in coords)

    ink = (49, 50, 53, 255)
    draw.rounded_rectangle(box(.25, 1.65, 15.75, 14.35), radius=round(4.3 * unit),
                           fill="white", outline=ink, width=round(.65 * unit))
    seam = [(1, 6.05), (3.8, 6.7), (6, 6.85), (10, 6.85), (12.2, 6.7), (15, 6.05)]
    draw.line([box(x, y) for x, y in seam], fill=ink, width=round(1.25 * unit))
    draw.rounded_rectangle(box(6.75, 9.3, 9.25, 10.7), radius=round(.7 * unit), fill=ink)
    return image.resize((size, size), Image.Resampling.LANCZOS)


sizes = (16, 20, 24, 32, 40, 48, 64, 128, 256)
frames = [charging_case(size) for size in sizes]
frames[-1].save(Path(__file__).with_name("tray-logo.ico"), sizes=[im.size for im in frames],
                append_images=frames[:-1], bitmap_format="bmp")

# The open panel uses the same earbud silhouettes as the app icon, in white.
# A narrow dark edge preserves their shape on a light taskbar.
original = Image.open(Path(__file__).with_name("app.ico")).ico.getimage((256, 256))
mask = original.convert("RGBA").getchannel("A")
earbuds = []
for size in sizes:
    edge = mask.filter(ImageFilter.MaxFilter(11)).resize((size, size), Image.Resampling.LANCZOS)
    frame = Image.new("RGBA", (size, size), (49, 50, 53))
    frame.putalpha(edge)
    white = Image.new("RGBA", frame.size, "white")
    white.putalpha(mask.resize(frame.size, Image.Resampling.LANCZOS))
    frame.alpha_composite(white)
    earbuds.append(frame)
earbuds[-1].save(Path(__file__).with_name("tray-buds.ico"), sizes=[im.size for im in earbuds],
                 append_images=earbuds[:-1], bitmap_format="bmp")

# Split the case at its seam. The buds rise behind the front wall while
# the lid tilts back, then the case slips below the notification-area slot.
case = charging_case(256)
lid = case.crop((0, 0, 256, 106))
body = case.crop((0, 106, 256, 256))
for step in range(1, 8):
    t = step / 8
    lift = min(1, t / .45)
    drop = max(0, (t - .30) / .70)
    body_y = 106 + round(155 * drop * drop)
    frame = Image.new("RGBA", case.size)
    lid_height = round(106 - 61 * lift)
    frame.alpha_composite(lid.resize((256, lid_height), Image.Resampling.LANCZOS),
                          (0, body_y - lid_height - round(38 * lift)))
    side = round(168 + 88 * t)
    buds = earbuds[-1].resize((side, side), Image.Resampling.LANCZOS)
    frame.alpha_composite(buds, ((256 - side) // 2, round(114 * (1 - t) ** 2)))
    frame.alpha_composite(body, (0, body_y))
    frame.save(Path(__file__).with_name(f"tray-lift-{step}.ico"), sizes=[(n, n) for n in sizes if n <= 64],
               bitmap_format="bmp")
