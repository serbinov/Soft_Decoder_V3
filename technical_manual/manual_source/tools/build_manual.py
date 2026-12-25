# -*- coding: utf-8 -*-
import os, re, sys, json, argparse
from docx import Document
from docx.shared import Pt, Cm, RGBColor
from docx.enum.text import WD_ALIGN_PARAGRAPH, WD_TAB_ALIGNMENT, WD_TAB_LEADER
from docx.enum.table import WD_TABLE_ALIGNMENT, WD_ALIGN_VERTICAL
from docx.oxml.ns import qn
from docx.oxml import OxmlElement

DEFAULT_BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = None
CONTENT_W = 17.0
TABLE_W = 16.5
BT = chr(96)

PRIMARY = RGBColor(0x1F, 0x3A, 0x5F)
ACCENT = RGBColor(0x2E, 0x75, 0xB6)
TEXT = RGBColor(0x22, 0x2B, 0x36)
MUTED = RGBColor(0x5B, 0x67, 0x75)
WHITE = RGBColor(0xFF, 0xFF, 0xFF)
CODE_COLOR = RGBColor(0x7A, 0x3E, 0x00)

CALL_TYPES = {
    'NOTE':      ('Примечание', '2F5597', 'EAF2FB'),
    'TIP':       ('Совет',      '548235', 'EDF5E9'),
    'IMPORTANT': ('Важно',      'B07A00', 'FFF4D6'),
    'WARNING':   ('Внимание',   'C55A11', 'FDEEE6'),
    'EXAMPLE':   ('Пример',     '6F42C1', 'F1ECF9'),
}

def render_tokens(text, cfg):
    for key, target in (cfg.get('tokens') or {}).items():
        text = text.replace('{{' + key + '}}', str(cfg.get(target, '')))
    return text

def set_font(style, name='Calibri', size=None, bold=None, italic=None, color=None):
    style.font.name = name
    rpr = style.element.get_or_add_rPr()
    rfonts = rpr.find(qn('w:rFonts'))
    if rfonts is None:
        rfonts = OxmlElement('w:rFonts')
        rpr.insert(0, rfonts)
    for attr in ('w:ascii', 'w:hAnsi', 'w:cs', 'w:eastAsia'):
        rfonts.set(qn(attr), name)
    if size is not None:
        style.font.size = Pt(size)
    if bold is not None:
        style.font.bold = bold
    if italic is not None:
        style.font.italic = italic
    if color is not None:
        style.font.color.rgb = color

def set_cell_shading(cell, color):
    tcPr = cell._tc.get_or_add_tcPr()
    for shd in tcPr.findall(qn('w:shd')):
        tcPr.remove(shd)
    shd = OxmlElement('w:shd')
    shd.set(qn('w:val'), 'clear')
    shd.set(qn('w:color'), 'auto')
    shd.set(qn('w:fill'), color)
    tcPr.append(shd)

def set_cell_margins(cell, top=60, bottom=60, left=110, right=110):
    tcPr = cell._tc.get_or_add_tcPr()
    for e in tcPr.findall(qn('w:tcMar')):
        tcPr.remove(e)
    mar = OxmlElement('w:tcMar')
    for name, val in (('top',top),('left',left),('bottom',bottom),('right',right)):
        el = OxmlElement('w:' + name)
        el.set(qn('w:w'), str(val))
        el.set(qn('w:type'), 'dxa')
        mar.append(el)
    tcPr.append(mar)

def set_repeat_header(row):
    trPr = row._tr.get_or_add_trPr()
    if not trPr.findall(qn('w:tblHeader')):
        trPr.append(OxmlElement('w:tblHeader'))

def set_row_cant_split(row):
    trPr = row._tr.get_or_add_trPr()
    if not trPr.findall(qn('w:cantSplit')):
        trPr.append(OxmlElement('w:cantSplit'))

