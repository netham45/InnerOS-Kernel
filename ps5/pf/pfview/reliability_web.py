"""The /reliability page: timeline, per-release table, rate chart, plus the background refresh.

Routes (handled by route(); web.py only forwards them):
  /reliability                   the page (?axis=time|boot picks the timeline's x axis)
  /reliability/timeline.svg      the timeline alone      /reliability/rates.svg   the rate chart alone
  /reliability.json              the model
  /reliability?refresh=1         wake the refresher now
The model is rebuilt by a daemon thread every `interval` seconds from the collector runs; a rebuild reads
only the status files, the small manager log and the head/tail of new stream segments (reliability.py).
"""

import bisect
import html
import json
import os
import threading
import time

from . import reliability as rel

OK, BAD, OTHER, OPEN, GREY = '#3a9d5d', '#c62828', '#e0a030', '#2f6fdb', '#8d949b'
LOW_EXPOSURE_H = 1.0


def esc(s):
    return html.escape(str(s), quote=True)


def hhmm(utc):
    return time.strftime('%m-%d %H:%M', time.gmtime(utc)) if utc else '-'


def seg_color(s):
    if s['death']:
        return BAD
    return {'clean': OK, 'open': OPEN, 'truncated': GREY}.get(s['end_kind'], OTHER)


# ------------------------------------------------------------------ x axis

class XMap:
    """Maps collector utc (and run) to an x pixel: linear time, or one equal-width cell per manager start."""

    def __init__(self, model, mode, left, width):
        self.mode, self.left, self.width = mode, left, width
        self.t0, self.t1 = model['first_utc'], max(model['last_utc'], model['first_utc'] + 1)
        self.boots = model['boots']
        self.run_last = {r['name']: r['last_utc'] for r in model['runs']}
        self.by_run = {}
        for b in self.boots:
            self.by_run.setdefault(b['run'], []).append(b)
        self.starts = {k: [b['utc'] for b in v] for k, v in self.by_run.items()}

    def boot_end(self, b):
        peers = self.by_run[b['run']]
        k = peers.index(b)
        return peers[k + 1]['utc'] if k + 1 < len(peers) else (self.run_last.get(b['run']) or b['utc'] + 1)

    def x(self, t, run):
        if self.mode == 'time':
            return self.left + (t - self.t0) / (self.t1 - self.t0) * self.width
        peers = self.by_run.get(run)
        if not peers:
            return self.left
        k = max(0, bisect.bisect_right(self.starts[run], t) - 1)
        b = peers[k]
        span = max(self.boot_end(b) - b['utc'], 1e-6)
        frac = min(1.0, max(0.0, (t - b['utc']) / span))
        return self.left + (b['i'] + frac) / max(len(self.boots), 1) * self.width


def _ticks(xm, y0, y1):
    out = []
    if xm.mode == 'time':
        span = xm.t1 - xm.t0
        step = next((h for h in (1, 3, 6, 12, 24, 48) if span / 3600.0 / h <= 18), 96) * 3600
        t = (int(xm.t0) // step + 1) * step
        while t < xm.t1:
            label = time.strftime('%m-%d %H:%M', time.gmtime(t))
            midnight = time.gmtime(t).tm_hour == 0 and time.gmtime(t).tm_min == 0
            x = xm.left + (t - xm.t0) / (xm.t1 - xm.t0) * xm.width
            out.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="%s" stroke-width="1"/>'
                       '<text x="%.1f" y="%d" font-size="10" text-anchor="middle" fill="#555">%s</text>'
                       % (x, x, y0, y1, '#bbb' if midnight else '#e3e5e8', x, y1 + 12, label))
            t += step
    else:
        n = len(xm.boots)
        step = max(1, -(-n // 24))
        for b in xm.boots[::step]:
            x = xm.left + b['i'] / max(n, 1) * xm.width
            out.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="#e3e5e8"/>'
                       '<text x="%.1f" y="%d" font-size="9" text-anchor="end" fill="#555" '
                       'transform="rotate(-40 %.1f %d)">%s</text>'
                       % (x, x, y0, y1, x + 3, y1 + 12, x + 3, y1 + 12, hhmm(b['utc'])))
        seen = None
        for b in xm.boots:
            if seen is not None and b['run'] != seen:
                x = xm.left + b['i'] / max(n, 1) * xm.width
                out.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="#555" stroke-dasharray="4 3"/>'
                           '<text x="%.1f" y="%d" font-size="9" fill="#555">%s</text>'
                           % (x, x, y0, y1, x + 3, y1 - 2, esc(b['run'][:26])))
            seen = b['run']
    return ''.join(out)


