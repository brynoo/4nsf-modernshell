"""Fixed speed cameras (OSM highway=speed_camera nodes, osmium geojsonseq on stdin) -> blitzer.bin

blitzer.bin, little endian:
  "BLZ1", u32 count,
  count x { i32 lat * 1e6, i32 lon * 1e6, u16 maxspeed km/h (0 = unknown), i16 direction deg (-1 = any) }
  sorted by latitude, so the shell finds the cameras near a position with a binary search.

The shell announces them only when the driver switched the warning on (default off: in Germany
§ 23 Abs. 1c StVO forbids drivers to use speed-camera warnings while driving).
usage: cat *-cam.geojsonseq | python3 -I pack_cameras.py blitzer.bin
"""
import json, re, struct, sys


def num(v):
    m = re.match(r"\s*(\d+)", v or "")
    return int(m.group(1)) if m else 0


def direction(v):
    v = (v or "").strip().lower()
    if not v:
        return -1
    if v.isdigit():
        return int(v) % 360
    names = {"n": 0, "ne": 45, "e": 90, "se": 135, "s": 180, "sw": 225, "w": 270, "nw": 315}
    return names.get(v, -1)          # "forward", "both", ...: no fixed bearing


def main():
    out = []
    seen = set()
    for line in sys.stdin:
        line = line.strip().lstrip("\x1e")
        if not line:
            continue
        f = json.loads(line)
        g = f.get("geometry") or {}
        if g.get("type") != "Point":
            continue
        lon, lat = g["coordinates"]
        p = f.get("properties") or {}
        key = (round(lat, 5), round(lon, 5))
        if key in seen:              # states overlap at their borders
            continue
        seen.add(key)
        out.append((int(round(lat * 1e6)), int(round(lon * 1e6)), num(p.get("maxspeed")),
                    direction(p.get("direction") or p.get("camera:direction"))))
    out.sort()
    with open(sys.argv[1], "wb") as fh:
        fh.write(b"BLZ1" + struct.pack("<I", len(out)))
        for la, lo, ms, d in out:
            fh.write(struct.pack("<iiHh", la, lo, min(ms, 65535), d))
    print(f"{sys.argv[1]}: {len(out)} cameras", file=sys.stderr)


if __name__ == "__main__":
    main()
