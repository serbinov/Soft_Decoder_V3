# -*- coding: utf-8 -*-
import os, sys, json, re, unicodedata, argparse
from pypdf import PdfReader

def norm(s):
    s = unicodedata.normalize('NFKC', s)
    s = s.replace('\u00a0', ' ').replace('\u2011', '-').replace('\u00ad', '')
    s = s.replace('\r', ' ').replace('\n', ' ')
    s = re.sub(r'\s+', ' ', s)
    return s.strip().casefold()

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pdf')
    ap.add_argument('headings_json')
    ap.add_argument('out_json')
    ap.add_argument('--report', default=None)
    args = ap.parse_args()
    reader = PdfReader(args.pdf)
    pages = [norm((p.extract_text() or '')) for p in reader.pages]
    with open(args.headings_json, encoding='utf-8') as f:
        headings = json.load(f)
    mapping = {}
    missing = []
    for h in headings:
        text = h['text']
        n = norm(text)
        pages_found = [i+1 for i, pt in enumerate(pages) if n and n in pt]
        if pages_found:
            mapping[text] = max(pages_found)
        else:
            missing.append(text)
    with open(args.out_json, 'w', encoding='utf-8') as f:
        json.dump(mapping, f, ensure_ascii=False, indent=2)
    print('pages', len(pages), 'headings', len(headings), 'mapped', len(mapping), 'missing', len(missing))
    if missing:
        for m in missing:
            print('MISSING:', m)
    if args.report:
        with open(args.report, 'w', encoding='utf-8') as f:
            for i, p in enumerate(pages, 1):
                f.write('=== PAGE %d ===\n%s\n' % (i, p))
    # also write a simplified page-start listing
    for h in headings[:80]:
        t = h['text']
        print(('%3s  %s' % (mapping.get(t, '?'), t)))

if __name__ == '__main__':
    main()
