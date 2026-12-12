#!/usr/bin/env python3
# xlsx2html.py —— xlsx/ods -> 一份带 sheet 标签页的 HTML，供预览面板重排阅读
#
# 为什么不用 LibreOffice 的 --convert-to html：
#   1) 它只导出活动 sheet，多 sheet 的预算表只看得见第一张；
#   2) 丢失单元格填充色（条件格式标红的那一格没了），而看表格最在意的就是它；
#   3) 字号写成 x-small、边框写成 border="0"，还得再压一遍。
# 这里直接读 OOXML（xlsx 就是个 zip），只取"看得见"的那部分：值、列宽、行高、
# 合并单元格、字体粗细/颜色、填充色、数字格式。公式不重算，用文件里缓存的结果。
#
# 用法：python3 xlsx2html.py <input.xlsx> <outdir>
#       产出 <outdir>/index.html（图片类不涉及，单文件即可）
import sys, os, re, zipfile, html
import xml.etree.ElementTree as ET
from datetime import datetime, timedelta

NS = {
    'm': 'http://schemas.openxmlformats.org/spreadsheetml/2006/main',
    'r': 'http://schemas.openxmlformats.org/officeDocument/2006/relationships',
    'pr': 'http://schemas.openxmlformats.org/package/2006/relationships',
}


def q(tag):
    p, local = tag.split(':')
    return '{%s}%s' % (NS[p], local)


def colnum(ref):
    """A1 -> (行, 列)，列从 1 开始"""
    m = re.match(r'([A-Z]+)(\d+)', ref or '')
    if not m:
        return 0, 0
    c = 0
    for ch in m.group(1):
        c = c * 26 + (ord(ch) - 64)
    return int(m.group(2)), c


def fmt_num(v, fmt_id, code):
    """按 numFmt 把数字变成屏上看到的字符串。只覆盖常见几类，别的一律原样。"""
    try:
        x = float(v)
    except ValueError:
        return v
    pct = False
    decimals = 0
    thousand = False
    if code:
        pct = '%' in code
        decimals = len(re.search(r'0\.(0+)', code).group(1)) if re.search(r'0\.(0+)', code) else 0
        thousand = ',' in code.split('.')[0]
    elif fmt_id in (9, 10):
        pct = True
        decimals = 0 if fmt_id == 9 else 2
    elif fmt_id in (2, 4, 0x27, 0x28):
        decimals = 2
    elif fmt_id in (3, 0x26):
        thousand = True
    elif fmt_id in (1, 0x25):
        decimals = 0
    if pct:
        x *= 100
    s = ('{:,.%df}' % decimals).format(x) if thousand else ('{:.%df}' % decimals).format(x)
    if decimals == 0:
        s = s.rstrip('.')
    return s + ('%' if pct else '')


def fmt_date(v):
    try:
        d = datetime(1899, 12, 30) + timedelta(days=float(v))
        return '%d-%02d-%02d' % (d.year, d.month, d.day)
    except Exception:
        return str(v)


DATE_FMT = {14, 15, 16, 17, 22, 0x2D, 0x2E, 0x2F}


