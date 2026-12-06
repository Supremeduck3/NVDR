#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# scripts/analysis/lossless_bench.sh <image.ppm|png>...
#
# NVDR's exact coding (--lossless: the lossless container 21, or the
# palette's 20 when smaller) against PNG (ffmpeg, level 9, mixed filters),
# WebP lossless (libwebp, method 6) and JPEG XL lossless (libjxl, effort 7),
# bytes per image, NVDR's checked exact by decoding it back.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d)
for f in "$@"; do
    b=$(basename "${f%.*}")
    ffmpeg -loglevel error -y -i "$f" -pix_fmt rgb24 "$out/$b.ppm"
    ffmpeg -loglevel error -y -i "$out/$b.ppm" -compression_level 9 -pred mixed "$out/$b.png"
    ffmpeg -loglevel error -y -i "$out/$b.ppm" -c:v libwebp -lossless 1 -compression_level 6 -quality 100 "$out/$b.webp"
    ffmpeg -loglevel error -y -i "$out/$b.ppm" -c:v libjxl -distance 0 -effort 7 "$out/$b.jxl"
    "$root/nvdr_encode" "$out/$b.ppm" "$out/$b.nvdr" --lossless --quiet
    "$root/nvdr_decode" "$out/$b.nvdr" "$out/$b.back.ppm" >/dev/null 2>&1
    exact=$(cmp -s "$out/$b.ppm" "$out/$b.back.ppm" && echo exact || echo DIFFERS)
    printf "%-24s PNG %8d  WebP %8d  JXL %8d  NVDR %8d (container %d, %s)\n" "$b" \
        $(stat -c %s "$out/$b.png") $(stat -c %s "$out/$b.webp") $(stat -c %s "$out/$b.jxl") \
        $(stat -c %s "$out/$b.nvdr") $(od -An -tu1 -j4 -N1 "$out/$b.nvdr") "$exact"
done
rm -rf "$out"
