#!/usr/bin/env bash
# The logo's two SVGs are the only source. Every other image comes from this script.
#
#   bash assets/logo/logo.sh build            PNGs, the Windows icon and the GitHub social card,
#                                             written to assets/logo/out/ (git-ignored)
#   bash assets/logo/logo.sh look a.svg ...   five PNGs per SVG in out/look/ beside it (git-ignored
#                                             too), to judge a drawing by eye: 512 px on white and
#                                             on GitHub dark, then 64, 32 and 16 px on white
#
# Needs Inkscape 1.0 or later (rendering) and, for build, ImageMagick's `magick` (icon and card
# assembly). INKSCAPE names the program to use; without it the script takes `inkscape` from PATH,
# then the usual Windows install folder.
# caesar-salad.svg is the mark. caesar-salad-small.svg is a simpler drawing of it, used for every
# size of 32 px and under.
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

die() { echo "$1" >&2; exit "${2:-1}"; }

# Called once a subcommand's arguments are known to be good, so a usage error never depends on
# Inkscape being installed.
find_inkscape() {
  if [ -n "${INKSCAPE:-}" ]; then
    command -v "$INKSCAPE" >/dev/null 2>&1 || die "INKSCAPE is set to '$INKSCAPE', which does not run"
  elif command -v inkscape >/dev/null 2>&1; then
    INKSCAPE=inkscape
  elif [ -x "/c/Program Files/Inkscape/bin/inkscape.exe" ]; then
    INKSCAPE="/c/Program Files/Inkscape/bin/inkscape.exe"
  else
    die "Inkscape not found; put it on PATH or set INKSCAPE to its path"
  fi
}

# Inkscape may be a native Windows program, so hand it drive-letter paths where there are any.
native() { (cd "$1" && { pwd -W 2>/dev/null || pwd; }); }

# render <svg> <png> <width> [background]   (no background: transparent)
# The old file is removed first, so a PNG that exists afterwards is this run's. A render counts
# only if Inkscape exits 0 and left a non-empty file; otherwise what Inkscape printed is shown.
render() {
  local bg=() log
  [ $# -ge 4 ] && bg=(--export-background="$4" --export-background-opacity=1)
  rm -f "$2"
  # ${bg[@]+...}: an empty array is an unbound variable under `set -u` before bash 4.4 (macOS ships 3.2).
  if ! log="$("$INKSCAPE" "$1" --export-type=png -w "$3" ${bg[@]+"${bg[@]}"} --export-filename="$2" 2>&1)" \
     || [ ! -s "$2" ]; then
    rm -f "$2"
    if [ -n "$log" ]; then echo "$log" >&2; fi
    die "render failed: $2"
  fi
}

case "${1:-}" in
  build)
    [ $# -eq 1 ] || die "build takes no arguments" 2
    command -v magick >/dev/null 2>&1 || die "ImageMagick (magick) not found"
    find_inkscape
    src="$(native "$here")"
    mkdir -p "$here/out"
    out="$(native "$here/out")"
    for s in 1024 512 256 64 48; do render "$src/caesar-salad.svg" "$out/caesar-salad-$s.png" "$s"; done
    for s in 32 24 16; do render "$src/caesar-salad-small.svg" "$out/caesar-salad-$s.png" "$s"; done
    magick "$out/caesar-salad-16.png" "$out/caesar-salad-24.png" "$out/caesar-salad-32.png" \
           "$out/caesar-salad-48.png" "$out/caesar-salad-64.png" "$out/caesar-salad-256.png" \
           "$out/caesar-salad.ico"
    # GitHub's social card is 1280x640; the mark sits centred on GitHub's dark page colour.
    render "$src/caesar-salad.svg" "$out/card-mark.png" 460
    magick -size 1280x640 "xc:#0d1117" "$out/card-mark.png" -gravity center -composite \
           "$out/social-preview.png"
    rm -f "$out/card-mark.png"
    echo "built $out"
    ;;
  look)
    shift
    [ $# -gt 0 ] || die "look: name at least one SVG" 2
    for svg in "$@"; do
      case "$svg" in *.svg) ;; *) die "look: not an .svg file: $svg" 2 ;; esac
      [ -f "$svg" ] || die "look: no such file: $svg"
    done
    find_inkscape
    for svg in "$@"; do
      dir="$(native "$(dirname "$svg")")"
      name="$(basename "$svg" .svg)"
      mkdir -p "$dir/out/look"
      render "$dir/$name.svg" "$dir/out/look/$name-512w.png" 512 '#ffffff'
      render "$dir/$name.svg" "$dir/out/look/$name-512d.png" 512 '#0d1117'
      for s in 64 32 16; do render "$dir/$name.svg" "$dir/out/look/$name-$s.png" "$s" '#ffffff'; done
      echo "rendered $name to $dir/out/look"
    done
    ;;
  *)
    die "usage: logo.sh build | logo.sh look <svg>..." 2
    ;;
esac
