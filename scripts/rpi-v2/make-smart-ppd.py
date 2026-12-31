#!/usr/bin/python3 -I
"""Turn the Gutenprint G1010 PPD (stdin) into the smart queue's PPD (stdout).

Every size gets a normal border. The sizes in BORDERLESS also get a second, zero-margin
"<size>.Borderless" entry, so clients list both and borderless is an explicit choice.

macOS sends its own names for sizes and paper types, and CUPS falls back to the default (A4,
plain) for names the PPD lacks. So those entries are renamed here to what macOS sends;
rastertog1010smart maps them back. Sizes not in SIZES are dropped.
"""
import re
import sys

SIZES = {"A4": "A4", "A5": "A5", "A6": "A6", "Letter": "Letter", "Legal": "Legal",
         "w288h432": "4x6", "w360h504": "5x7", "c8x10": "8x10"}
TYPES = {"Plain": "Stationery", "GlossyPaperStandard": "PhotographicGlossy",
         "Coated": "StationeryCoated", "TShirt": "Tshirt"}
BORDERLESS = {"A4", "Letter", "4x6", "5x7", "8x10"}
KEEP = ["Stationery", "PhotoPlusGloss2", "PhotographicGlossy", "PhotoProLuster",
        "PhotoProSemiGloss", "PhotopaperMatte", "PhotopaperOther"]  # first is the default
LEFT, BOTTOM, RIGHT, TOP = 10, 15, 10, 9  # points

out, areas, types = [], 0, 0
for line in sys.stdin.buffer.read().decode("latin-1").splitlines(keepends=True):
    line = re.sub(r'^(\*cupsFilter:.*) rastertogutenprint\.5\.3"', r'\1 rastertog1010smart"', line)
    line = re.sub(r"^(\*DefaultMediaType:\s*)(\S+)", lambda t: t[1] + KEEP[0], line)
    line = re.sub(r"^(\*MediaType )([^/:]+)", lambda t: t[1] + TYPES.get(t[2], t[2]), line)
    m = re.match(r"\*MediaType ([^/:]+)", line)
    if m:
        if m[1] not in KEEP:
            continue
        types += 1
    m = re.match(r"\*(PageSize|PageRegion|ImageableArea|PaperDimension) ([^/:]+)/([^:]+):(.*)", line, re.S)
    if not m:
        out.append(line)
        continue
    key, size, label, rest = m.groups()
    if size not in SIZES:
        continue
    size = SIZES[size]
    line = f"*{key} {size}/{label}:{rest}"
    extra = f"*{key} {size}.Borderless/{label} Borderless:{rest}" if size in BORDERLESS else ""
    if key == "ImageableArea":
        x0, y0, x1, y1 = map(float, re.search(r'"([^"]+)"', rest)[1].split())
        if x0 == 0 and y0 == 0:
            areas += 1
            line = f'*{key} {size}/{label}:\t"{LEFT:.3f} {BOTTOM:.3f} {x1 - RIGHT:.3f} {y1 - TOP:.3f}"\n'
    out += [line, extra]
text = "".join(out)
if 'rastertog1010smart"' not in text or not areas or types != len(KEEP) or text.count(".Borderless/") != 4 * len(BORDERLESS):
    sys.exit("ERROR: unexpected PPD layout, nothing written")
sys.stdout.buffer.write(text.encode("latin-1"))
