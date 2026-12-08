"""Draws res/app.ico (rounded square, gradient, white music note). Needs Pillow: python tools/make_icon.py"""
import os
from PIL import Image, ImageDraw

S = 1024  # draw big, downscale for smooth edges
img = Image.new("RGBA", (S, S), (0, 0, 0, 0))

# vertical gradient blue -> violet
grad = Image.new("RGBA", (S, S))
top, bottom = (37, 99, 235), (147, 51, 234)
gd = ImageDraw.Draw(grad)
for y in range(S):
    t = y / (S - 1)
    gd.line([(0, y), (S, y)], fill=tuple(int(a + (b - a) * t) for a, b in zip(top, bottom)) + (255,))
mask = Image.new("L", (S, S), 0)
ImageDraw.Draw(mask).rounded_rectangle([40, 40, S - 40, S - 40], radius=220, fill=255)
img.paste(grad, (0, 0), mask)

# music note (two heads joined by a beam)
d = ImageDraw.Draw(img)
white = (255, 255, 255, 255)
d.ellipse([250, 640, 470, 800], fill=white)   # left head
d.ellipse([560, 580, 780, 740], fill=white)   # right head
d.rectangle([410, 270, 470, 720], fill=white)  # left stem
d.rectangle([720, 210, 780, 660], fill=white)  # right stem
d.polygon([(410, 270), (780, 210), (780, 320), (410, 380)], fill=white)  # beam

out = os.path.join(os.path.dirname(__file__), "..", "res", "app.ico")
img.save(out, sizes=[(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)])
img.resize((256, 256), Image.LANCZOS).save(os.path.join(os.path.dirname(__file__), "..", "docs", "icon.png"))
print("wrote", os.path.abspath(out))
