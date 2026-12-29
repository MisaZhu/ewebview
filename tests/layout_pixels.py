"""SDL software layout regressions. Requires Pillow and a built sdlbrowser.

python3 tests/layout_pixels.py path/to/sdlbrowser [--ahem path/to/wpt/fonts/Ahem.ttf]

These are independent geometry assertions, not WPT cases. Rectangles use
half-open coordinates in the content viewport. Comparing the entire image
also catches unexpected ink, missing content and wrongly clipped boxes.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from PIL import Image, ImageChops


CASES = [
    ("absolute units",
     '<div style="width:1in;height:6pt;padding-left:1mm;background:green"></div>',
     [(0, 0, 100, 8)]),
    ("trim outer margins only",
     '<div style="margin-trim:block;padding-top:3px;overflow:hidden">'
     '<div class="bar" style="margin:15px 0 7px"></div>'
     '<div class="bar" style="margin:4px 0 20px"></div></div><div class="bar"></div>',
     [(0, 3, 10, 13), (0, 20, 10, 40)]),
    ("collapse through an empty block",
     '<div style="overflow:hidden"><div style="margin:17px 0 11px"></div>'
     '<div class="bar" style="margin-top:13px"></div></div>',
     [(0, 17, 10, 27)]),
    ("empty block next to a trimmed edge",
     '<div style="margin-trim:block-start"><div style="margin:10px 0 30px"></div>'
     '<div class="bar" style="margin-top:12px"></div></div>',
     [(0, 0, 10, 10)]),
    ("flow-root keeps the first inner margin",
     '<div class="bar"></div><div style="display:flow-root;background:green;width:20px">'
     '<div style="margin-top:6px;height:4px"></div></div>',
     [(0, 0, 10, 10), (0, 10, 20, 20)]),
    ("leading and consecutive breaks",
     '<div style="font:16px/23px sans-serif"><br style="line-height:2px"><br></div>'
     '<div class="bar"></div>',
     [(0, 46, 10, 56)]),
    ("top and bottom alignment ignores source order",
     '<div style="font-size:0"><span class="bar" style="vertical-align:bottom"></span>'
     '<span class="bar" style="height:34px;vertical-align:top"></span></div>',
     [(0, 24, 10, 34), (10, 0, 20, 34)]),
    ("centered atomic inlines",
     '<div style="font-size:0"><span class="bar" style="baseline-shift:center"></span>'
     '<span class="bar" style="height:28px;baseline-shift:center"></span></div>',
     [(0, 9, 10, 19), (10, 0, 20, 28)]),
    ("empty inline advances the cursor",
     '<div style="font-size:0"><span style="margin-left:7px;padding-right:5px"></span>'
     '<span class="bar"></span></div>',
     [(12, 0, 22, 10)]),
]

FONT_CASES = [
    ("ch uses the loaded font's zero advance",
     '<div style="font:20px/1 Square;margin-left:1ch;width:3ch;height:8px;background:green"></div>',
     [(20, 0, 80, 8)]),
    ("nonbreaking space is one unbreakable run",
     '<div style="font:20px/1 Square;color:green;width:2ch">X&nbsp;X</div>',
     [(0, 0, 20, 20), (40, 0, 60, 20)]),
    ("negative end margin does not suppress wrapping",
     '<div style="font:20px/1 Square;color:green;width:4ch">'
     '<span style="margin-right:-2ch">XX XX</span></div>',
     [(0, 0, 40, 40)]),
    ("fixed inline-block width with overflowing ink",
     '<div style="font:20px/1 Square"><span style="display:inline-block;'
     'width:2ch;color:white;white-space:nowrap">XXXX</span>'
     '<span class="bar" style="vertical-align:top"></span></div>',
     [(40, 0, 50, 10)]),
    ("font swap and first-line paint",
     '<style>div::first-line{color:green}</style>'
     '<div style="font:25px/2 Square;color:white;text-box-trim:trim-start">X<span>X</span><br>X</div>',
     [(0, 0, 50, 25)]),
    ("trim without clipping a bottom aligned inline",
     '<div style="padding-top:20px;font:20px/1 Square;color:green;text-box:trim-both text">'
     'X<span class="bar" style="height:40px;vertical-align:bottom"></span></div>'
     '<div class="bar"></div>',
     [(0, 20, 20, 40), (20, 0, 30, 40), (0, 40, 10, 50)]),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--ahem", type=Path)
    args = parser.parse_args()
    binary = args.binary.resolve(strict=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("EWEB", "SDL_"))}
    env.update(SDL_VIDEODRIVER="dummy", EWEB_SOFTWARE_RENDER="1", EWEB_WINDOW="800x656",
               EWEB_UI_SCALE="1", EWEB_SHOT_IDLE_MS="290", EWEB_FONTDBG="1")
    font = ""
    if args.ahem:
        url = args.ahem.resolve(strict=True).as_uri()
        font = "@font-face{font-family:Square;src:url('%s')}" % url
    failures = 0
    with tempfile.TemporaryDirectory() as temp:
        for i, (name, body, rectangles) in enumerate(CASES + (FONT_CASES if font else [])):
            page = Path(temp, f"{i}.html")
            shot = page.with_suffix(".bmp")
            page.write_text('<!doctype html><style>body{margin:0;background:white}'
                            '.bar{width:10px;height:10px;background:green}'
                            'span.bar{display:inline-block}' +
                            (font if i >= len(CASES) else "") + '</style>' + body)
            proc = subprocess.run([binary, page.as_uri(), "--shot", shot, "330"],
                                  env=env, capture_output=True, check=True, timeout=10)
            if i >= len(CASES) and b"registered family=Square " not in proc.stderr:
                raise RuntimeError("Font was not loaded: " + proc.stderr.decode(errors="replace"))
            with Image.open(shot) as bmp:
                actual = bmp.convert("RGB")
            expected = Image.new("RGB", (800, 600), "white")
            for rect in rectangles:
                expected.paste((0, 128, 0), rect)
            bounds = ImageChops.difference(actual, expected).getbbox()
            print(name, "PASS" if bounds is None else f"FAIL at {bounds}")
            failures += int(bounds is not None)
    if not font:
        print("Webfont checks omitted. Supply --ahem to include them.")
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(main())