# ------------------------------------------------------------------ timeline

def timeline_svg(model, mode='time', width=1500):
    left, right = 60, 20
    w = width - left - right
    top, strip = 4, 18
    y_boot, y_sess, y_ev = 30, 56, 92
    y_end = 112
    height = y_end + 48
    xm = XMap(model, mode, left, w)
    tag_color = {t['tag']: t['color'] for t in model['tags']}
    o = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" width="100%%" '
         'font-family="system-ui,sans-serif">' % (width, height),
         '<rect width="%d" height="%d" fill="#fff"/>' % (width, height)]
    # unobserved gaps (time axis only)
    if mode == 'time':
        cover = sorted((r['first_utc'], r['last_utc']) for r in model['runs'] if r['first_utc'] and r['last_utc'])
        pos = xm.t0
        for a, b in cover:
            if a > pos + 60:
                o.append('<rect x="%.1f" y="%d" width="%.1f" height="%d" fill="#eceef0"><title>no collector '
                         'running %s .. %s</title></rect>' % (xm.x(pos, ''), top, xm.x(a, '') - xm.x(pos, ''),
                                                              y_end - top, hhmm(pos), hhmm(a)))
            pos = max(pos, b)
    # tag bands: consecutive manager starts of one release in one run
    bands = []
    for b in model['boots']:
        end = xm.boot_end(b)
        if bands and bands[-1]['tag'] == b['tag'] and bands[-1]['run'] == b['run']:
            bands[-1]['end'] = end
        else:
            bands.append({'tag': b['tag'], 'run': b['run'], 'start': b['utc'], 'end': end, 'first': b})
    for bd in bands:
        x0, x1 = xm.x(bd['start'], bd['run']), xm.x(bd['end'], bd['run'])
        col = tag_color.get(bd['tag'], GREY)
        wd = max(x1 - x0, 1.0)
        o.append('<rect x="%.1f" y="%d" width="%.1f" height="%d" fill="%s" fill-opacity="0.16"/>'
                 '<rect x="%.1f" y="%d" width="%.1f" height="%d" fill="%s"><title>%s  %s .. %s</title></rect>'
                 % (x0, top + strip, wd, y_end - top - strip, col, x0, top, wd, strip, col, esc(bd['tag']),
                    hhmm(bd['start']), hhmm(bd['end'])))
        if wd >= 34:
            o.append('<text x="%.1f" y="%d" font-size="10" fill="#fff" clip-path="inset(0)">%s</text>'
                     % (x0 + 3, top + 13, esc(rel.tag_label(bd['tag']) if wd < 90 else bd['tag'])))
    o += [_ticks(xm, top + strip, y_end)]
    for label, y in (('manager', y_boot + 8), ('sessions', y_sess + 12), ('events', y_ev + 4)):
        o.append('<text x="%d" y="%d" font-size="10" text-anchor="end" fill="#555">%s</text>' % (left - 4, y, label))
    resets = [b for b in model['boots'] if b['reset']]
    for b in resets:
        x = xm.x(b['utc'], b['run'])
        o.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="#000" stroke-width="1" '
                 'stroke-dasharray="3 3" opacity="0.55"/>' % (x, x, top + strip, y_end))
    for b in model['boots']:
        x = xm.x(b['utc'], b['run'])
        o.append('<line x1="%.1f" x2="%.1f" y1="%d" y2="%d" stroke="%s" stroke-width="%s"><title>manager start #%d %s '
                 '%s%s%s</title></line>'
                 % (x, x, y_boot, y_boot + 16, '#222' if b['reboot'] else '#9aa0a6', '1.6' if b['reboot'] else '1',
                    b['i'], hhmm(b['utc']), esc(b['tag']), ' console reboot' if b['reboot'] else ' app restart',
                    ' FACTORY RESET' if b['reset'] else ''))
    for s in model['segments']:
        x0 = xm.x(s['start_utc'], s['run'])
        x1 = xm.x(s['end_utc'], s['run'])
        o.append('<rect x="%.1f" y="%d" width="%.1f" height="22" fill="%s"><title>session #%d %s .. %s  ran %.0f s  '
                 '%s  %s%s</title></rect>'
                 % (x0, y_sess, max(x1 - x0, 1.5), seg_color(s), s['i'], hhmm(s['start_utc']), hhmm(s['end_utc']),
                    s['runtime_s'], esc(s['end_kind']), esc(rel.tag_label(s['tag'])),
                    ' DEATH: ' + esc('; '.join(s['evidence'])) if s['death'] else ''))
    for s in model['segments']:
        if s['death']:
            x = xm.x(s['end_utc'], s['run'])
            o.append('<path d="M%.1f %d l8 8 m-8 0 l8 -8" stroke="%s" stroke-width="2" fill="none">'
                     '<title>death %s  %s  after %.0f s</title></path>'
                     % (x - 4, y_ev, BAD, hhmm(s['end_utc']), esc(rel.tag_label(s['tag'])), s['runtime_s']))
    for b in resets:
        x = xm.x(b['utc'], b['run'])
        o.append('<path d="M%.1f %d l7 7 l-7 7 l-7 -7 z" fill="#000"><title>FACTORY RESET at the manager start %s '
                 '(%s), counted under %s</title></path>'
                 % (x, y_ev - 3, hhmm(b['utc']), esc(rel.tag_label(b['tag'])), esc(rel.tag_label(b['attributed_tag']))))
    o.append('</svg>')
    return ''.join(o)


