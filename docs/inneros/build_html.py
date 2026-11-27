#!/usr/bin/env python3
"""Build the InnerOS docs into ONE self-contained HTML file.

    python3 docs/inneros/build_html.py                    # writes docs/inneros/inneros.html
    python3 docs/inneros/build_html.py -o /tmp/inneros.html
    python3 docs/inneros/build_html.py --mermaid-js path/to/mermaid.min.js   # offline, no network
    python3 docs/inneros/build_html.py --cdn              # reference the CDN instead of embedding

Features: no third-party Python modules; Mermaid blocks are rendered in the browser by an
embedded Mermaid build (downloaded once and cached in ~/.cache/inneros-docs unless
--mermaid-js or --cdn is given); a sidebar table of contents built from every document's
headings with scroll-spy and a filter box; links between the .md files become in-page
anchors; the SVG memory map is inlined.
"""
import argparse
import html
import os
import re
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
MERMAID_URL = "https://cdn.jsdelivr.net/npm/mermaid@11/dist/mermaid.min.js"
CACHE = os.path.expanduser("~/.cache/inneros-docs/mermaid-11.min.js")


# ---------------------------------------------------------------- helpers
def slug(text):
    """GitHub-style heading slug of already-plain text."""
    s = text.strip().lower()
    s = re.sub(r"[^\w\- ]", "", s, flags=re.UNICODE)
    return s.replace(" ", "-")


def plain(md):
    """Strip inline markdown to the visible text (for slugs and TOC entries)."""
    md = re.sub(r"!?\[([^\]]*)\]\([^)]*\)", r"\1", md)
    md = re.sub(r"[`*]", "", md)
    return md.strip()


class Doc:
    def __init__(self, fname):
        self.fname = fname
        self.id = os.path.splitext(fname)[0]
        with open(os.path.join(HERE, fname), encoding="utf-8") as f:
            self.lines = f.read().split("\n")
        self.headings = []  # (level, text, anchor)
        self.used = {}


def anchor_for(doc, text):
    base = slug(plain(text))
    n = doc.used.get(base, 0)
    doc.used[base] = n + 1
    return "%s--%s" % (doc.id, base if n == 0 else "%s-%d" % (base, n))


# ---------------------------------------------------------------- inline
def inline(text, doc):
    codes = []

    def keep_code(m):
        codes.append("<code>%s</code>" % html.escape(m.group(2)))
        return "\x00%d\x00" % (len(codes) - 1)

    text = re.sub(r"(`+)(.+?)\1", keep_code, text)
    text = html.escape(text, quote=False)

    def image(m):
        alt, src = m.group(1), m.group(2)
        path = os.path.join(HERE, src)
        if src.endswith(".svg") and os.path.exists(path):
            with open(path, encoding="utf-8") as f:
                svg = re.sub(r"^<\?xml[^>]*>\s*", "", f.read())
            return '<figure class="svgfig">%s<figcaption>%s</figcaption></figure>' % (svg, alt)
        if os.path.exists(path):
            import base64
            ext = os.path.splitext(src)[1].lstrip(".").lower() or "png"
            data = base64.b64encode(open(path, "rb").read()).decode()
            return '<img alt="%s" src="data:image/%s;base64,%s">' % (alt, ext, data)
        return '<img alt="%s" src="%s">' % (alt, src)

    text = re.sub(r"!\[([^\]]*)\]\(([^)\s]+)\)", image, text)

    def link(m):
        label, href = m.group(1), m.group(2)
        mm = re.match(r"^([\w.\-]+)\.md(?:#(.*))?$", href)
        if mm:
            href = "#%s--%s" % (mm.group(1), mm.group(2)) if mm.group(2) else "#%s" % mm.group(1)
        elif href.startswith("#"):
            href = "#%s--%s" % (doc.id, href[1:])
        return '<a href="%s">%s</a>' % (href, label)

    text = re.sub(r"\[([^\]]+)\]\(([^)\s]+)\)", link, text)
    text = re.sub(r"\*\*(.+?)\*\*", r"<strong>\1</strong>", text)
    text = re.sub(r"(?<![*\w])\*(?!\s)(.+?)(?<!\s)\*(?![*\w])", r"<em>\1</em>", text)
    return re.sub(r"\x00(\d+)\x00", lambda m: codes[int(m.group(1))], text)


def split_row(line):
    cells, cur, tick = [], "", False
    s = line.strip()
    if s.startswith("|"):
        s = s[1:]
    if s.endswith("|"):
        s = s[:-1]
    for ch in s:
        if ch == "`":
            tick = not tick
        if ch == "|" and not tick:
            cells.append(cur.strip())
            cur = ""
        else:
            cur += ch
    cells.append(cur.strip())
    return cells