PPR_ORDER = ['pStyle','keepNext','keepLines','pageBreakBefore','framePr','widowControl','numPr','suppressLineNumbers','pBdr','shd','tabs','suppressAutoHyphens','kinsoku','wordWrap','overflowPunct','topLinePunct','autoSpaceDE','autoSpaceDN','bidi','adjustRightInd','snapToGrid','spacing','ind','contextualSpacing','mirrorIndents','suppressOverlap','jc','textDirection','textAlignment','textboxTightWrap','outlineLvl','divId','cnfStyle','rPr','sectPr','pPrChange']

def insert_in_order(parent, child, order):
    name = child.tag.split('}')[-1]
    idx = order.index(name) if name in order else len(order)
    for existing in list(parent):
        ename = existing.tag.split('}')[-1]
        if ename in order and order.index(ename) > idx:
            existing.addprevious(child)
            return
    parent.append(child)

def set_para_bottom_border(paragraph, color='2E75B6', sz=18):
    pPr = paragraph._p.get_or_add_pPr()
    for old in pPr.findall(qn('w:pBdr')):
        pPr.remove(old)
    pBdr = OxmlElement('w:pBdr')
    bottom = OxmlElement('w:bottom')
    bottom.set(qn('w:val'), 'single')
    bottom.set(qn('w:sz'), str(sz))
    bottom.set(qn('w:space'), '1')
    bottom.set(qn('w:color'), color)
    pBdr.append(bottom)
    insert_in_order(pPr, pBdr, PPR_ORDER)

def add_page_field(paragraph, instr, placeholder='1'):
    fld = OxmlElement('w:fldSimple')
    fld.set(qn('w:instr'), instr)
    run = OxmlElement('w:r')
    rPr = OxmlElement('w:rPr')
    rFonts = OxmlElement('w:rFonts')
    for attr in ('w:ascii','w:hAnsi','w:cs','w:eastAsia'):
        rFonts.set(qn(attr), 'Calibri')
    rPr.append(rFonts)
    color = OxmlElement('w:color'); color.set(qn('w:val'), '6B7280'); rPr.append(color)
    sz = OxmlElement('w:sz'); sz.set(qn('w:val'), '16'); rPr.append(sz)
    run.append(rPr)
    t = OxmlElement('w:t'); t.text = placeholder; run.append(t)
    fld.append(run)
    paragraph._p.append(fld)

def spacer(doc, after=4):
    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(after)
    p.paragraph_format.line_spacing = 1.0
    p.add_run('').font.size = Pt(1)
    return p

INLINE_RE = re.compile(r'(\*\*[^*]+\*\*|\*[^*]+\*|' + BT + r'[^' + BT + r']+' + BT + r')')

def add_inline(paragraph, text):
    parts = INLINE_RE.split(text)
    for part in parts:
        if not part:
            continue
        if part.startswith('**') and part.endswith('**') and len(part) >= 4:
            r = paragraph.add_run(part[2:-2]); r.bold = True
        elif part.startswith(BT) and part.endswith(BT) and len(part) >= 2:
            r = paragraph.add_run(part[1:-1])
            r.font.name = 'Consolas'
            r.font.size = Pt(9.5)
            r.font.color.rgb = CODE_COLOR
        elif part.startswith('*') and part.endswith('*') and len(part) >= 2:
            r = paragraph.add_run(part[1:-1]); r.italic = True
        else:
            paragraph.add_run(part)

def logical_lines(text):
    out = []
    cur = None
    def is_block_start(stripped):
        if stripped.startswith(('# ', '## ', '### ', '>', '|', '[[', '- ', '* ')):
            return True
        if re.match(r'^\d+\.\s', stripped):
            return True
        return False
    for raw in text.splitlines():
        if not raw.strip():
            if cur is not None:
                out.append(cur); cur = None
            continue
        stripped = raw.strip()
        if is_block_start(stripped):
            if cur is not None:
                out.append(cur); cur = None
            cur = stripped
        else:
            if cur is None:
                cur = stripped
            else:
                cur = cur.rstrip() + ' ' + stripped
    if cur is not None:
        out.append(cur)
    return out

