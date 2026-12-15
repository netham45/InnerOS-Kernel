"""Stdlib SVG writer and PNG encoder for the pfview views.

`Svg` collects elements and serialises them with `str()`/`save()`; numbers are rounded to keep files small.
`png_rgba` encodes an 8-bit RGBA image with zlib+struct (heat strips are embedded as data: URIs).
`colormap` maps 0..1 to an inferno-like RGB triple.
"""

import base64
import struct
import zlib
from xml.sax.saxutils import escape as _escape

PALETTE = ('#1f77b4', '#d62728', '#2ca02c', '#ff7f0e', '#9467bd', '#8c564b', '#e377c2', '#17becf', '#7f7f7f',
           '#bcbd22')

_INFERNO = ((0.0, (0, 0, 4)), (0.13, (31, 12, 72)), (0.25, (85, 15, 109)), (0.38, (136, 34, 106)),
            (0.5, (186, 54, 85)), (0.63, (227, 89, 51)), (0.75, (249, 140, 10)), (0.88, (249, 201, 50)),
            (1.0, (252, 255, 164)))


def colormap(x):
    """0..1 -> (r, g, b) on an inferno-like ramp; out-of-range values clamp."""
    if x != x:
        x = 0.0
    x = 0.0 if x < 0 else 1.0 if x > 1 else x
    for (x0, c0), (x1, c1) in zip(_INFERNO, _INFERNO[1:]):
        if x <= x1:
            f = (x - x0) / (x1 - x0)
            return tuple(int(round(a + (b - a) * f)) for a, b in zip(c0, c1))
    return _INFERNO[-1][1]


def num(v):
    """Compact decimal for SVG attributes."""
    if isinstance(v, int):
        return str(v)
    s = f'{v:.2f}'
    if '.' in s:
        s = s.rstrip('0').rstrip('.')
    return '-0' == s and '0' or s


def esc(text):
    return _escape(str(text), {'"': '&quot;'})


def _attrs(kw):
    out = []
    for k, v in kw.items():
        if v is None:
            continue
        k = k.rstrip('_').replace('_', '-')
        out.append(f' {k}="{esc(num(v) if isinstance(v, (int, float)) else v)}"')
    return ''.join(out)


class Svg:
    def __init__(self, width, height=0, background='#ffffff', font='DejaVu Sans, Verdana, sans-serif'):
        self.width = width
        self.height = height
        self.background = background
        self.font = font
        self.body = []
        self.defs = []
        self._patterns = {}

    # -- primitives --------------------------------------------------------------------------------------------
    def add(self, markup):
        self.body.append(markup)

    def insert_first(self, markup):
        self.body.insert(0, markup)

    def rect(self, x, y, w, h, fill=None, **kw):
        if w < 0:
            x, w = x + w, -w
        self.body.append(f'<rect x="{num(x)}" y="{num(y)}" width="{num(w)}" height="{num(h)}"'
                         f'{_attrs(dict(fill=fill, **kw))}/>')

    def line(self, x1, y1, x2, y2, stroke='#000', **kw):
        self.body.append(f'<line x1="{num(x1)}" y1="{num(y1)}" x2="{num(x2)}" y2="{num(y2)}"'
                         f'{_attrs(dict(stroke=stroke, **kw))}/>')

    def polyline(self, points, stroke='#000', fill='none', **kw):
        if len(points) < 2:
            return
        pts = ' '.join(f'{num(x)},{num(y)}' for x, y in points)
        self.body.append(f'<polyline points="{pts}"{_attrs(dict(stroke=stroke, fill=fill, **kw))}/>')

    def polygon(self, points, fill='#000', **kw):
        pts = ' '.join(f'{num(x)},{num(y)}' for x, y in points)
        self.body.append(f'<polygon points="{pts}"{_attrs(dict(fill=fill, **kw))}/>')

    def circle(self, cx, cy, r, fill='#000', **kw):
        self.body.append(f'<circle cx="{num(cx)}" cy="{num(cy)}" r="{num(r)}"{_attrs(dict(fill=fill, **kw))}/>')

    def text(self, x, y, s, size=11, fill='#222', anchor='start', weight=None, rotate=None, **kw):
        tr = f' transform="rotate({num(rotate)} {num(x)} {num(y)})"' if rotate else ''
        self.body.append(f'<text x="{num(x)}" y="{num(y)}" font-size="{num(size)}"'
                         f'{_attrs(dict(fill=fill, text_anchor=anchor, font_weight=weight, **kw))}{tr}>'
                         f'{esc(s)}</text>')

    def title(self, markup_text):
        """Tooltip for the previous element is not supported; this adds a document title."""
        self.defs.append(f'<title>{esc(markup_text)}</title>')

    def group(self, **kw):
        self.body.append(f'<g{_attrs(kw)}>')

    def end_group(self):
        self.body.append('</g>')

    def clip(self, cid, x, y, w, h):
        self.defs.append(f'<clipPath id="{cid}"><rect x="{num(x)}" y="{num(y)}" width="{num(w)}" '
                         f'height="{num(h)}"/></clipPath>')

    def hatch(self, color='#888', bg='#ffffff', spacing=5, opacity=0.9):
        """Define (once) and return the url() of a diagonal hatch pattern: the 'no data' fill."""
        key = (color, bg, spacing, opacity)
        pid = self._patterns.get(key)
        if pid is None:
            pid = f'hatch{len(self._patterns)}'
            self._patterns[key] = pid
            s = num(spacing)
            self.defs.append(
                f'<pattern id="{pid}" width="{s}" height="{s}" patternUnits="userSpaceOnUse" '
                f'patternTransform="rotate(45)"><rect width="{s}" height="{s}" fill="{bg}"/>'
                f'<line x1="0" y1="0" x2="0" y2="{s}" stroke="{color}" stroke-width="1.4" '
                f'stroke-opacity="{num(opacity)}"/></pattern>')
        return f'url(#{pid})'

    def image_png(self, x, y, w, h, png_bytes, smooth=False):
        data = base64.b64encode(png_bytes).decode('ascii')
        render = 'auto' if smooth else 'pixelated'
        self.body.append(f'<image x="{num(x)}" y="{num(y)}" width="{num(w)}" height="{num(h)}" '
                         f'preserveAspectRatio="none" style="image-rendering:{render}" '
                         f'href="data:image/png;base64,{data}"/>')

    # -- output ------------------------------------------------------------------------------------------------
    def __str__(self):
        h = self.height
        return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{num(self.width)}" height="{num(h)}" '
                f'viewBox="0 0 {num(self.width)} {num(h)}" font-family="{esc(self.font)}">'
                f'<defs>{"".join(self.defs)}</defs>'
                f'<rect width="{num(self.width)}" height="{num(h)}" fill="{self.background}"/>'
                f'{"".join(self.body)}</svg>\n')

    def save(self, path):
        data = str(self)
        with open(path, 'w', encoding='utf-8') as f:
            f.write(data)
        return len(data.encode('utf-8'))


