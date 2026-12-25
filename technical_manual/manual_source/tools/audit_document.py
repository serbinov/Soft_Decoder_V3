# -*- coding: utf-8 -*-
"""Quick integrity check for the generated DOCX.

Usage: python tools/audit_document.py build/final.docx [--expect-figures 20]
"""
import argparse
import sys
from docx import Document

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('docx')
    ap.add_argument('--expect-figures', type=int, default=None)
    args = ap.parse_args()
    doc = Document(args.docx)
    texts = [p.text for p in doc.paragraphs]
    for t in doc.tables:
        for row in t.rows:
            for cell in row.cells:
                for p in cell.paragraphs:
                    texts.append(p.text)
    alltext = '\n'.join(texts)
    bad = 0
    for marker in ['[[', ']]', '**', chr(96), '[!', '\u00a7', '\ufffd']:
        n = alltext.count(marker)
        if n:
            bad += n
            print('leftover markup %r: %d' % (marker, n))
    captions = sum(1 for t in texts if t.startswith('Рис. '))
    print('paragraphs:', len(doc.paragraphs))
    print('tables:', len(doc.tables))
    print('inline_shapes:', len(doc.inline_shapes))
    print('figure captions:', captions)
    print('revision comment:', doc.core_properties.comments)
    if args.expect_figures is not None and captions != args.expect_figures:
        print('ERROR: expected %d figures, found %d' % (args.expect_figures, captions))
        bad += 1
    if bad:
        sys.exit(1)

if __name__ == '__main__':
    main()