def timeline_legend():
    items = [(OK, 'session ended cleanly (EXIT 0)'), (BAD, 'session = console death'),
             (OTHER, 'ended without marker, console kept running'), (OPEN, 'still open'),
             (GREY, 'collector stopped')]
    out = ''.join('<span style="margin-right:1.2em"><span style="display:inline-block;width:12px;height:12px;'
                  'background:%s;vertical-align:-2px"></span> %s</span>' % (c, esc(t)) for c, t in items)
    return out + ('<span style="margin-right:1.2em"><b style="color:%s">&times;</b> death</span>'
                  '<span style="margin-right:1.2em">&#9670; factory reset (dashed line)</span>'
                  '<span>manager ticks: dark = console reboot, grey = app restart; coloured bands = launcher tag</span>'
                  % BAD)


# ------------------------------------------------------------------ rate chart

def rates_svg(model, width=None):
    tags = [t for t in model['tags'] if t['hours'] > 0 or t['deaths'] or t['resets']]
    n = max(len(tags), 1)
    left, right, bar = 70, 20, 34
    width = width or max(900, left + right + n * bar)
    panel_h, gap, bottom = 150, 34, 70
    height = 2 * panel_h + gap + bottom + 20
    o = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" width="%d" height="%d" '
         'font-family="system-ui,sans-serif"><rect width="%d" height="%d" fill="#fff"/>'
         % (width, height, width, height, width, height)]
    cell = (width - left - right) / n
    for pi, (key, title) in enumerate((('death_rate', 'console deaths per 100 h runtime'),
                                       ('reset_rate', 'factory resets per 100 h runtime'))):
        y0 = 20 + pi * (panel_h + gap)
        solid = [t for t in tags if t['hours'] >= LOW_EXPOSURE_H]
        peak = max([t[key]['rate'] or 0 for t in solid] or [0])
        wide = [t[key]['hi'] for t in tags if t['hours'] >= 5 * LOW_EXPOSURE_H and t[key]['hi'] is not None]
        ymax = max(max([peak * 1.15, min(max(wide or [0]) * 1.05, peak * 3)]), 1.0)
        o.append('<text x="%d" y="%d" font-size="12" font-weight="600" fill="#222">%s '
                 '<tspan font-weight="400" fill="#666">(bars: rate; whiskers: %d%% Poisson interval; pale = under '
                 '%.0f h runtime)</tspan></text>' % (left, y0 - 6, esc(title), round(100 * model['conf']), LOW_EXPOSURE_H))
        for k in range(5):
            v = ymax * k / 4
            y = y0 + panel_h - v / ymax * panel_h
            o.append('<line x1="%d" x2="%d" y1="%.1f" y2="%.1f" stroke="#e3e5e8"/><text x="%d" y="%.1f" '
                     'font-size="10" text-anchor="end" fill="#555">%.3g</text>' % (left, width - right, y, y, left - 4, y + 3, v))
        for i, t in enumerate(tags):
            r = t[key]
            cx = left + (i + 0.5) * cell
            low = t['hours'] < LOW_EXPOSURE_H
            if r['rate'] is not None:
                h = min(r['rate'], ymax) / ymax * panel_h
                o.append('<rect x="%.1f" y="%.1f" width="%.1f" height="%.1f" fill="%s" fill-opacity="%s">'
                         '<title>%s: %d in %.2f h = %.1f per 100 h (%.1f .. %.1f)</title></rect>'
                         % (cx - cell * 0.3, y0 + panel_h - h, cell * 0.6, max(h, 0.5), t['color'],
                            '0.35' if low else '0.95', esc(t['label']), r['n'], r['hours'], r['rate'], r['lo'], r['hi']))
                if not low or r['hi'] <= ymax:
                    top = min(r['hi'], ymax)
                    yl = y0 + panel_h - r['lo'] / ymax * panel_h
                    yh = y0 + panel_h - top / ymax * panel_h
                    o.append('<path d="M%.1f %.1f V%.1f M%.1f %.1f h6 M%.1f %.1f h6" stroke="#222" stroke-width="1.2" '
                             'fill="none" opacity="%s"/>' % (cx, yl, yh, cx - 3, yl, cx - 3, yh, '0.4' if low else '1'))
                    if r['hi'] > ymax:
                        o.append('<path d="M%.1f %.1f l-3 5 h6 z" fill="#222"/>' % (cx, yh - 1))
            if pi == 1:
                o.append('<text x="%.1f" y="%d" font-size="10" text-anchor="end" fill="%s" '
                         'transform="rotate(-50 %.1f %d)">%s</text>'
                         % (cx + 4, y0 + panel_h + 12, '#999' if low else '#222', cx + 4, y0 + panel_h + 12,
                            esc(t['label'])))
    o.append('</svg>')
    return ''.join(o)