# ---------------------------------------------------------------- blocks
def render(doc):
    L = doc.lines
    out, i, n = [], 0, len(L)
    list_re = re.compile(r"^(\s*)([-*]|\d+\.)\s+(.*)$")
    while i < n:
        line = L[i]
        if not line.strip():
            i += 1
            continue
        m = re.match(r"^```(\w*)\s*$", line)
        if m:
            lang, body = m.group(1), []
            i += 1
            while i < n and not L[i].startswith("```"):
                body.append(L[i])
                i += 1
            i += 1
            src = html.escape("\n".join(body), quote=False)
            if lang == "mermaid":
                out.append('<pre class="mermaid">%s</pre>' % src)
            else:
                out.append('<pre><code class="lang-%s">%s</code></pre>' % (lang, src))
            continue
        m = re.match(r"^(#{1,6})\s+(.*?)\s*#*\s*$", line)
        if m:
            lvl, text = len(m.group(1)), m.group(2)
            a = anchor_for(doc, text)
            doc.headings.append((lvl, plain(text), a))
            out.append('<h%d id="%s">%s<a class="hl" href="#%s">#</a></h%d>' % (lvl, a, inline(text, doc), a, lvl))
            i += 1
            continue
        if line.lstrip().startswith("|") and i + 1 < n and re.match(r"^\s*\|?\s*:?-{3,}", L[i + 1]):
            head = split_row(line)
            i += 2
            rows = []
            while i < n and L[i].lstrip().startswith("|"):
                rows.append(split_row(L[i]))
                i += 1
            t = ["<table><thead><tr>"]
            t += ["<th>%s</th>" % inline(c, doc) for c in head]
            t.append("</tr></thead><tbody>")
            for r in rows:
                t.append("<tr>" + "".join("<td>%s</td>" % inline(c, doc) for c in r) + "</tr>")
            t.append("</tbody></table>")
            out.append("".join(t))
            continue
        m = list_re.match(line)
        if m:
            ordered = m.group(2)[0].isdigit()
            tag = "ol" if ordered else "ul"
            items = []
            while i < n:
                m = list_re.match(L[i])
                if not m or m.group(1) != "":
                    break
                buf = [m.group(3)]
                i += 1
                # continuation lines: indented text or blank-then-indented
                while i < n:
                    if L[i].startswith("  ") and not list_re.match(L[i].strip()):
                        buf.append(L[i].strip())
                        i += 1
                    elif not L[i].strip() and i + 1 < n and L[i + 1].startswith("  "):
                        buf.append("")
                        i += 1
                    else:
                        break
                items.append(" ".join(b for b in buf if b))
                while i < n and not L[i].strip() and i + 1 < n and list_re.match(L[i + 1]) and not L[i + 1].startswith(" "):
                    i += 1  # loose list: blank line between items
            out.append("<%s>%s</%s>" % (tag, "".join("<li>%s</li>" % inline(x, doc) for x in items), tag))
            continue
        if line.startswith(">"):
            buf = []
            while i < n and L[i].startswith(">"):
                buf.append(L[i].lstrip("> ").rstrip())
                i += 1
            out.append("<blockquote>%s</blockquote>" % inline(" ".join(buf), doc))
            continue
        if line.startswith("<"):  # raw html passthrough
            out.append(line)
            i += 1
            continue
        buf = []
        while i < n and L[i].strip() and not re.match(r"^(```|#{1,6}\s|\||>)", L[i]) \
                and not list_re.match(L[i]):
            buf.append(L[i].strip())
            i += 1
        if not buf:  # safety: never loop
            buf, i = [line.strip()], i + 1
        para = inline(" ".join(buf), doc)
        out.append(para if para.startswith("<figure") else "<p>%s</p>" % para)
    return "\n".join(out)


