#!/usr/bin/env python3
"""frame_tool.py -- measure and cut real console frames for the harness predicates.

The harness decides where the console is by looking at small regions of a
captured frame (see ``console_capture.RegionMeanVerifier``). Every number in
those predicates came off a real frame; this is the one re-runnable way to take
them, so nobody has to re-derive the crop code:

  frame_tool.py regions
      The named regions the harness predicates use, with their screen.
  frame_tool.py means FRAME [FRAME ...] [--region x,y,w,h --screen top|bottom]
      Mean RGB of those regions (or of one region you name) in each frame.
  frame_tool.py crop FRAME --screen top|bottom --region x,y,w,h --out PNG
      Write one region as a PNG: a reference picture for a ``template``
      predicate (committed under ``reference/``) or a test fixture.

A FRAME is any PNG the n3ds MCP's ``get_screen`` saved (``both`` = one 400x480
image, one screen = 400x240 or 320x240; see ``screens_from_image``) or a
Rosalina screenshot BMP. Run it with the n3ds-mcp venv Python (it has Pillow).
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

import console_capture as cc

# name -> (screen, region); the regions the predicates in console_capture use.
NAMED_REGIONS: dict[str, tuple[str, tuple[int, int, int, int]]] = {
    "plaza-name-label": ("top", cc.PLAZA_NAME_LABEL_REGION),
    "plaza-card-margin": ("top", cc.PLAZA_CARD_MARGIN_REGION),
    "plaza-switch-icons-tab": ("bottom", cc.PLAZA_SWITCH_ICONS_TAB_REGION),
    "plaza-track-row": ("top", cc.PLAZA_TRACK_ROW_REGION),
}


def _parse_region(text: str) -> tuple[int, int, int, int]:
    try:
        x, y, w, h = (int(p) for p in text.split(","))
    except ValueError:
        raise argparse.ArgumentTypeError(f"region must be x,y,w,h integers, got {text!r}")
    return x, y, w, h


def _load(path: str) -> dict:
    from PIL import Image

    img = Image.open(path)
    img.load()
    return cc.screens_from_image(img)


def _mean(img, region) -> tuple[int, int, int]:
    from PIL import ImageStat

    x, y, w, h = region
    stat = ImageStat.Stat(img.crop((x, y, x + w, y + h)).convert("RGB"))
    return tuple(round(m) for m in stat.mean[:3])  # type: ignore[return-value]


def cmd_regions(_args) -> int:
    for name, (screen, region) in NAMED_REGIONS.items():
        print(f"{name:24s} {screen:6s} x,y,w,h = {','.join(map(str, region))}")
    return 0


def cmd_means(args) -> int:
    if args.region:
        wanted = {"region": (args.screen, args.region)}
    else:
        wanted = NAMED_REGIONS
    for frame in args.frames:
        screens = _load(frame)
        print(Path(frame).name)
        for name, (screen, region) in wanted.items():
            if screen not in screens:
                continue
            print(f"  {name:24s} {screen:6s} {_mean(screens[screen], region)}")
    return 0


def cmd_crop(args) -> int:
    screens = _load(args.frame)
    if args.screen not in screens:
        print(f"{args.frame} has no {args.screen} screen (has {sorted(screens)})",
              file=sys.stderr)
        return 2
    x, y, w, h = args.region
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    screens[args.screen].crop((x, y, x + w, y + h)).save(out)
    print(f"wrote {out} ({w}x{h} of {args.screen})")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(prog="frame_tool", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("regions", help="List the harness's named regions.").set_defaults(fn=cmd_regions)

    m = sub.add_parser("means", help="Mean RGB of the named regions in each frame.")
    m.add_argument("frames", nargs="+")
    m.add_argument("--region", type=_parse_region, help="One region x,y,w,h instead of the named ones.")
    m.add_argument("--screen", choices=("top", "bottom"), default="top",
                   help="Which screen --region is on (default top).")
    m.set_defaults(fn=cmd_means)

    c = sub.add_parser("crop", help="Write one region of one frame as a PNG.")
    c.add_argument("frame")
    c.add_argument("--screen", choices=("top", "bottom"), required=True)
    c.add_argument("--region", type=_parse_region, required=True)
    c.add_argument("--out", required=True)
    c.set_defaults(fn=cmd_crop)

    args = ap.parse_args(argv)
    return args.fn(args)


if __name__ == "__main__":
    sys.exit(main())