# ------------------------------------------------------------------ page

def _rate_cell(r):
    if r['rate'] is None:
        return '<td class="num muted">-</td>'
    return '<td class="num">%.1f <span class="muted">[%.1f&ndash;%.1f]</span></td>' % (r['rate'], r['lo'], r['hi'])


def _swatch(color):
    return '<span style="display:inline-block;width:10px;height:10px;background:%s;margin-right:5px"></span>' % color


def tag_table(model):
    rows = []
    for t in model['tags']:
        low = t['hours'] < LOW_EXPOSURE_H
        rows.append(
            '<tr%s><td title="%s">%s%s</td><td>%s</td><td>%s</td><td>%s</td><td class="num">%d (%d)</td>'
            '<td class="num">%d</td><td class="num">%.2f</td><td class="num">%d <span class="muted">(%d paired)</span></td>'
            '%s<td class="num">%d</td>%s<td class="num">%s</td></tr>'
            % (' class="muted"' if low else '', esc(t['tag']), _swatch(t['color']), esc(t['label']),
               esc(rel.tag_label(t['kernel'])), esc(rel.tag_label(t['frontend'])), hhmm(t['first_utc']),
               t['boots'], t['reboots'], t['sessions'], t['hours'], t['deaths'], t['deaths_paired'],
               _rate_cell(t['death_rate']), t['resets'], _rate_cell(t['reset_rate']),
               '%.1f' % (t['hours'] / t['resets']) if t['resets'] else '-'))
    o = model['overall']
    rows.append('<tr><th>all</th><th></th><th></th><th></th><th class="num">%d (%d)</th><th class="num">%d</th>'
                '<th class="num">%.2f</th><th class="num">%d (%d paired)</th>%s<th class="num">%d</th>%s'
                '<th class="num">%s</th></tr>'
                % (o['boots'], o['reboots'], o['sessions'], o['hours'], o['deaths'], o['deaths_paired'],
                   _rate_cell(o['death_rate']).replace('td', 'th'), o['resets'],
                   _rate_cell(o['reset_rate']).replace('td', 'th'),
                   '%.1f' % (o['hours'] / o['resets']) if o['resets'] else '-'))
    return ('<table><tr><th>release (launcher tag)</th><th>kernel</th><th>frontend</th><th>first start (UTC)</th>'
            '<th>manager starts (reboots)</th><th>sessions</th><th>runtime h</th><th>deaths</th>'
            '<th>deaths / 100 h [%d%% CI]</th><th>resets</th><th>resets / 100 h [%d%% CI]</th>'
            '<th>runtime h per reset</th></tr>%s</table>' % (round(100 * model['conf']), round(100 * model['conf']),
                                                              ''.join(rows)))