# ---------------------------------------------------------------- page
CSS = """
:root{--bg:#fff;--fg:#1f2328;--mut:#59636e;--bd:#d1d9e0;--acc:#0969da;--side:#f6f8fa;--code:#eff1f3}
@media(prefers-color-scheme:dark){:root{--bg:#0d1117;--fg:#e6edf3;--mut:#9198a1;--bd:#3d444d;--acc:#4493f8;--side:#151b23;--code:#262c36}}
*{box-sizing:border-box}html{scroll-behavior:smooth;scroll-padding-top:12px}
body{margin:0;background:var(--bg);color:var(--fg);font:16px/1.6 -apple-system,Segoe UI,Helvetica,Arial,sans-serif}
#side{position:fixed;inset:0 auto 0 0;width:340px;overflow:auto;background:var(--side);border-right:1px solid var(--bd);padding:14px 12px 40px}
#side h1{font-size:18px;margin:0 0 8px}#filter{width:100%;padding:6px 8px;margin:0 0 10px;border:1px solid var(--bd);border-radius:6px;background:var(--bg);color:var(--fg)}
#side ul{list-style:none;margin:0;padding:0}#side li{margin:0}
#side a{display:block;color:var(--fg);text-decoration:none;padding:2px 6px;border-radius:4px;font-size:13.5px;line-height:1.35}
#side a:hover{background:var(--code)}#side a.active{background:var(--acc);color:#fff}
#side .d>a{font-weight:600;font-size:14.5px;margin-top:8px}#side .l2>a{padding-left:14px}#side .l3>a{padding-left:28px;color:var(--mut)}
#side .l3>a.active{color:#fff}#side .hide{display:none}
main{margin-left:340px;max-width:1100px;padding:24px 48px 120px}
section.doc{border-bottom:2px solid var(--bd);padding-bottom:32px;margin-bottom:40px}
h1,h2,h3,h4{line-height:1.25;margin:1.6em 0 .6em}h1{font-size:2em;border-bottom:1px solid var(--bd);padding-bottom:.3em}h2{font-size:1.5em;border-bottom:1px solid var(--bd);padding-bottom:.3em}
a{color:var(--acc)}a.hl{margin-left:.4em;opacity:0;text-decoration:none;font-size:.7em}h1:hover a.hl,h2:hover a.hl,h3:hover a.hl,h4:hover a.hl{opacity:.6}
code{background:var(--code);padding:.15em .35em;border-radius:5px;font:85% ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;word-break:break-word}
pre{background:var(--code);padding:12px;border-radius:6px;overflow:auto}pre code{padding:0;background:none;word-break:normal}
pre.mermaid{background:transparent;text-align:center;border:1px solid var(--bd);padding:16px;overflow:auto}
table{border-collapse:collapse;display:block;overflow:auto;max-width:100%;margin:1em 0}th,td{border:1px solid var(--bd);padding:6px 12px;vertical-align:top}th{background:var(--side)}tr:nth-child(2n) td{background:var(--side)}
figure.svgfig{margin:1em 0;border:1px solid var(--bd);padding:12px;background:#fff;overflow:auto}figure.svgfig svg{max-width:100%;height:auto}figcaption{color:#59636e;font-size:13px;text-align:center}
li{margin:.3em 0}
@media(max-width:900px){#side{position:static;width:auto;max-height:40vh}main{margin:0;padding:16px}}
@media print{#side{display:none}main{margin:0;max-width:none}}
pre.mermaid,figure.svgfig{cursor:zoom-in;position:relative}
pre.mermaid:hover,figure.svgfig:hover{outline:2px solid var(--acc)}
pre.mermaid.zhint::after,figure.svgfig.zhint::after{content:"click to zoom";position:absolute;right:8px;top:4px;font:12px sans-serif;color:var(--mut)}
#zv{position:fixed;inset:0;z-index:1000;background:rgba(0,0,0,.72);display:none}
#zv.on{display:block}
#zv .stage{position:absolute;inset:48px 16px 16px 16px;background:#fff;border-radius:8px;overflow:hidden;cursor:grab;touch-action:none}
#zv .stage.drag{cursor:grabbing}
#zv .stage svg{position:absolute;left:0;top:0;transform-origin:0 0;max-width:none!important;max-height:none!important;user-select:none}
#zv .bar{position:absolute;left:16px;right:16px;top:8px;height:34px;display:flex;gap:6px;align-items:center;color:#fff;font:13px sans-serif}
#zv .bar button{height:30px;min-width:34px;padding:0 10px;border:0;border-radius:6px;background:#fff;color:#1f2328;font:600 14px sans-serif;cursor:pointer}
#zv .bar span{margin-left:8px;opacity:.85}
"""

