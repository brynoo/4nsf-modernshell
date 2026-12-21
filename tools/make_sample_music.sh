#!/bin/sh
# Builds a small fake music library for the Mac preview: short sine-tone MP3s with ID3 tags
# and generated cover art. Names are invented. Usage: tools/make_sample_music.sh <out dir>
set -e
OUT=${1:-build/sample-music}
rm -rf "$OUT"; mkdir -p "$OUT"
album() { # dir artist album colour1 colour2 tracks...
  dir="$OUT/$1"; artist="$2"; alb="$3"; c0="$4"; c1="$5"; shift 5
  mkdir -p "$dir"
  ffmpeg -loglevel error -f lavfi -i "gradients=s=320x320:c0=$c0:c1=$c1:x0=0:y0=0:x1=320:y1=320:nb_colors=2" -frames:v 1 -y "$dir/cover.jpg"
  n=1
  for t in "$@"; do
    ffmpeg -loglevel error -f lavfi -i "sine=frequency=$((220 + n * 55)):duration=3" -i "$dir/cover.jpg" \
      -map 0:a -map 1:v -c:a libmp3lame -b:a 96k -c:v copy -id3v2_version 3 \
      -metadata title="$t" -metadata artist="$artist" -metadata album="$alb" -metadata track="$n" \
      -metadata:s:v comment="Cover (front)" -y "$dir/$(printf %02d $n) $t.mp3"
    n=$((n + 1))
  done
  rm "$dir/cover.jpg"
}
album "Nordlicht/Polarnacht" "Nordlicht" "Polarnacht" 0x1E3A8A 0x22D3EE "Aurora" "Kalte Sterne" "Eismeer" "Heimweg"
album "Mira Sand/Sommer in Lissabon" "Mira Sand" "Sommer in Lissabon" 0xF97316 0xFDE047 "Alfama" "Strandbar" "Tejo bei Nacht"
album "Die Fernfahrer/Autobahn 9" "Die Fernfahrer" "Autobahn 9" 0x111827 0xEF4444 "Ausfahrt" "Rastplatz" "Linke Spur" "Tankstelle um vier" "Ziel erreicht"
album "Lumen/Glas" "Lumen" "Glas" 0x7C3AED 0xF472B6 "Prisma" "Facetten"
album "Kaffeehaus Quartett/Melange" "Kaffeehaus Quartett" "Melange" 0x78350F 0xD6A770 "Einspänner" "Verlängerter" "Kleiner Brauner"
mkdir -p "$OUT/Unsortiert"
ffmpeg -loglevel error -f lavfi -i "sine=frequency=500:duration=3" -c:a libmp3lame -b:a 96k -y "$OUT/Unsortiert/Sprachmemo 2024.mp3"
echo "$OUT"
