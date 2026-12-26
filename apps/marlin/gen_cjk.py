"""Generate the read-only 14px (2 bits/pixel) GB2312 fallback from Noto Sans SC VF."""
import struct
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

font = ImageFont.truetype(sys.argv[1], 14)
font.set_variation_by_axes([450])
codes = sorted({ord(c) for a in range(161, 248) for b in range(161, 255)
                for c in bytes([a, b]).decode("gb2312", "ignore")})
data = bytearray(struct.pack("<H", len(codes)))
for code in codes:
    data.extend(struct.pack("<H", code))
for code in codes:
    im = Image.new("L", (14, 14))
    draw = ImageDraw.Draw(im)
    draw.text((7, 12), chr(code), font=font, anchor="ms", fill=255)
    gray = im.tobytes()
    for i in range(0, 196, 4):
        data.append(sum(((gray[i+j]*3+127)//255) << (6-j*2) for j in range(4)))
Path(__file__).with_name("han14.dat").write_bytes(data)