def parse_cols(line):
    m = re.match(r'^\[\[cols:([^\]]+)\]\]$', line)
    if not m:
        return None
    vals = []
    for x in m.group(1).split(','):
        try:
            vals.append(float(x.strip()))
        except ValueError:
            return None
    return vals

def setup_styles(doc):
    normal = doc.styles['Normal']
    set_font(normal, 'Calibri', 10.5, color=TEXT)
    normal.paragraph_format.line_spacing = 1.15
    normal.paragraph_format.space_after = Pt(5)
    normal.paragraph_format.space_before = Pt(0)

    h1 = doc.styles['Heading 1']
    set_font(h1, 'Calibri Light', 22, bold=True, color=PRIMARY)
    h1.paragraph_format.space_before = Pt(0)
    h1.paragraph_format.space_after = Pt(12)
    h1.paragraph_format.keep_with_next = True
    h1.paragraph_format.line_spacing = 1.0

    h2 = doc.styles['Heading 2']
    set_font(h2, 'Calibri Light', 14, bold=True, color=ACCENT)
    h2.paragraph_format.space_before = Pt(13)
    h2.paragraph_format.space_after = Pt(5)
    h2.paragraph_format.keep_with_next = True
    h2.paragraph_format.line_spacing = 1.05

    h3 = doc.styles['Heading 3']
    set_font(h3, 'Calibri', 11.5, bold=True, color=PRIMARY)
    h3.paragraph_format.space_before = Pt(9)
    h3.paragraph_format.space_after = Pt(3)
    h3.paragraph_format.keep_with_next = True

    cap = doc.styles['Caption']
    set_font(cap, 'Calibri', 8.5, italic=True, color=MUTED)
    cap.paragraph_format.alignment = WD_ALIGN_PARAGRAPH.CENTER
    cap.paragraph_format.space_before = Pt(2)
    cap.paragraph_format.space_after = Pt(11)
    cap.paragraph_format.line_spacing = 1.0

    lb = doc.styles['List Bullet']
    set_font(lb, 'Calibri', 10.5, color=TEXT)
    lb.paragraph_format.line_spacing = 1.12
    lb.paragraph_format.space_after = Pt(2)
    lb.paragraph_format.space_before = Pt(0)

def add_heading(doc, text, level, page_break=False):
    p = doc.add_paragraph(text, style='Heading %d' % level)
    if page_break:
        p.paragraph_format.page_break_before = True
    return p

def add_bullet(doc, text):
    p = doc.add_paragraph(style='List Bullet')
    add_inline(p, text)
    return p

def add_numbered(doc, text):
    p = doc.add_paragraph()
    p.paragraph_format.left_indent = Cm(0.65)
    p.paragraph_format.first_line_indent = Cm(-0.65)
    p.paragraph_format.space_after = Pt(3)
    add_inline(p, text)
    return p

def add_paragraph(doc, text):
    p = doc.add_paragraph()
    add_inline(p, text)
    return p

def add_figure(doc, filename, caption, width_cm, fig_no):
    path = os.path.join(ASSETS, filename)
    if not os.path.exists(path):
        raise FileNotFoundError(path)
    p = doc.add_paragraph()
    p.alignment = WD_ALIGN_PARAGRAPH.CENTER
    p.paragraph_format.space_before = Pt(8)
    p.paragraph_format.space_after = Pt(2)
    p.paragraph_format.line_spacing = 1.0
    p.paragraph_format.keep_with_next = True
    p.add_run().add_picture(path, width=Cm(width_cm))
    cap = doc.add_paragraph(style='Caption')
    r = cap.add_run('Рис. %d. ' % fig_no)
    r.bold = True
    add_inline(cap, caption)
    return p