def _chunk(tag, data):
    body = tag + data
    return struct.pack('>I', len(data)) + body + struct.pack('>I', zlib.crc32(body) & 0xffffffff)


def png_rgba(width, height, pixels, level=6):
    """PNG bytes for `pixels`: bytes/bytearray of width*height*4 RGBA samples, row-major."""
    if len(pixels) != width * height * 4:
        raise ValueError(f'pixel buffer is {len(pixels)} bytes, expected {width * height * 4}')
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        raw += pixels[y * stride:(y + 1) * stride]
    return (b'\x89PNG\r\n\x1a\n'
            + _chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
            + _chunk(b'IDAT', zlib.compress(bytes(raw), level))
            + _chunk(b'IEND', b''))


def png_decode_rgba(data):
    """Inverse of png_rgba for tests: (width, height, pixels)."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG')
    pos, idat, w = 8, b'', None
    while pos < len(data):
        n, = struct.unpack('>I', data[pos:pos + 4])
        tag = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + n]
        crc, = struct.unpack('>I', data[pos + 8 + n:pos + 12 + n])
        if crc != zlib.crc32(tag + body) & 0xffffffff:
            raise ValueError(f'bad crc in {tag!r}')
        if tag == b'IHDR':
            w, h, depth, ctype = struct.unpack('>IIBB', body[:10])
            if (depth, ctype) != (8, 6):
                raise ValueError('only 8-bit RGBA supported')
        elif tag == b'IDAT':
            idat += body
        pos += 12 + n
    raw = zlib.decompress(idat)
    stride = w * 4
    out = bytearray()
    for y in range(h):
        row = raw[y * (stride + 1):(y + 1) * (stride + 1)]
        if row[0] != 0:
            raise ValueError('only filter 0 supported')
        out += row[1:]
    return w, h, bytes(out)


def nice_step(span, target=10):
    """Round tick step giving roughly `target` ticks over `span`."""
    if span <= 0:
        return 1.0
    raw = span / target
    mag = 10 ** (len(str(int(raw))) - 1) if raw >= 1 else 10 ** -(len(str(int(1 / raw))))
    for m in (1, 2, 5, 10):
        if m * mag >= raw:
            return float(m * mag)
    return float(10 * mag)