class Book:
    def __init__(self, zf):
        self.zf = zf
        self.shared = []
        self.fonts = []
        self.fills = []
        self.xfs = []
        self.numfmt = {}
        self._read_styles()
        self.sheets = self._read_sheets()

    def _xml(self, name):
        return ET.fromstring(self.zf.read(name))

    def _read_styles(self):
        try:
            root = self._xml('xl/styles.xml')
        except KeyError:
            return
        sst = root.find(q('m:numFmts'))
        if sst is not None:
            for n in sst:
                self.numfmt[int(n.get('numFmtId'))] = n.get('formatCode')
        f = root.find(q('m:fonts'))
        if f is not None:
            for n in f:
                self.fonts.append({
                    'b': n.find(q('m:b')) is not None,
                    'i': n.find(q('m:i')) is not None,
                    'color': (n.find(q('m:color')).get('rgb') if n.find(q('m:color')) is not None else None),
                    'sz': (n.find(q('m:sz')).get('val') if n.find(q('m:sz')) is not None else None),
                })
        f = root.find(q('m:fills'))
        if f is not None:
            for n in f:
                c = None
                pf = n.find(q('m:patternFill'))
                if pf is not None:
                    fg = pf.find(q('m:fgColor'))
                    if fg is not None:
                        c = fg.get('rgb') or None
                self.fills.append(c)
        f = root.find(q('m:cellXfs'))
        if f is not None:
            for n in f:
                self.xfs.append({
                    'font': int(n.get('fontId') or 0),
                    'fill': int(n.get('fillId') or 0),
                    'num': int(n.get('numFmtId') or 0),
                })

    def _read_sheets(self):
        rels = {}
        try:
            rr = self._xml('xl/_rels/workbook.xml.rels')
            for n in rr:
                rels[n.get('Id')] = n.get('Target')
        except KeyError:
            pass
        wb = self._xml('xl/workbook.xml')
        sheets = []
        for n in wb.find(q('m:sheets')):
            tgt = rels.get(n.get('{%s}id' % NS['r']) or '', '')
            if not tgt:
                continue
            if not tgt.startswith('xl/'):
                tgt = 'xl/' + tgt.lstrip('/')
            sheets.append((n.get('name'), tgt))
        return sheets

    def strings(self):
        if self.shared:
            return self.shared
        try:
            root = self._xml('xl/sharedStrings.xml')
        except KeyError:
            return []
        for si in root:
            txt = ''.join(t.text or '' for t in si.iter(q('m:t')))
            self.shared.append(txt)
        return self.shared

    def sheet_html(self, name, path):
        root = self._xml(path)
        sst = self.strings()
        cols = {}
        cr = root.find(q('m:cols'))
        if cr is not None:
            for c in cr:
                try:
                    lo, hi, w = int(c.get('min')), int(c.get('max')), float(c.get('width'))
                except (TypeError, ValueError):
                    continue
                for i in range(lo, hi + 1):
                    cols[i] = max(64, int(w * 8.2))
        heights = {}
        rows = {}
        merges = {}
        max_c = 0
        mr = root.find(q('m:mergeCells'))
        if mr is not None:
            for m in mr:
                a = m.get('ref', '').split(':')
                if len(a) != 2:
                    continue
                r1, c1 = colnum(a[0])
                r2, c2 = colnum(a[1])
                merges[(r1, c1)] = (r2 - r1 + 1, c2 - c1 + 1)
                for rc in range(r1, r2 + 1):
                    for cc in range(c1, c2 + 1):
                        if (rc, cc) != (r1, c1):
                            merges[(rc, cc)] = None   # 被吞掉的格子
        data = root.find(q('m:sheetData'))
        for row in (data if data is not None else []):
            rn = int(row.get('r') or 0)
            ht = row.get('ht')
            if ht:
                heights[rn] = float(ht)
            for c in row:
                ref = c.get('r') or ''
                r, cc = colnum(ref)
                if not r:
                    continue
                max_c = max(max_c, cc)
                if merges.get((r, cc), 1) is None:
                    continue          # 合并区里被覆盖的格子，不出 td
                t = c.get('t')
                v = c.find(q('m:v'))
                isv = c.find(q('m:is'))
                raw = v.text if v is not None else None
                if raw is None and isv is not None:
                    raw = ''.join(x.text or '' for x in isv.iter(q('m:t')))
                if raw is None:
                    continue
                if t == 's':
                    try:
                        raw = sst[int(raw)]
                    except (ValueError, IndexError):
                        raw = ''
                elif t == 'b':
                    raw = 'TRUE' if raw == '1' else 'FALSE'
                elif t == 'inlineStr':
                    pass
                st = self.xfs[int(c.get('s') or 0)] if self.xfs else {}
                num = st.get('num', 0)
                if t in (None, 'n') and raw not in (None, ''):
                    if num in DATE_FMT or (self.numfmt.get(num, '') or '').lower().count('yy'):
                        raw = fmt_date(raw)
                    else:
                        raw = fmt_num(raw, num, self.numfmt.get(num))
                numish = t in (None, 'n') and re.match(r'^-?[\d.,]+%?$', str(raw)) is not None
                f = self.fonts[st.get('font', 0)] if st.get('font', 0) < len(self.fonts) else {}
                fill = None
                fi = st.get('fill', 0)
                if 0 <= fi < len(self.fills):
                    fill = self.fills[fi]
                rows.setdefault(r, []).append({
                    'c': cc, 'v': str(raw), 'num': numish,
                    'b': f.get('b', False), 'color': f.get('color'),
                    'fill': fill, 'span': merges.get((r, cc), (1, 1)),
                })
        if not rows:
            return '<div class="empty">这张表是空的。</div>'
        max_r = max(rows)
        out = ['<table class="xl">']
        # 列宽：sheet 没声明的列给一个能容下 6 个汉字的默认值，避免全挤在一起
        out.append('<colgroup>')
        for i in range(1, max_c + 1):
            out.append('<col style="width:%dpx">' % cols.get(i, 76))
        out.append('</colgroup>')
        for r in range(1, max_r + 1):
            cells = {x['c']: x for x in rows.get(r, [])}
            if not cells:
                continue
            hs = ''
            if heights.get(r):
                hs = ' style="height:%dpx"' % int(heights[r] * 1.35)
            out.append('<tr%s>' % hs)
            c = 1
            while c <= max_c:
                cell = cells.get(c)
                if cell is None:
                    out.append('<td></td>')
                    c += 1
                    continue
                rs, cs = cell['span']
                attr = ''
                if rs > 1:
                    attr += ' rowspan="%d"' % rs
                if cs > 1:
                    attr += ' colspan="%d"' % cs
                cls = []
                if cell['b']:
                    cls.append('b')
                if cell['num']:
                    cls.append('n')
                if cell['fill'] and re.match(r'FF[0-9A-Fa-f]{6}', cell['fill'] or ''):
                    attr += ' data-fill="%s"' % cell['fill']
                if cls:
                    attr += ' class="%s"' % ' '.join(cls)
                if cell['color'] and re.match(r'FF[0-9A-Fa-f]{6}', cell['color'] or ''):
                    attr += ' style="color:#%s"' % cell['color'][2:]
                out.append('<td%s>%s</td>' % (attr, html.escape(cell['v'], quote=False)))
                c += cs
            out.append('</tr>')
        out.append('</table>')
        return ''.join(out)