def add_gallery(doc, caption, items, width_cm, fig_no):
    cols = 2
    n = len(items)
    rows = (n + cols - 1) // cols
    t = doc.add_table(rows=rows, cols=cols)
    t.alignment = WD_TABLE_ALIGNMENT.CENTER
    t.autofit = False
    col_w = TABLE_W / cols
    for j in range(cols):
        t.columns[j].width = Cm(col_w)
    for idx, (fname, label) in enumerate(items):
        r, c = idx // cols, idx % cols
        cell = t.cell(r, c)
        cell.width = Cm(col_w)
        set_cell_margins(cell, top=30, bottom=20, left=40, right=40)
        path = os.path.join(ASSETS, fname)
        if not os.path.exists(path):
            raise FileNotFoundError(path)
        p = cell.paragraphs[0]
        p.alignment = WD_ALIGN_PARAGRAPH.CENTER
        p.paragraph_format.space_before = Pt(2)
        p.paragraph_format.space_after = Pt(1)
        p.paragraph_format.line_spacing = 1.0
        p.paragraph_format.keep_with_next = True
        p.add_run().add_picture(path, width=Cm(width_cm))
        p2 = cell.add_paragraph()
        p2.alignment = WD_ALIGN_PARAGRAPH.CENTER
        p2.paragraph_format.space_before = Pt(0)
        p2.paragraph_format.space_after = Pt(4)
        p2.paragraph_format.line_spacing = 1.0
        p2.paragraph_format.keep_with_next = True
        r = p2.add_run(label)
        r.italic = True
        r.font.size = Pt(8.2)
        r.font.color.rgb = MUTED
    for r in range(rows):
        set_row_cant_split(t.rows[r])
    cap = doc.add_paragraph(style='Caption')
    rr = cap.add_run('Рис. %d. ' % fig_no)
    rr.bold = True
    add_inline(cap, caption)
    return t

def _parse_row(line):
    s = line.strip()
    if s.startswith('|'):
        s = s[1:]
    if s.endswith('|'):
        s = s[:-1]
    return [c.strip() for c in s.split('|')]

def _is_separator(cells):
    nonempty = [c.strip() for c in cells if c.strip()]
    return bool(nonempty) and all(re.fullmatch(r':?-{3,}:?', c) for c in nonempty)

def add_table(doc, rows, widths, add_spacer=True):
    if not rows:
        return
    # remove separator rows (guarded; add_blocks also removes)
    rows = [r for i, r in enumerate(rows) if not (i > 0 and _is_separator(r))]
    if not rows:
        return
    ncol = max(len(r) for r in rows)
    rows = [r + [''] * (ncol - len(r)) for r in rows]
    if not widths or len(widths) != ncol:
        widths = [TABLE_W / ncol] * ncol
    else:
        s = sum(widths)
        widths = [w * TABLE_W / s for w in widths]
    t = doc.add_table(rows=len(rows), cols=ncol)
    t.style = 'Table Grid'
    t.alignment = WD_TABLE_ALIGNMENT.CENTER
    t.autofit = False
    for j, w in enumerate(widths):
        t.columns[j].width = Cm(w)
    for i, row in enumerate(rows):
        set_row_cant_split(t.rows[i])
        if i == 0:
            set_repeat_header(t.rows[i])
        for j, txt in enumerate(row):
            cell = t.cell(i, j)
            cell.width = Cm(widths[j])
            if i == 0:
                set_cell_shading(cell, '1F3A5F')
            elif i % 2 == 0:
                set_cell_shading(cell, 'F2F6FA')
            p = cell.paragraphs[0]
            p.paragraph_format.space_before = Pt(0)
            p.paragraph_format.space_after = Pt(0)
            p.paragraph_format.line_spacing = 1.02
            if i == 0:
                r = p.add_run(txt)
                r.bold = True
                r.font.size = Pt(9.0)
                r.font.color.rgb = WHITE
            else:
                add_inline(p, txt)
                for r in p.runs:
                    r.font.size = Pt(9.2)
    if add_spacer:
        spacer(doc, after=7)
    return t

