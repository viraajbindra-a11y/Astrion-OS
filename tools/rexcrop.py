#!/usr/bin/env python3
"""rexcrop.py <in.png> <out.png> [L T R B] -- crop a frame so a reviewer can
read the part that carries the evidence without paying for 1280x800 of
wallpaper. Default box is the Assistant/Terminal body at 1280x800."""
import sys
from PIL import Image
a = sys.argv
box = tuple(int(v) for v in a[3:7]) if len(a) > 6 else (150, 165, 1010, 500)
Image.open(a[1]).crop(box).save(a[2])
print("cropped", a[2], box)
