#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Draw the perf-prof framework diagram: docs/images/perf-prof_framework.svg.

    ./make_framework.py                 # writes perf-prof_framework.svg next to this file
    ./make_framework.py OUTDIR          # writes into OUTDIR

What it draws (1280 x 1000, white background, plain SVG, no external files):

    +-- header: logo, title, the three summary pills
    |
    +-- KERNEL
    |     four event sources  tracepoint / kprobe / uprobe·USDT / PMU·breakpoint
    |     trace event filter (columns 0-1) and PMU filter (columns 2-3)
    |     eBPF filter on perf_event          -- dashed: optional layer
    |     perf_event: per-cpu/per-thread counter + mmap ring buffer
    |     |-- BPF event column (right)
    |           built-in sources, expr -> eBPF
    |           BPF event module flow       -- dashed: optional layer
    |           wakeup.bpf.c -> make M=dir -> .event.so -> install ->
    |           dlopen() -> bpf:wakeup, plus the attach arrow into perf_event
    |
    +-- USER SPACE
          order -> clock convert -> user filters -> profiler
          the 35+ built-in profilers in seven groups, fed by the profiler
          python · sql, output, and the services strip

The page docs/index.html embeds this SVG, README.md and docs/framework_zh.md
link to it. Regenerate whenever the framework, the event syntax or the
BPF event sources change, and commit the result with the page.