def add_callout(doc, kind, text, add_spacer=True):
    label, color, fill = CALL_TYPES.get(kind, CALL_TYPES['NOTE'])
    t = doc.add_table(rows=1, cols=2)
    t.alignment = WD_TABLE_ALIGNMENT.CENTER
    t.autofit = False
    bar_w, text_w = 0.18, TABLE_W - 0.18
    t.columns[0].width = Cm(bar_w)
    t.columns[1].width = Cm(text_w)
    set_row_cant_split(t.rows[0])
    cbar, ctext = t.cell(0,0), t.cell(0,1)
    cbar.width = Cm(bar_w); ctext.width = Cm(text_w)
    set_cell_shading(cbar, color)
    set_cell_shading(ctext, fill)
    set_cell_margins(ctext, top=80, bottom=80, left=140, right=120)
    barp = cbar.paragraphs[0]
    barp.paragraph_format.space_before = Pt(0); barp.paragraph_format.space_after = Pt(0)
    barp.paragraph_format.line_spacing = 1.0
    p1 = ctext.paragraphs[0]
    p1.paragraph_format.space_before = Pt(0)
    p1.paragraph_format.space_after = Pt(1)
    p1.paragraph_format.line_spacing = 1.05
    r = p1.add_run(label.upper())
    r.bold = True
    r.font.size = Pt(8.2)
    r.font.color.rgb = RGBColor.from_string(color)
    p2 = ctext.add_paragraph()
    p2.paragraph_format.space_before = Pt(0)
    p2.paragraph_format.space_after = Pt(0)
    p2.paragraph_format.line_spacing = 1.12
    add_inline(p2, text)
    for r in p2.runs:
        r.font.size = Pt(9.5)
    if add_spacer:
        spacer(doc, after=6)

def add_blocks(doc, lines, is_body=False, first_h1_state=None, fig_state=None):
    i = 0
    pending_cols = None
    n = len(lines)
    while i < n:
        line = lines[i]
        if line.startswith('[[cols:'):
            pending_cols = parse_cols(line)
            i += 1
            continue
        if line == '[[pagebreak]]':
            doc.add_page_break()
            i += 1
            continue
        mg = re.match(r'^\[\[gallery:([^|]+)\|(.+)\|([0-9.]+)\]\]$', line)
        if mg:
            items = []
            for pair in mg.group(2).split(';'):
                if '::' in pair:
                    fname, label = pair.split('::', 1)
                    items.append((fname.strip(), label.strip()))
            if items:
                fig_state[0] += 1
                add_gallery(doc, mg.group(1).strip(), items, float(mg.group(3)), fig_state[0])
            i += 1
            continue
        m = re.match(r'^\[\[figure:([^|]+)\|(.*)\|([0-9.]+)\]\]$', line)
        if m:
            fig_state[0] += 1
            add_figure(doc, m.group(1).strip(), m.group(2).strip(), float(m.group(3)), fig_state[0])
            i += 1
            continue
        if line.startswith('# '):
            page_break = bool(is_body)
            if is_body:
                first_h1_state[0] += 1
            add_heading(doc, line[2:].strip(), 1, page_break)
            i += 1
            continue
        if line.startswith('## '):
            add_heading(doc, line[3:].strip(), 2)
            i += 1
            continue
        if line.startswith('### '):
            add_heading(doc, line[4:].strip(), 3)
            i += 1
            continue
        if line.startswith('>'):
            mt = re.match(r'^>\s*\[!([A-Z]+)\]\s*(.*)$', line)
            kind = mt.group(1) if mt else 'NOTE'
            chunks = []
            if mt and mt.group(2).strip():
                chunks.append(mt.group(2).strip())
            i += 1
            while i < n and lines[i].startswith('>'):
                if re.match(r'^>\s*\[![A-Z]+\]', lines[i]):
                    break
                s = lines[i][1:].strip()
                if s:
                    chunks.append(s)
                i += 1
            text = ' '.join(chunks).strip()
            if text:
                add_callout(doc, kind, text, add_spacer=(i < n))
            continue
        if line.startswith('|'):
            rows = []
            while i < n and lines[i].startswith('|'):
                rows.append(_parse_row(lines[i]))
                i += 1
            seps = [k for k, r in enumerate(rows) if _is_separator(r)]
            for k in reversed(seps):
                if k > 0:
                    rows.pop(k)
            widths = pending_cols
            pending_cols = None
            add_table(doc, rows, widths, add_spacer=(i < n))
            continue
        if line.startswith('- '):
            add_bullet(doc, line[2:].strip())
            i += 1
            continue
        if re.match(r'^\d+\.\s', line):
            add_numbered(doc, line)
            i += 1
            continue
        add_paragraph(doc, line)
        i += 1