def reset_table(model):
    if not model['resets']:
        return '<p>No factory resets seen.</p>'
    rows = []
    for r in model['resets']:
        rows.append('<tr><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td class="num">%s</td>'
                    '<td class="num">%s</td><td class="num">%s</td><td class="num">%s</td></tr>'
                    % (hhmm(r['utc']), esc(r['run'][:34]), esc(rel.tag_label(r['tag'])),
                       esc(rel.tag_label(r['attributed_tag'])),
                       '<span class="bad">death</span>' if r['after_death'] else 'no death seen',
                       esc(r['prev_end_kind'] or '-'),
                       '%.0f s' % r['death_to_boot_s'] if r['death_to_boot_s'] is not None else '-',
                       '%.1f' % r['since_prev_reset_h'] if r['since_prev_reset_h'] is not None else '-',
                       '%.2f' % r['runtime_since_prev_reset_h'] if r['runtime_since_prev_reset_h'] is not None else '-',
                       r['deaths_since_prev_reset'] if r['deaths_since_prev_reset'] is not None else '-'))
    sl = model['since_last_reset']
    tail = ''
    if sl:
        tail = ('<p>Since the last reset (%s UTC): %.1f h wall clock, %.2f h runtime, %d deaths.'
                % (hhmm(sl['utc']), sl['wall_h'], sl['runtime_h'], sl['deaths']))
        if model['reset_gap_runtime_mean_h'] is not None:
            tail += ' Mean runtime between resets: %.1f h.' % model['reset_gap_runtime_mean_h']
        tail += '</p>'
    return ('<table><tr><th>reset boot (UTC)</th><th>run</th><th>booted into</th><th>counted under</th>'
            '<th>preceded by</th><th>that session ended</th><th>death &rarr; boot</th><th>wall h since previous reset</th>'
            '<th>runtime h since previous</th><th>deaths since previous</th></tr>%s</table>%s' % (''.join(rows), tail))


