#!/bin/sh
# build_germany.sh - all of Germany as one packed map (karte.msz) plus the fixed speed cameras
# (blitzer.bin), one Geofabrik state at a time.
#   map/build_germany.sh build/de-work build/deutschland.msm
#
# Phase 1, per state, resumable: download (continues a broken download, MD5 checked) -> osmium
#   filter -> keep only the filtered file (<state>-f.osm.pbf) and the speed cameras
#   (<state>-cam.geojsonseq); the full download is deleted. A state that already has its
#   filtered file is skipped, so after a failure the script is simply started again.
# Phase 2, only when all states are there: export everything into build_nav, pack, cameras.
# Disk: the largest download (Bayern, about 800 MB) plus the filtered files.
set -e
set -o pipefail
WORK=$(cd "$1" && pwd); OUT=$2
HERE=$(cd "$(dirname "$0")/.." && pwd)
STATES="baden-wuerttemberg bayern berlin brandenburg bremen hamburg hessen mecklenburg-vorpommern niedersachsen
        nordrhein-westfalen rheinland-pfalz saarland sachsen sachsen-anhalt schleswig-holstein thueringen"
FILTER='w/highway=motorway,trunk,primary,secondary,tertiary,unclassified,residential,living_street,road,service,motorway_link,trunk_link,primary_link,secondary_link,tertiary_link nwr/natural=water,wood nwr/water nwr/waterway=river,canal,riverbank nwr/leisure=park nwr/landuse=forest,grass,meadow,recreation_ground,cemetery n/highway=motorway_junction nwr/addr:housenumber nwr/place=city,town,village,suburb,hamlet'
CAMERAS='n/highway=speed_camera'

free_gb() { df -g "$WORK" | awk 'NR==2 {print $4}'; }
need_space() {   # $1 GB: stop the whole build instead of filling the Mac's disk (2026-12-11: it did)
  if [ "$(free_gb)" -lt "$1" ]; then
    echo "STOP: only $(free_gb) GB free on the Mac, need $1 GB. Free space, then start again (it resumes)." >&2
    exit 3
  fi
}

fetch() {   # $1 state: download until the MD5 fits (up to 20 attempts, continuing where it broke)
  need_space 4
  s=$1; url=https://download.geofabrik.de/europe/germany/$s-latest.osm.pbf
  want=$(curl -sSfL --proto-redir =https --retry 5 "$url.md5" | cut -d' ' -f1)
  for try in $(seq 1 20); do
    curl -sSfL --proto-redir =https --retry 5 --retry-delay 10 -C - -o "$WORK/$s.osm.pbf" "$url" || true
    have=$(md5 -q "$WORK/$s.osm.pbf" 2>/dev/null || echo none)
    [ "$want" = "$have" ] && return 0
    size=$(stat -f %z "$WORK/$s.osm.pbf" 2>/dev/null || echo 0)
    echo "   $s: attempt $try, $((size / 1048576)) MB so far, continuing" >&2
    # a finished file with the wrong sum (new upload at Geofabrik): start over
    curl -sSfIL --proto-redir =https "$url" | grep -qi "content-length: $size" && rm -f "$WORK/$s.osm.pbf"
    sleep 20
  done
  echo "download of $s failed" >&2; exit 1
}

for s in $STATES; do
  [ -f "$WORK/$s-f.osm.pbf" ] && { echo "== $s: already filtered" >&2; continue; }
  local_copy="$HERE/vendor/4nsf-devkit/apps/navit/maps/src/europe_germany_$s.osm.pbf"
  if [ -f "$local_copy" ]; then
    echo "== $s: local copy $(date +%H:%M)" >&2
    cp "$local_copy" "$WORK/$s.osm.pbf"
  else
    echo "== $s: download $(date +%H:%M)" >&2
    fetch "$s"
  fi
  echo "== $s: $(du -h "$WORK/$s.osm.pbf" | cut -f1), filter $(date +%H:%M)" >&2
  docker run --rm --log-driver none -v "$WORK":/w 4nsf-sdk sh -c \
    "osmium tags-filter -O -o /w/$s-cam.osm.pbf /w/$s.osm.pbf $CAMERAS >&2 && \
     osmium export -O -f geojsonseq -o /w/$s-cam.geojsonseq /w/$s-cam.osm.pbf && rm /w/$s-cam.osm.pbf && \
     osmium tags-filter -O -o /w/$s-f.tmp.pbf /w/$s.osm.pbf $FILTER >&2 && \
     mv /w/$s-f.tmp.pbf /w/$s-f.osm.pbf && rm /w/$s.osm.pbf"
done

need_space 6
echo "== all states filtered, build $(date +%H:%M)" >&2
# watcher: phase 2 writes GB of temporary data (and Docker's VM disk on the Mac only grows):
# below 2 GB free it stops build_nav instead of letting the Mac run full (2026-12-11: it did)
( while sleep 20; do
    if [ "$(free_gb)" -lt 2 ]; then
      echo "STOP: less than 2 GB free on the Mac during the build, build_nav stopped." >&2
      pkill -f "$HERE/build/build_nav" ; exit 0
    fi
  done ) &
WATCH=$!
trap 'kill $WATCH 2>/dev/null' EXIT
for s in $STATES; do
  docker run --rm --log-driver none -v "$WORK":/w 4nsf-sdk osmium export -O -f geojsonseq -a type,id -o - /w/$s-f.osm.pbf
done | "$HERE/build/build_nav" "$OUT" "$WORK"
echo "== pack $(date +%H:%M)" >&2
python3 -I "$HERE/map/pack_map.py" "$OUT" "${OUT%.msm}.msz"
rm -f "$OUT"
cat "$WORK"/*-cam.geojsonseq | python3 -I "$HERE/map/pack_cameras.py" "$(dirname "$OUT")/blitzer.bin"
echo "== done $(date +%H:%M)" >&2
