# -*- coding: utf-8 -*-
"""Create the white transparent cover logo from reference/branding/logo.png."""
import argparse
import os
from PIL import Image

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', default=os.path.join(BASE, 'reference', 'branding', 'logo.png'))
    ap.add_argument('--out', default=os.path.join(BASE, 'assets', 'logo_white.png'))
    args = ap.parse_args()
    src = Image.open(args.src).convert('RGB')
    gray = src.convert('L')
    alpha = gray.point(lambda x: 255 - x)
    out = Image.new('RGBA', src.size, (255, 255, 255, 0))
    out.putalpha(alpha)
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    out.save(args.out)
    print('saved', args.out)

if __name__ == '__main__':
    main()