CSS = """
html,body{margin:0;background:#fff;color:#1f2329;
  font:14px/1.6 "Noto Sans CJK SC","Source Han Sans SC",system-ui,sans-serif}
.tabs{position:sticky;top:0;z-index:3;display:flex;gap:2px;padding:10px 14px 0;
  background:#fff;border-bottom:1px solid #e9ebef;flex-wrap:wrap}
.tab{border:0;background:transparent;font:inherit;font-size:13px;color:#8a919c;
  padding:7px 12px 9px;border-bottom:2px solid transparent;cursor:pointer}
.tab.on{color:#1f2329;font-weight:600;border-bottom-color:#4e6ef2}
.sheet{padding:0 0 40px}
.sheet.off{display:none}
table.xl{border-collapse:collapse;table-layout:auto;margin:0;font-size:13px;
  width:max-content;min-width:100%}
table.xl td{border:1px solid #e3e7ee;padding:4px 9px;vertical-align:middle;line-height:1.45;
  white-space:nowrap;max-width:360px;overflow:hidden;text-overflow:ellipsis}
table.xl td.n{text-align:right;font-variant-numeric:tabular-nums}
table.xl td.b{font-weight:600}
.empty{padding:28px 18px;color:#8a919c}
"""

JS = """
var t=document.querySelectorAll('.tab'),s=document.querySelectorAll('.sheet');
t.forEach(function(b,i){b.addEventListener('click',function(){
  t.forEach(function(x){x.classList.remove('on')});
  s.forEach(function(x){x.classList.add('off')});
  b.classList.add('on'); s[i].classList.remove('off');
});});
"""


def main():
    if len(sys.argv) < 3:
        print('usage: xlsx2html.py <file.xlsx> <outdir>', file=sys.stderr)
        return 2
    src, outdir = sys.argv[1], sys.argv[2]
    os.makedirs(outdir, exist_ok=True)
    with zipfile.ZipFile(src) as zf:
        b = Book(zf)
        tabs, sheets = [], []
        for name, path in b.sheets:
            try:
                h = b.sheet_html(name, path)
            except Exception as e:            # 单张表出问题不该拖垮整个文件
                h = '<div class="empty">这张表读不出来：%s</div>' % html.escape(str(e))
            tabs.append('<button class="tab%s">%s</button>'
                        % (' on' if not sheets else '', html.escape(name)))
            sheets.append('<div class="sheet%s">%s</div>'
                          % ('' if not sheets else ' off', h))
    doc = ('<!doctype html><meta charset="utf-8"><style>%s</style>'
           '<div class="tabs">%s</div>%s<script>%s</script>')
    with open(os.path.join(outdir, 'index.html'), 'w', encoding='utf-8') as f:
        f.write(doc % (CSS, ''.join(tabs), ''.join(sheets), JS))
    return 0


if __name__ == '__main__':
    sys.exit(main())