def add_cover(doc, cfg):
    band = doc.add_table(rows=1, cols=1)
    band.alignment = WD_TABLE_ALIGNMENT.CENTER
    band.autofit = False
    band.columns[0].width = Cm(CONTENT_W)
    cell = band.cell(0,0)
    cell.width = Cm(CONTENT_W)
    set_cell_shading(cell, '1F3A5F')
    set_cell_margins(cell, top=200, bottom=200, left=200, right=200)
    band.rows[0].height = Cm(3.5)
    cell.vertical_alignment = WD_ALIGN_VERTICAL.CENTER
    p = cell.paragraphs[0]
    p.alignment = WD_ALIGN_PARAGRAPH.LEFT
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(0)
    p.add_run().add_picture(os.path.join(ASSETS, 'logo_white.png'), width=Cm(8.0))

    for _ in range(2):
        spacer(doc, after=8)

    p = doc.add_paragraph()
    p.alignment = WD_ALIGN_PARAGRAPH.LEFT
    p.paragraph_format.space_before = Pt(10)
    p.paragraph_format.space_after = Pt(0)
    r = p.add_run(cfg.get('product_short', 'AURA-X'))
    r.font.name = 'Calibri Light'; r.font.size = Pt(44); r.bold = True; r.font.color.rgb = PRIMARY
    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(16)
    r = p.add_run('Звуковой DCC-декодер')
    r.font.size = Pt(16); r.font.color.rgb = ACCENT

    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(4)
    r = p.add_run('РУКОВОДСТВО ПОЛЬЗОВАТЕЛЯ')
    r.font.name = 'Calibri'; r.font.size = Pt(23); r.bold = True; r.font.color.rgb = RGBColor(0x20,0x2A,0x36)
    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(20)
    r = p.add_run(cfg.get('cover_subtitle', 'Устройство и распиновка · веб-интерфейс · конструктор звуковых схем · CV'))
    r.font.size = Pt(11); r.font.color.rgb = MUTED

    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(14)
    set_para_bottom_border(p, color='2E75B6', sz=24)

    p = doc.add_paragraph()
    p.paragraph_format.space_before = Pt(4)
    p.paragraph_format.space_after = Pt(4)
    r = p.add_run(cfg.get('cover_description', 'Практическое руководство по установке, настройке и повседневной\nэксплуатации декодера: описание платы и разъёма, первое подключение\nк Wi-Fi, конструктор звуковых схем и обслуживание.'))
    r.font.size = Pt(12); r.font.color.rgb = RGBColor(0x3A,0x45,0x52)
    p.paragraph_format.line_spacing = 1.25

    for _ in range(5):
        spacer(doc, after=10)

    p = doc.add_paragraph()
    p.alignment = WD_ALIGN_PARAGRAPH.LEFT
    p.paragraph_format.space_before = Pt(0)
    p.paragraph_format.space_after = Pt(0)
    r = p.add_run('Прошивка %s   ·   Редакция %s   ·   %s' % (cfg['firmware'], cfg['revision'], cfg['month_year']))
    r.font.size = Pt(10.5); r.bold = True; r.font.color.rgb = PRIMARY

    p = doc.add_paragraph()
    p.alignment = WD_ALIGN_PARAGRAPH.LEFT
    p.paragraph_format.space_before = Pt(2)
    p.paragraph_format.space_after = Pt(0)
    r = p.add_run('ADDITIPUS · %s · Плата %s' % (cfg.get('product_short', 'AURA-X'), cfg['hardware']))
    r.font.size = Pt(9); r.font.color.rgb = MUTED