Only the standard library is needed. The layout is written top to bottom in
framework_svg(): the globals below hold the palette and fonts, the Doc class
emits primitives, and the coordinates are computed from a few anchors (L, gx,
IW, LW, BX, SY/FY/EY/PY, UY/gy) so the panels line up as the content changes.
"""
import sys

# Palette of the white theme: surfaces p0..p3, borders bd/bd2, text tx/tx2/tx3
# and one accent per event source or layer. "arrow" is the colour of the plain
# connectors; a coloured arrow uses its own accent.
C = dict(bg="#ffffff", p0="#fbfcfe", p1="#f7f9fc", p2="#eef3f9", p3="#e6edf6",
         bd="#e2e8f0", bd2="#cbd5e1", tx="#0f172a", tx2="#475569", tx3="#7b899d",
         cyan="#0891b2", blue="#2563eb", violet="#7c3aed", green="#059669",
         amber="#b45309", pink="#db2777", orange="#c2410c", red="#dc2626", arrow="#94a3b8")

# Font stacks: SANS for labels, MONO for commands, event names and fields.
SANS = "Inter,ui-sans-serif,-apple-system,'Segoe UI',Roboto,'Noto Sans CJK SC','DejaVu Sans',sans-serif"
MONO = "'JetBrains Mono',ui-monospace,'SFMono-Regular',Menlo,'DejaVu Sans Mono',monospace"


def tint(col, k):
    """mix col toward white; k=0 keeps col, k=1 is white.

    Used for the source cards: the 5px bar on the left edge takes the
    accent at tint(col, .55) so it marks the column without competing with
    the title, which keeps the full accent.
    """
    c = [int(col[i:i + 2], 16) for i in (1, 3, 5)]
    return "#%02x%02x%02x" % tuple(round(a + (255 - a) * k) for a in c)


def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


# The perf-prof logo mark: a trace line with a sample point, on a dark tile.
# TRACE is the polyline; the marker at 36.5,17 is the captured sample.
TRACE = "M8 44 H16 L21 36 L26 44 H31 L36.5 17 L42 44 H49 L53 39 L57 44"


def mark(uid, tile=True):
    """Logo mark at 64x64. uid keeps the gradient ids unique when the mark
    is inlined more than once; tile=False draws only the trace."""
    g = [f'''<defs>
  <linearGradient id="{uid}-s" x1="8" y1="0" x2="57" y2="0" gradientUnits="userSpaceOnUse">
    <stop offset="0" stop-color="#22d3ee"/><stop offset=".55" stop-color="#3b82f6"/><stop offset="1" stop-color="#8b5cf6"/>
  </linearGradient>
  <linearGradient id="{uid}-f" x1="0" y1="17" x2="0" y2="52" gradientUnits="userSpaceOnUse">
    <stop offset="0" stop-color="#22d3ee" stop-opacity=".35"/><stop offset="1" stop-color="#3b82f6" stop-opacity="0"/>
  </linearGradient>
</defs>''']
    if tile:
        g.append('<rect width="64" height="64" rx="15" fill="#0f172a"/>')
        g.append(f'<rect x=".75" y=".75" width="62.5" height="62.5" rx="14.3" fill="none" stroke="{C["bd2"]}" stroke-width="1.5"/>')
    g.append(f'<path d="M14 12v38M25 12v38M36.5 12v38M48 12v38" stroke="#2c3e60" stroke-width=".8" opacity=".6"/>')
    g.append(f'<path d="M8 50.5H57" stroke="#2c3e60" stroke-width="1.2" stroke-linecap="round"/>')
    g.append(f'<path d="{TRACE} V50.5 H8 Z" fill="url(#{uid}-f)"/>')
    g.append(f'<path d="{TRACE}" fill="none" stroke="url(#{uid}-s)" stroke-width="3.6" stroke-linejoin="round" stroke-linecap="round"/>')
    g.append('<circle cx="36.5" cy="17" r="7" fill="#22d3ee" opacity=".2"/>')
    g.append('<circle cx="36.5" cy="17" r="3.4" fill="#ecfeff" stroke="#22d3ee" stroke-width="1.6"/>')
    return "\n".join(g)


class Doc:
    """Collects SVG fragments and emits the final document.

    text()/rect()/path()/pill() take coordinates in the viewBox and write
    them straight out; no layout engine, hence the explicit x/y everywhere.
    """

    def __init__(s, w, h):
        s.w, s.h, s.out, s.heads = w, h, [], {}

    def head(s, col):
        """One arrowhead per colour, in that colour, sized in user units.

        markerUnits="userSpaceOnUse" keeps every head 8px wide regardless of
        the stroke width, so a 1.2px module link and a 1.6px pipeline arrow
        end in the same shape.
        """
        mid = "ah-" + col.lstrip("#")
        s.heads[mid] = (f'<marker id="{mid}" viewBox="0 0 10 10" refX="8.5" refY="5" markerUnits="userSpaceOnUse" '
                        f'markerWidth="8" markerHeight="8" orient="auto"><path d="M2 1.5 L8.5 5 L2 8.5" fill="none" '
                        f'stroke="{col}" stroke-width="1.7" stroke-linecap="round" stroke-linejoin="round"/></marker>')
        return f"url(#{mid})"

    def add(s, x):
        s.out.append(x)

    def text(s, x, y, t, size=13, fill=None, weight=400, anchor="start", mono=False, ls=0):
        s.add(f'<text x="{x:g}" y="{y:g}" font-family="{MONO if mono else SANS}" font-size="{size}" '
              f'font-weight="{weight}" fill="{fill or C["tx"]}" text-anchor="{anchor}"'
              + (f' letter-spacing="{ls}"' if ls else "") + f'>{esc(t)}</text>')

    def rect(s, x, y, w, h, rx=10, fill="none", stroke=None, sw=1, op=None, dash=None):
        a = f'<rect x="{x:g}" y="{y:g}" width="{w:g}" height="{h:g}" rx="{rx}" fill="{fill}"'
        if stroke:
            a += f' stroke="{stroke}" stroke-width="{sw}"'
        if op is not None:
            a += f' opacity="{op}"'
        if dash:
            a += f' stroke-dasharray="{dash}"'
        s.add(a + "/>")

    def path(s, d, stroke, sw=1.5, marker=True, dash=None, op=None):
        a = f'<path d="{d}" fill="none" stroke="{stroke}" stroke-width="{sw}" stroke-linecap="round" stroke-linejoin="round"'
        if marker:
            a += f' marker-end="{s.head(stroke)}"'
        if dash:
            a += f' stroke-dasharray="{dash}"'
        if op is not None:
            a += f' opacity="{op}"'
        s.add(a + "/>")

    def pill(s, x, y, t, col, size=10.5):
        w = len(t) * size * 0.62 + 18
        s.rect(x, y, w, 20, 10, col, op=.08)
        s.rect(x, y, w, 20, 10, "none", col, 1, op=.55)
        s.text(x + w / 2, y + 14, t, size, col, 600, "middle", True)
        return w

    def svg(s):
        """The document: every collected arrowhead in one <defs>, then the body."""
        return (f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {s.w} {s.h}" width="{s.w}" height="{s.h}" '
                f'role="img" aria-label="perf-prof framework">\n<defs>' + "".join(s.heads.values()) + '</defs>\n' + "\n".join(s.out) + "\n</svg>\n")


def framework_svg():
    """Build the whole diagram and return it as an SVG string."""
    W, H = 1280, 1000
    d = Doc(W, H)
    d.add(f'''<defs>
  <linearGradient id="kgl" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{C['cyan']}" stop-opacity=".05"/><stop offset=".4" stop-color="{C['cyan']}" stop-opacity="0"/></linearGradient>
  <linearGradient id="ugl" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="{C['violet']}" stop-opacity=".06"/><stop offset=".3" stop-color="{C['violet']}" stop-opacity="0"/></linearGradient>
  <pattern id="grid" width="32" height="32" patternUnits="userSpaceOnUse"><path d="M32 0H0V32" fill="none" stroke="#0f172a" stroke-opacity=".035"/></pattern>
</defs>''')
    d.rect(0, 0, W, H, 0, C["bg"])
    d.rect(0, 0, W, H, 0, "url(#grid)")

    # header ------------------------------------------------------------
    d.add(f'<g transform="translate(40,26) scale(.6875)">{mark("hd")}</g>')
    d.add(f'<text x="94" y="50" font-family="{SANS}" font-size="26" font-weight="700" fill="{C["tx"]}">perf-prof'
          f'<tspan dx="10" font-weight="400" fill="{C["tx3"]}">framework</tspan></text>')
    d.text(94, 72, "event sources → in-kernel filters → ring buffer → ordered, real-time analysis in memory", 12, C["tx3"], mono=True)
    x = W - 40
    for t, col in reversed([("Linux 3.10+", C["green"]), ("libperf · libtraceevent · libbpf", C["blue"]), ("no disk writes", C["cyan"])]):
        w = len(t) * 10.5 * .62 + 18
        x -= w
        d.pill(x, 34, t, col)
        x -= 10

    L, R_ = 40, W - 40
    IW = R_ - L
    gx = L + 24

    BW, BGAP = 280, 24
    LW = IW - 48 - BW - BGAP          # left pipeline width
    BX = gx + LW + BGAP               # bpf column x
    NC, CG = 4, 14
    cw = (LW - CG * (NC - 1)) / NC
    colx = lambda i: gx + i * (cw + CG)

    # ================= KERNEL =================
    # Background, title row, and the legend for the dashed boxes: a dashed
    # outline is an optional layer, present only when it is used (the eBPF
    # filter when filter options are given, the BPF event module for -e bpf:).
    KY, KH = 100, 386
    d.rect(L, KY, IW, KH, 16, C["p0"], C["bd"])
    d.rect(L, KY, IW, KH, 16, "url(#kgl)")
    d.text(L + 24, KY + 32, "KERNEL", 13, C["cyan"], 700, mono=True, ls=2)
    d.text(L + 104, KY + 32, "events are filtered before the ring buffer — what doesn't match never leaves the kernel", 12, C["tx3"])
    d.add(f'<rect x="{L + IW - 320:g}" y="{KY + 21:g}" width="26" height="12" rx="4" fill="none" stroke="{C["tx3"]}" stroke-width="1" stroke-dasharray="3 2.5"/>')
    d.text(L + IW - 286, KY + 31, "optional layer, on only when used", 10.5, C["tx3"])

    # The four event sources, one card each: name, the -e syntax it accepts,
    # and a one-line role. Their centres feed the arrows into the filters.
    cols = [
        ("tracepoint", "sys:name", "static kernel probes", C["cyan"]),
        ("kprobe", "kprobe:func", "dynamic kernel probes", C["green"]),
        ("uprobe · USDT", "uprobe:/bin:func", "user-space probes", C["amber"]),
        ("PMU · breakpoint", "cycles · mem:addr", "hardware / software", C["pink"]),
    ]
    SY = KY + 52
    centers = []
    for i, (name, syn, desc, col) in enumerate(cols):
        x = colx(i)
        centers.append(x + cw / 2)
        d.rect(x, SY, cw, 74, 10, C["p1"], C["bd2"])
        d.rect(x, SY, 5, 74, 2.5, tint(col, .55))
        d.text(x + 18, SY + 25, name, 15, col, 700)
        d.text(x + 18, SY + 45, syn, 11, C["tx2"], mono=True)
        d.text(x + 18, SY + 62, desc, 11, C["tx3"])

    # In-kernel filters. Tracepoints and kprobes go through the trace event
    # filter (columns 0-1), uprobes and PMU/breakpoint through the PMU filter
    # (columns 2-3); both feed the eBPF filter, which is the optional layer.
    FY = SY + 74 + 18
    d.rect(colx(0), FY, cw * 2 + CG, 50, 9, C["p2"], C["cyan"], 1.1)
    d.text(colx(0) + 16, FY + 21, "trace event filter", 13, C["cyan"], 700)
    d.text(colx(0) + 16, FY + 39, "field predicates · prev_state==2 && pid>1000", 10.5, C["tx3"], mono=True)
    d.rect(colx(2), FY, cw * 2 + CG, 50, 9, C["p2"], C["pink"], 1.1)
    d.text(colx(2) + 16, FY + 21, "PMU filter", 13, C["pink"], 700)
    d.text(colx(2) + 16, FY + 39, "--exclude-user/kernel/guest/host", 10.5, C["tx3"], mono=True)
    d.path(f"M{centers[1]:g} {SY + 76} V{FY - 4}", C["arrow"])
    d.path(f"M{centers[3]:g} {SY + 76} V{FY - 4}", C["arrow"])

    EY = FY + 66
    d.rect(gx, EY, LW, 40, 9, C["p2"], C["blue"], 1.1, dash="5 4")
    d.text(gx + 16, EY + 25, "eBPF filter", 13, C["blue"], 700)
    d.text(gx + 112, EY + 25, "on perf_event · --irqs_disabled --tif_need_resched --nr_running_min --sched_policy --exclude_pid",
           10.5, C["tx3"], mono=True)
    d.path(f"M{colx(0) + cw:g} {FY + 52} V{EY - 4}", C["arrow"])
    d.path(f"M{colx(3) + cw / 2:g} {FY + 52} V{EY - 4}", C["arrow"])

    # perf_event: the per-cpu / per-thread counter and its mmap ring buffer.
    # The cells are one hue fading toward the tail, empty ones are free slots;
    # head marks where the writer is, "read · discarded" where user space is.
    PY = EY + 56
    d.rect(gx, PY, LW, 98, 10, C["p1"], C["bd2"])
    d.text(gx + 18, PY + 28, "perf_event", 14, C["tx"], 700, mono=True)
    d.text(gx + 18, PY + 48, "per-cpu / per-thread", 11, C["tx3"])
    d.text(gx + 18, PY + 66, "counter + mmap ring buffer", 11, C["tx3"])
    rbx = gx + 240
    rbw = LW - 260
    d.text(rbx, PY + 24, "sample = cpu · pid/tid · time · callchain · raw · regs · user stack", 10.5, C["tx3"], mono=True)
    cells = 26
    cwid = rbw / cells
    head = 19
    for i in range(cells):
        x = rbx + i * cwid
        if i < head:
            # one hue, older samples fade out toward the tail
            d.rect(x, PY + 38, cwid - 5, 28, 4, C["cyan"], op=round(.18 + .62 * i / (head - 1), 2))
        else:
            d.rect(x, PY + 38, cwid - 5, 28, 4, C["bg"], C["bd2"], 1)
    d.text(rbx, PY + 79, "◀ read · discarded after processing", 9.5, C["tx3"], mono=True)
    d.text(rbx + 19 * cwid - 2.5, PY + 79, "▲ head", 9.5, C["tx3"], anchor="middle", mono=True)
    d.path(f"M{gx + LW / 2:g} {EY + 42} V{PY - 4}", C["arrow"])

    # ---------------- BPF event column ----------------
    # Right-hand column, in two parts: the built-in sources (bpf:sched_rundelay,
    # bpf:kvm_exit, compiled into the binary) with the expr -> eBPF in-kernel
    # filter, and the BPF event module flow, which is the optional layer.
    # The attach arrow points left into perf_event: a module is one more
    # perf_event source.
    d.rect(BX, SY, BW, 58, 10, C["p1"], C["violet"], 1.2)
    d.text(BX + 16, SY + 22, "BPF event · built-in", 13, C["violet"], 700)
    d.text(BX + 16, SY + 39, "bpf:sched_rundelay · bpf:kvm_exit", 10.5, C["tx2"], mono=True)
    d.text(BX + 16, SY + 52, "compiled into the binary", 9.5, C["tx3"])

    BY1 = SY + 66
    d.rect(BX, BY1, BW, 38, 9, C["p2"], C["violet"], 1.1)
    d.text(BX + 14, BY1 + 15, "expr → eBPF", 12, C["violet"], 700)
    d.text(BX + 14, BY1 + 30, "/rundelay>1000000/  filtered in kernel", 9.5, C["tx3"], mono=True)

    MY = BY1 + 46
    MH = PY + 98 - MY
    d.rect(BX, MY, BW, MH, 10, C["bg"], C["violet"], 1.2, dash="5 4")
    d.add(f'<rect x="{BX:g}" y="{MY:g}" width="{BW:g}" height="24" rx="10" fill="{C["violet"]}" opacity=".08"/>')
    d.text(BX + 14, MY + 16, "BPF event module", 11.5, C["violet"], 700, mono=True)
    d.text(BX + BW - 14, MY + 16, "loaded at run time", 9.5, C["tx3"], anchor="end", mono=True)

    steps = [
        ("chip", "wakeup.bpf.c", "BPF_EVENT_DESC · EXPR_FILTER"),
        ("link", "make M=dir  · tree or perf-prof-devel", None),
        ("chip", "wakeup.event.so", "skeleton · ops · -fPIC"),
        ("link", "install  · or PERF_PROF_BPF_EVENT_PATH=dir", None),
        ("chip", "/usr/lib64/perf-prof/bpf-events/", None),
        ("link", "dlopen() · owner & ABI check", None),
        ("chip", "bpf:wakeup", "list · help · /EXPR/ · sql"),
    ]
    yy = MY + 32
    for kind, t, note in steps:
        if kind == "chip":
            d.rect(BX + 12, yy, BW - 24, 21, 6, C["violet"], op=.07)
            d.text(BX + 22, yy + 14.5, t, 10.2, C["violet"], 600, mono=True)
            if note:
                d.text(BX + BW - 20, yy + 14.5, note, 9.5, C["tx3"], anchor="end")
            yy += 21
        else:
            d.add(f'<path d="M{BX + 30:g} {yy + 1} V{yy + 15}" stroke="{C["violet"]}" stroke-width="1.2" opacity=".55" marker-end="{d.head(C["violet"])}"/>')
            d.text(BX + 38, yy + 13, t, 9.5, C["tx3"], mono=True)
            yy += 22
    # attach arrow into perf_event
    d.add(f'<path d="M{BX - 2:g} {PY + 49:g} H{gx + LW + 4:g}" fill="none" stroke="{C["violet"]}" stroke-width="1.4" '
          f'stroke-dasharray="4 3" marker-end="{d.head(C["violet"])}" opacity=".85"/>')

    # ================= USER =================
    # The ring buffer is read with mmap + poll; every event is processed as it
    # arrives and then discarded, which is what "no disk writes" means.
    UY = KY + KH + 34
    UH = H - UY - 24
    d.path(f"M{gx + LW / 2:g} {KY + KH + 2} V{UY - 4}", C["cyan"], 1.6)
    d.text(gx + LW / 2 + 12, KY + KH + 22, "mmap read · poll", 10.5, C["tx3"], mono=True)
    d.rect(L, UY, IW, UH, 16, C["p0"], C["bd"])
    d.rect(L, UY, IW, UH, 16, "url(#ugl)")
    d.text(L + 24, UY + 32, "USER SPACE", 13, C["violet"], 700, mono=True, ls=2)
    d.text(L + 144, UY + 32, "each event is processed as it arrives, then discarded — safe to run for days", 12, C["tx3"])

    # The user-space pipeline: order (merge the per-cpu buffers by time),
    # clock convert, user filters, profiler. This is the same four steps in
    # every profiler.
    stages = [
        ("order", "merge per-cpu buffers by time", C["cyan"]),
        ("clock convert", "perf → tsc · kvmclock · guest", C["blue"]),
        ("user filters", "expr · pid follow · matcher", C["violet"]),
        ("profiler", "init · sample() · interval", C["green"]),
    ]
    sy, sg = UY + 50, 34
    sw_ = (IW - 48 - sg * 3) / 4
    for i, (nm, ds, col) in enumerate(stages):
        x = gx + i * (sw_ + sg)
        d.rect(x, sy, sw_, 52, 10, C["p2"], C["bd2"])
        d.rect(x + 10, sy + 50, sw_ - 20, 2, 1, col)
        d.text(x + 16, sy + 22, nm, 13.5, col, 700, mono=True)
        d.text(x + 16, sy + 40, ds, 11, C["tx3"])
        if i:
            d.path(f"M{x - sg + 4:g} {sy + 26} H{x - 6:g}", C["arrow"])

    # The built-in profilers, grouped by the kind of question they answer.
    # A single green tree from the profiler stage fans out to all of them.
    gy = sy + 104
    d.text(gx, gy - 26, "35+ BUILT-IN PROFILERS", 10.5, C["tx3"], 700, mono=True, ls=1.5)
    pcx = gx + 3 * (sw_ + sg) + sw_ / 2
    groups = [
        ("trace", ["trace", "event-care", "usdt"], C["cyan"]),
        ("count", ["stat", "top", "agg", "hrcount", "percpu-stat"], C["green"]),
        ("latency", ["multi-trace", "syscalls", "rundelay", "nested-trace"], C["amber"]),
        ("sched · cpu", ["task-state", "oncpu", "profile", "cpu-util"], C["blue"]),
        ("memory", ["kmemleak", "kmemprof", "page-faults"], C["pink"]),
        ("virt · io · hw", ["kvm-exit", "kvmmmu", "blktrace", "hwstat", "llcstat"], C["orange"]),
        ("debug", ["watchdog", "irq-off", "hrtimer", "breakpoint", "split-lock"], C["violet"]),
    ]
    ng, pg = len(groups), 12
    pw = (IW - 48 - pg * (ng - 1)) / ng
    ph = 134
    for i, (nm, items, col) in enumerate(groups):
        x = gx + i * (pw + pg)
        d.rect(x, gy, pw, ph, 10, C["p1"], C["bd2"])
        d.add(f'<path d="M{x + .5:g} {gy + 26} V{gy + 10} a9.5 9.5 0 0 1 9.5 -9.5 H{x + pw - 10:g} a9.5 9.5 0 0 1 9.5 9.5 V{gy + 26} Z" fill="{col}" opacity=".1"/>')
        d.text(x + 12, gy + 18, nm, 12, col, 700)
        d.path(f"M{x + pw / 2:g} {gy - 14} V{gy - 4}", C["green"], 1.2, op=.7)
        for j, it in enumerate(items):
            d.text(x + 12, gy + 46 + j * 18, it, 11, C["tx2"], mono=True)

    bx0, bx1 = gx + pw / 2, gx + (ng - 1) * (pw + pg) + pw / 2
    d.path(f"M{pcx:g} {sy + 54} V{gy - 14} M{bx0:g} {gy - 14} H{bx1:g}", C["green"], 1.4, marker=False, op=.7)
    # Scripting and the output side, then the services every profiler may use.
    oy = gy + ph + 16
    half = (IW - 48 - 16) / 2
    d.rect(gx, oy, half, 54, 10, C["p2"], C["violet"], 1.1)
    d.text(gx + 16, oy + 22, "python · sql", 13.5, C["violet"], 700, mono=True)
    d.text(gx + 16, oy + 41, "events as PerfEvent objects / SQLite tables — write the analysis, not the tracer", 11, C["tx3"])
    x = gx + half + 16
    d.rect(x, oy, half, 54, 10, C["p2"], C["green"], 1.1)
    d.text(x + 16, oy + 22, "output", 13.5, C["green"], 700, mono=True)
    d.text(x + 16, oy + 41, "latency distribution · Top-N · flame graph · heatmap · leak stacks", 11, C["tx3"])

    iy = oy + 70
    d.rect(gx, iy, IW - 48, 34, 9, C["p1"], C["bd"])
    d.text(gx + 16, iy + 22, "SERVICES", 10.5, C["tx3"], 700, mono=True, ls=1.5)
    d.text(gx + 108, iy + 22,
           "symbols · DWARF unwind · python stack · expr · comm · ptrace follow · vcpu map · push/pull Guest ↔ Host",
           11.5, C["tx2"])
    return d.svg()


if __name__ == "__main__":
    import os
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))
    path = os.path.join(out, "perf-prof_framework.svg")
    with open(path, "w") as f:
        f.write(framework_svg())
    print("written", path)
