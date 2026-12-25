# -*- coding: utf-8 -*-
"""Crop the original board renders for the appearance gallery.

Input:  reference/from_owner/renders/Screenshot_1..6.jpg
Output: assets/board_top.jpg, board_iso.jpg, board_side_1.jpg,
        board_side_2.jpg, board_iso_bottom.jpg, board_bottom.jpg

The displayed views intentionally keep the full board but remove white margins.
"""
import argparse
import os
from PIL import Image

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAPPING = [
    ('Screenshot_1.jpg', 'board_top.jpg'),
    ('Screenshot_2.jpg', 'board_iso.jpg'),
    ('Screenshot_3.jpg', 'board_side_1.jpg'),
    ('Screenshot_4.jpg', 'board_side_2.jpg'),
    ('Screenshot_5.jpg', 'board_iso_bottom.jpg'),
    ('Screenshot_6.jpg', 'board_bottom.jpg'),
]

def crop_one(src, dst):
    img = Image.open(src).convert('RGB')
    # crop away a narrow outer frame (CAD border artefacts) before looking for content
    margin = 12
    inner = img.crop((margin, margin, img.width - margin, img.height - margin))
    mask = inner.convert('L').point(lambda x: 255 if x < 235 else 0)
    bbox = mask.getbbox()
    if not bbox:
        raise ValueError('empty image: ' + src)
    pad = 16
    box = (max(0, margin + bbox[0] - pad), max(0, margin + bbox[1] - pad),
           min(img.width, margin + bbox[2] + pad), min(img.height, margin + bbox[3] + pad))
    out = img.crop(box)
    out.save(dst, quality=92)
    print('%s -> %s %s (%s)' % (os.path.basename(src), os.path.basename(dst), out.size, box))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--renders', default=os.path.join(BASE, 'reference', 'from_owner', 'renders'))
    ap.add_argument('--out', default=os.path.join(BASE, 'assets'))
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    for src_name, dst_name in MAPPING:
        crop_one(os.path.join(args.renders, src_name), os.path.join(args.out, dst_name))

if __name__ == '__main__':
    main()