JS = r"""
(function(){
  var links=[].slice.call(document.querySelectorAll('#side a[href^="#"]'));
  var byId={};links.forEach(function(a){byId[a.getAttribute('href').slice(1)]=a;});
  var heads=[].slice.call(document.querySelectorAll('main h1[id],main h2[id],main h3[id]'));
  var cur=null;
  function spy(){
    var y=window.scrollY+80,best=null;
    for(var i=0;i<heads.length;i++){if(heads[i].offsetTop<=y)best=heads[i];else break;}
    if(best&&best.id!==cur){
      if(cur&&byId[cur])byId[cur].classList.remove('active');
      cur=best.id;var a=byId[cur];
      if(a){a.classList.add('active');var s=document.getElementById('side'),r=a.getBoundingClientRect();
        if(r.top<60||r.bottom>innerHeight-20)s.scrollTop+=r.top-innerHeight/2;}
    }
  }
  addEventListener('scroll',spy,{passive:true});
  var f=document.getElementById('filter');
  f.addEventListener('input',function(){
    var q=f.value.toLowerCase();
    [].forEach.call(document.querySelectorAll('#side li'),function(li){
      li.classList.toggle('hide',q&&li.textContent.toLowerCase().indexOf(q)<0&&!li.classList.contains('d'));
    });
  });
  function go(){
    if(window.mermaid){
      var dark=matchMedia('(prefers-color-scheme: dark)').matches;
      mermaid.initialize({startOnLoad:false,theme:dark?'dark':'default',securityLevel:'loose'});
      mermaid.run({querySelector:'pre.mermaid'}).then(function(){
        if(location.hash){var e=document.getElementById(location.hash.slice(1));if(e)e.scrollIntoView();}
        spy();
      }).catch(function(e){console.error(e);});
    }else{
      [].forEach.call(document.querySelectorAll('pre.mermaid'),function(p){p.insertAdjacentHTML('beforebegin','<p><em>Mermaid failed to load; diagram source shown.</em></p>');});
    }
  }
  function zoomable(){
    var ov=document.createElement('div');ov.id='zv';
    ov.innerHTML='<div class="bar"><button data-a="in">+</button><button data-a="out">&minus;</button><button data-a="fit">Fit</button><button data-a="one">100%</button><button data-a="x">Close (Esc)</button><span>wheel: zoom &middot; drag: pan &middot; double-click: fit</span></div><div class="stage"></div>';
    document.body.appendChild(ov);
    var stage=ov.querySelector('.stage'),svg=null,s=1,tx=0,ty=0,nw=1,nh=1;
    function apply(){svg.style.transform='translate('+tx+'px,'+ty+'px) scale('+s+')';}
    function fit(){
      var r=stage.getBoundingClientRect();
      s=Math.min(r.width/nw,r.height/nh);tx=(r.width-nw*s)/2;ty=(r.height-nh*s)/2;apply();
    }
    function zoomAt(f,cx,cy){
      var ns=Math.max(.05,Math.min(40,s*f));f=ns/s;
      tx=cx-(cx-tx)*f;ty=cy-(cy-ty)*f;s=ns;apply();
    }
    function centre(f){var r=stage.getBoundingClientRect();zoomAt(f,r.width/2,r.height/2);}
    function open(src){
      var el=src.querySelector('svg');if(!el)return;
      svg=el.cloneNode(true);
      var vb=(svg.getAttribute('viewBox')||'').split(/[ ,]+/).map(Number);
      if(vb.length===4&&vb[2]>0){nw=vb[2];nh=vb[3];}
      else{var b=el.getBoundingClientRect();nw=b.width||800;nh=b.height||600;}
      svg.removeAttribute('style');svg.setAttribute('width',nw);svg.setAttribute('height',nh);
      stage.innerHTML='';stage.appendChild(svg);
      ov.classList.add('on');document.body.style.overflow='hidden';fit();
    }
    function close(){ov.classList.remove('on');stage.innerHTML='';svg=null;document.body.style.overflow='';}
    [].forEach.call(document.querySelectorAll('pre.mermaid,figure.svgfig'),function(p){
      p.classList.add('zhint');
      p.addEventListener('click',function(e){if(e.target.closest('a'))return;open(p);});
    });
    ov.addEventListener('click',function(e){
      var a=e.target.getAttribute&&e.target.getAttribute('data-a');
      if(a==='in')centre(1.4);else if(a==='out')centre(1/1.4);else if(a==='fit')fit();
      else if(a==='one'){var r=stage.getBoundingClientRect();s=1;tx=(r.width-nw)/2;ty=(r.height-nh)/2;apply();}
      else if(a==='x'||e.target===ov)close();
    });
    stage.addEventListener('wheel',function(e){
      e.preventDefault();var r=stage.getBoundingClientRect();
      zoomAt(Math.exp(-e.deltaY*(e.ctrlKey?0.01:0.0015)),e.clientX-r.left,e.clientY-r.top);
    },{passive:false});
    var ptrs={},last=null,pd=0;
    stage.addEventListener('pointerdown',function(e){
      stage.setPointerCapture(e.pointerId);ptrs[e.pointerId]=[e.clientX,e.clientY];
      var k=Object.keys(ptrs);if(k.length===1)stage.classList.add('drag');
      if(k.length===2){var a=ptrs[k[0]],b=ptrs[k[1]];pd=Math.hypot(a[0]-b[0],a[1]-b[1]);}
    });
    stage.addEventListener('pointermove',function(e){
      if(!ptrs[e.pointerId])return;
      var k=Object.keys(ptrs),p=ptrs[e.pointerId];
      if(k.length===1){tx+=e.clientX-p[0];ty+=e.clientY-p[1];apply();}
      ptrs[e.pointerId]=[e.clientX,e.clientY];
      if(k.length===2){
        var a=ptrs[k[0]],b=ptrs[k[1]],d=Math.hypot(a[0]-b[0],a[1]-b[1]),r=stage.getBoundingClientRect();
        if(pd>0)zoomAt(d/pd,(a[0]+b[0])/2-r.left,(a[1]+b[1])/2-r.top);pd=d;
      }
    });
    function up(e){delete ptrs[e.pointerId];if(!Object.keys(ptrs).length)stage.classList.remove('drag');pd=0;}
    stage.addEventListener('pointerup',up);stage.addEventListener('pointercancel',up);
    stage.addEventListener('dblclick',fit);
    addEventListener('keydown',function(e){
      if(!ov.classList.contains('on'))return;
      if(e.key==='Escape')close();else if(e.key==='+'||e.key==='=')centre(1.4);else if(e.key==='-')centre(1/1.4);else if(e.key==='0')fit();
    });
    addEventListener('resize',function(){if(svg)fit();});
  }
  if(document.readyState==='loading')addEventListener('DOMContentLoaded',go);else go();
  spy();zoomable();
})();
"""