def death_table(model):
    rows = []
    for d in reversed(model['deaths']):
        rows.append('<tr><td>%s</td><td>%s</td><td>%s</td><td class="num">%.0f</td><td>%s</td><td>%s</td><td>%s</td></tr>'
                    % (hhmm(d['utc']), esc(d['run'][:34]), esc(rel.tag_label(d['tag'])), d['runtime_s'],
                       esc(d['end_kind']), 'yes' if d['paired'] else 'no', esc('; '.join(d['evidence'])[:140])))
    return ('<table><tr><th>death (UTC)</th><th>run</th><th>release</th><th>final session ran (s)</th>'
            '<th>stream ended</th><th>manager disconnect paired</th><th>evidence</th></tr>%s</table>' % ''.join(rows))


def run_table(model):
    rows = ''.join('<tr><td>%s</td><td>%s</td><td>%s</td><td class="num">%d</td><td class="num">%d</td>'
                   '<td class="num">%s</td></tr>'
                   % (esc(r['name']), hhmm(r['first_utc']), hhmm(r['last_utc']), r['boots'], r['sessions'],
                      format(r['main_bytes'], ',')) for r in model['runs'])
    errs = ''.join('<li>%s: %s</li>' % (esc(e['run']), esc(e['error'])) for e in model['errors'])
    return ('<table><tr><th>collector run</th><th>first (UTC)</th><th>last</th><th>manager starts</th>'
            '<th>sessions</th><th>compositor log bytes</th></tr>%s</table>%s'
            % (rows, '<p class="muted">skipped:</p><ul>%s</ul>' % errs if errs else ''))


NOTES = """<h2>Definitions</h2><ul>
<li><b>Session</b>: one TCP connection of the compositor stream (collector status connected..disconnected); runtime is the
compositor's own <code>[N ms]</code> prefix span inside it. <b>Manager start</b>: <code>main entered</code> in the manager
stream; it is a <b>console reboot</b> unless its uptime clock continues the previous start's (then it is an app restart).</li>
<li><b>Death</b>: the last stream of a console boot ended without a clean marker (last line <code>EXIT 0</code>) and a console
reboot followed (for the newest boot: the manager stream disconnected with it). pfview's own session end class is not used.
Compositor kills that a later session of the same boot outlives are not deaths. <i>paired</i> = the manager stream disconnected
within 10 s as well, the console went away.</li>
<li><b>Factory reset</b>: a manager start that logged <code>Writing default settings</code> or <code>First run:</code>. It is
counted under the release of the session that ran before it (the cause), not the release it booted into.</li>
<li>Rates are events per 100 h of compositor runtime, with exact two-sided Poisson intervals. Time with no compositor
session running (manager only) is not exposure, and a death in such time is not observable.</li></ul>"""


def render_page(model, status, axis='time'):
    from . import web                                # late: web imports this module
    other = 'boot' if axis == 'time' else 'time'
    o = model['overall']
    head = ('<p>%d sessions over %.1f h of runtime, %d manager starts (%d console reboots): <b>%d deaths</b> '
            '(%d paired) and <b>%d factory resets</b>. Observed %s &ndash; %s UTC. Updated %s UTC%s. '
            '<a href="/reliability.json">json</a> &middot; <a href="/reliability?refresh=1&amp;axis=%s">refresh now</a></p>'
            % (o['sessions'], o['hours'], o['boots'], o['reboots'], o['deaths'], o['deaths_paired'], o['resets'],
               hhmm(model['first_utc']), hhmm(model['last_utc']), time.strftime('%H:%M:%S', time.gmtime(status['updated'])),
               ' (refreshing: %s)' % esc(status['progress']) if status['busy'] else '', axis))
    body = ('<h1>Reliability: console deaths and factory resets</h1>%s'
            '<h2>Timeline <span class="muted" style="font-size:12px">x axis: %s &middot; '
            '<a href="/reliability?axis=%s">switch to %s</a></span></h2>%s<p class="muted">%s</p>'
            '<h2>Per release</h2>%s<h2>Rates</h2><div style="overflow-x:auto">%s</div>'
            '<h2>Factory resets</h2>%s<h2>Deaths</h2><details><summary>%d deaths</summary>%s</details>'
            '<h2>Collector runs</h2>%s%s'
            % (head, 'wall-clock time' if axis == 'time' else 'one cell per manager start', other,
               'one cell per manager start' if axis == 'time' else 'wall-clock time',
               timeline_svg(model, axis), timeline_legend(), tag_table(model), rates_svg(model),
               reset_table(model), len(model['deaths']), death_table(model), run_table(model), NOTES))
    return web.page('reliability', body, '<meta http-equiv="refresh" content="60">')


