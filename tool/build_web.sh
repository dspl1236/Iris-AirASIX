#!/bin/bash
# Build both targets and stage the web flasher's firmware + manifest in web/.
# Run in WSL from the repo root:   tool/build_web.sh            (build, then stage)
#                                   tool/build_web.sh --no-build (stage the last builds)
#
# Each image is published as its three parts at their own offsets, NOT as one
# merged file: a merged image fills the gap between the partition table and the
# app with 0xFF, and that gap is the NVS partition (saved networks, settings,
# login). Part-wise flashing leaves NVS alone, so a web update keeps the setup.
set -euo pipefail
cd "$(dirname "$0")/.."
REPO=$PWD
. ~/esp/esp-idf/export.sh >/dev/null 2>&1

S3=~/iris-s3
CL=~/iris-build
if [ "${1:-}" != "--no-build" ]; then
    idf.py -B "$S3" -D SDKCONFIG="$HOME/iris-s3.sdkconfig" -D IDF_TARGET=esp32s3 build | grep -E "error:|binary size" || true
    idf.py -B "$CL" build | grep -E "error:|binary size" || true
fi

VER=$(sed -n 's/^#define IRIS_VERSION "\(.*\)"/\1/p' main/util.h)
OUT=$REPO/web/firmware
rm -rf "$OUT"
mkdir -p "$OUT"

parts_json() {   # <build dir> <chip tag>: copy the parts, print the JSON parts list
    local dir=$1 tag=$2 first=1
    printf '['
    # flash_args: one "--flash_*" line, then "<offset> <file>" lines
    while read -r off file; do
        case $off in 0x*) ;; *) continue ;; esac
        local name="iris-$tag-$(basename "$file")"
        cp "$dir/$file" "$OUT/$name"
        [ $first = 1 ] || printf ','
        first=0
        # ?v=<content hash>: pages.hausofdub.com sits behind Cloudflare, which
        # caches .bin by URL; a new build must get new URLs or the installer
        # can be handed last release's image. (manifest.json itself isn't cached.)
        local v; v=$(sha256sum "$OUT/$name" | cut -c1-12)
        printf '{"path":"firmware/%s?v=%s","offset":%d}' "$name" "$v" "$off"
    done < "$dir/flash_args"
    printf ']'
}

S3_PARTS=$(parts_json "$S3" esp32s3)
CL_PARTS=$(parts_json "$CL" esp32)

cat > "$REPO/web/manifest.json" <<EOF
{
  "name": "Iris-AirASIX",
  "version": "$VER",
  "new_install_prompt_erase": true,
  "builds": [
    { "chipFamily": "ESP32-S3", "parts": $S3_PARTS },
    { "chipFamily": "ESP32", "parts": $CL_PARTS }
  ]
}
EOF
echo "staged Iris $VER:"
ls -l "$OUT" | awk 'NR>1{print "  "$5"\t"$9}'