def get_mermaid(args):
    if args.cdn:
        return '<script src="%s"></script>' % MERMAID_URL
    path = args.mermaid_js
    if path:
        js = open(path, encoding="utf-8").read()
    else:
        if not os.path.exists(CACHE):
            try:
                os.makedirs(os.path.dirname(CACHE), exist_ok=True)
                with urllib.request.urlopen(MERMAID_URL, timeout=60) as r:
                    data = r.read()
                with open(CACHE, "wb") as f:
                    f.write(data)
            except Exception as e:  # network unavailable: fall back to the CDN tag
                print("warning: could not download mermaid (%s); referencing the CDN" % e, file=sys.stderr)
                return '<script src="%s"></script>' % MERMAID_URL
        js = open(CACHE, encoding="utf-8").read()
    return "<script>%s</script>" % js.replace("</script", "<\\/script")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-o", "--out", default=os.path.join(HERE, "inneros.html"))
    ap.add_argument("--mermaid-js", help="local mermaid.min.js to embed (offline)")
    ap.add_argument("--cdn", action="store_true", help="reference the CDN instead of embedding")
    args = ap.parse_args()

    names = sorted(f for f in os.listdir(HERE) if f.endswith(".md") and f != "README.md")
    names = ["README.md"] + names if os.path.exists(os.path.join(HERE, "README.md")) else names
    docs = [Doc(f) for f in names]

    sections, toc = [], []
    for d in docs:
        body = render(d)
        sections.append('<section class="doc" id="%s">\n%s\n</section>' % (d.id, body))
        toc.append('<li class="d"><a href="#%s">%s</a></li>' % (d.id, html.escape(d.headings[0][1] if d.headings else d.id)))
        for lvl, text, a in d.headings[1:]:
            if lvl in (2, 3):
                toc.append('<li class="l%d"><a href="#%s">%s</a></li>' % (lvl, a, html.escape(text)))

    title = "InnerOS architecture"
    page = ("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>%s</title><style>%s</style></head><body>"
            "<nav id=\"side\"><h1>%s</h1><input id=\"filter\" type=\"search\" placeholder=\"Filter contents\">"
            "<ul>%s</ul></nav><main>%s</main>%s<script>%s</script></body></html>"
            % (title, CSS, title, "\n".join(toc), "\n".join(sections), get_mermaid(args), JS))
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(page)
    nm = page.count('class="mermaid"')
    print("wrote %s (%d docs, %d toc entries, %d mermaid blocks, %.0f KiB)"
          % (args.out, len(docs), len(toc), nm, len(page) / 1024))


if __name__ == "__main__":
    main()