def add_section_titles_and_toc(doc, headings, page_map, front_lines):
    add_heading(doc, 'О документе', 1, page_break=True)
    add_blocks(doc, front_lines, is_body=False, first_h1_state=[0], fig_state=[0])
    add_heading(doc, 'Содержание', 1, page_break=True)
    usable = 16.4
    for level, text in headings:
        p = doc.add_paragraph()
        p.paragraph_format.space_before = Pt(5 if level == 1 else 0)
        p.paragraph_format.space_after = Pt(0)
        p.paragraph_format.line_spacing = 1.0
        p.paragraph_format.tab_stops.add_tab_stop(Cm(usable), WD_TAB_ALIGNMENT.RIGHT, WD_TAB_LEADER.DOTS)
        if level == 2:
            p.paragraph_format.left_indent = Cm(0.55)
        r = p.add_run(text)
        r.font.size = Pt(10.5 if level == 1 else 9.5)
        r.bold = (level == 1)
        r.font.color.rgb = PRIMARY if level == 1 else TEXT
        p.add_run('\t')
        page = page_map.get(text) if page_map else None
        rp = p.add_run(str(page) if page is not None else '00')
        rp.font.size = Pt(10.0 if level == 1 else 9.0)
        rp.bold = (level == 1)
        rp.font.color.rgb = PRIMARY if level == 1 else MUTED

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--out', required=True)
    ap.add_argument('--page-map', default=None)
    ap.add_argument('--headings-out', default=None)
    ap.add_argument('--manifest', default=None)
    ap.add_argument('--strict', action='store_true')
    args = ap.parse_args()

    manifest_path = os.path.abspath(args.manifest or os.path.join(DEFAULT_BASE, 'manual.json'))
    base = os.path.dirname(manifest_path)
    with open(manifest_path, encoding='utf-8') as f:
        cfg = json.load(f)

    global ASSETS
    ASSETS = os.path.join(base, cfg.get('assets_dir', 'assets'))

    with open(os.path.join(base, cfg['front']), encoding='utf-8') as f:
        front_text = render_tokens(f.read(), cfg)

    warnings = []
    body_parts = []
    for entry in cfg['sources']:
        rel = entry['file']
        with open(os.path.join(base, rel), encoding='utf-8') as f:
            rendered = render_tokens(f.read(), cfg)
        expected = render_tokens(entry.get('heading', ''), cfg).strip()
        first = next((ln.strip() for ln in rendered.splitlines() if ln.strip()), '')
        if expected and first != expected:
            warnings.append('heading mismatch: %s: expected %r, got %r' % (rel, expected, first))
        body_parts.append(rendered)
    # Every Markdown file in content/ must be declared in the manifest, except
    # the front page and the informative index. This prevents a new section from
    # being silently omitted from the assembled manual.
    content_dir = os.path.join(base, 'content')
    declared = set(os.path.normpath(e['file']).replace('\\', '/') for e in cfg['sources'])
    declared.add(os.path.normpath(cfg['front']).replace('\\', '/'))
    if os.path.isdir(content_dir):
        for root, _dirs, files in os.walk(content_dir):
            for fn in files:
                if not fn.lower().endswith('.md'):
                    continue
                rel = os.path.relpath(os.path.join(root, fn), base).replace('\\', '/')
                if rel == 'content/INDEX.md':
                    continue
                if rel not in declared:
                    warnings.append('file not declared in manifest: %s' % rel)
    if warnings:
        for w in warnings:
            print('WARNING:', w, file=sys.stderr)
        if args.strict:
            raise SystemExit('source tree does not match manifest')
    body_text = '\n\n'.join(body_parts)
    front_lines = logical_lines(front_text)
    body_lines = logical_lines(body_text)

    headings = []
    for ln in body_lines:
        if ln.startswith('# '):
            headings.append((1, ln[2:].strip()))
        elif ln.startswith('## '):
            headings.append((2, ln[3:].strip()))
    headings_out = args.headings_out or os.path.join(base, 'build', 'headings.json')
    os.makedirs(os.path.dirname(os.path.abspath(headings_out)), exist_ok=True)
    with open(headings_out, 'w', encoding='utf-8') as f:
        json.dump([{'level': lvl, 'text': t} for lvl, t in headings], f, ensure_ascii=False, indent=2)
    page_map = {}
    if args.page_map:
        with open(args.page_map, encoding='utf-8') as f:
            raw = json.load(f)
        page_map = {k: v for k, v in raw.items() if isinstance(v, int)}

    doc = Document()
    section = doc.sections[0]
    section.page_width = Cm(21.0)
    section.page_height = Cm(29.7)
    section.left_margin = Cm(2.0)
    section.right_margin = Cm(2.0)
    section.top_margin = Cm(1.7)
    section.bottom_margin = Cm(1.7)
    section.header_distance = Cm(0.8)
    section.footer_distance = Cm(0.8)
    section.different_first_page_header_footer = True

    setup_styles(doc)
    cp = doc.core_properties
    cp.title = cfg.get('title', 'ADDITIPUS AURA-X. Руководство пользователя')
    cp.subject = cfg.get('subject', '')
    cp.author = cfg.get('publisher', 'ADDITIPUS')
    cp.last_modified_by = cfg.get('publisher', 'ADDITIPUS')
    cp.keywords = cfg.get('keywords', '')
    cp.comments = 'Версия прошивки %s. Редакция %s.' % (cfg['firmware'], cfg['revision'])
    cp.category = cfg.get('category', 'Руководство пользователя')

    hp = section.header.paragraphs[0]
    hp.alignment = WD_ALIGN_PARAGRAPH.RIGHT
    hp.paragraph_format.space_before = Pt(0)
    hp.paragraph_format.space_after = Pt(0)
    hr = hp.add_run('%s   ·   Руководство пользователя   ·   прошивка %s' % (cfg.get('product', 'ADDITIPUS AURA-X'), cfg['firmware']))
    hr.font.size = Pt(8); hr.font.color.rgb = MUTED
    set_para_bottom_border(hp, color='CBD5E1', sz=6)
    fp = section.footer.paragraphs[0]
    fp.alignment = WD_ALIGN_PARAGRAPH.CENTER
    fp.paragraph_format.space_before = Pt(0)
    fp.paragraph_format.space_after = Pt(0)
    r = fp.add_run('Стр. '); r.font.size = Pt(8); r.font.color.rgb = MUTED
    add_page_field(fp, 'PAGE')
    r = fp.add_run(' из '); r.font.size = Pt(8); r.font.color.rgb = MUTED
    add_page_field(fp, 'NUMPAGES')
    section.first_page_header.paragraphs[0].text = ''
    section.first_page_footer.paragraphs[0].text = ''

    add_cover(doc, cfg)
    add_section_titles_and_toc(doc, headings, page_map, front_lines)
    add_blocks(doc, body_lines, is_body=True, first_h1_state=[0], fig_state=[0])
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    doc.save(args.out)
    print('saved', args.out, 'headings', len(headings), 'body_lines', len(body_lines))

if __name__ == '__main__':
    main()