# ------------------------------------------------------------------ refresh service

class Service:
    """Owns the model; a daemon thread rebuilds it every `interval` seconds (and on demand)."""

    def __init__(self, root, runs_root=None, interval=30):
        self.root = root
        self.runs_root = runs_root or os.environ.get('PFVIEW_RUNS') or rel.DEFAULT_RUNS
        self.cache = os.path.join(root, 'cache')
        self.interval = interval
        self.model = None
        self.error = None
        self.updated = None
        self.busy = False
        self.progress = ''
        self._wake = threading.Event()
        self._thread = None
        self._start_lock = threading.Lock()

    def ensure_started(self):
        with self._start_lock:
            if self._thread is None:
                self._thread = threading.Thread(target=self._loop, name='reliability', daemon=True)
                self._thread.start()

    def _loop(self):
        while True:
            self.refresh()
            self._wake.wait(self.interval)
            self._wake.clear()

    def kick(self):
        self._wake.set()

    def refresh(self):
        self.busy = True
        try:
            model = rel.compute(self.runs_root, self.cache, progress=self._set_progress)
            self.model, self.error, self.updated = model, None, time.time()
        except Exception as e:                       # keep serving the last good model
            self.error = repr(e)
        finally:
            self.busy = False
            self.progress = ''

    def _set_progress(self, text):
        self.progress = text

    def snapshot(self):
        return self.model, {'busy': self.busy, 'progress': self.progress, 'error': self.error,
                            'updated': self.updated or time.time()}


def _building(status):
    from . import web
    msg = ('<p class="bad">%s</p>' % esc(status['error'])) if status['error'] else \
        '<p>Building the model from the collector runs%s&hellip; this page reloads itself.</p>' % (
            ' (%s)' % esc(status['progress']) if status['progress'] else '')
    return web.page('reliability', '<h1>Reliability</h1>%s' % msg, '<meta http-equiv="refresh" content="5">')


def route(service, head, rest, query):
    """-> (status, content type, body) for /reliability... ; web.py forwards these paths unchanged."""
    service.ensure_started()
    if query.get('refresh') == ['1']:
        service.kick()
    model, status = service.snapshot()
    axis = 'boot' if query.get('axis') == ['boot'] else 'time'
    if head == 'reliability.json' and not rest:
        if model is None:
            return 503, 'application/json', json.dumps({'error': status['error'] or 'building'})
        return 200, 'application/json', json.dumps(model, indent=1, sort_keys=True) + '\n'
    if head != 'reliability' or len(rest) > 1:
        return 404, 'text/plain; charset=utf-8', 'not found\n'
    if model is None:
        return 200, 'text/html; charset=utf-8', _building(status)
    if not rest:
        return 200, 'text/html; charset=utf-8', render_page(model, status, axis)
    if rest == ['timeline.svg']:
        return 200, 'image/svg+xml', timeline_svg(model, axis)
    if rest == ['rates.svg']:
        return 200, 'image/svg+xml', rates_svg(model)
    return 404, 'text/plain; charset=utf-8', 'not found\n'
