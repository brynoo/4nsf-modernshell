#!/usr/bin/env python3
"""build_nav - turns an osmium GeoJSON-sequence export into ModernShell's own map file (.msm).

    osmium export -f geojsonseq -a type,id ...  ->  build_nav.py in.geojsonseq out.msm

Only the Python standard library. Coordinates are Web Mercator metres (EPSG:3857, sphere
R = 6378137), the same projection the shell uses to draw. Little-endian throughout.

File layout (format 3; format 2 = the same without addresses and places):

  header (96 bytes; the rest zero)
    char[4] "MSM1", u32 version = 2
    i32 min_x, min_y, max_x, max_y         bounding box, metres
    u32 tile_m                              tile edge, metres
    u32 tiles_x, tiles_y
    u32 off_tile_index                      (tiles_x * tiles_y) x {u32 offset, u32 size} of draw data
    u32 off_nodes, u32 node_count           node_count x {i32 x, i32 y, u32 first_edge}  (+1 sentinel)
    u32 off_edges, u32 edge_count           edge_count x {u32 to, u16 metres, u8 class, u8 flags, u32 info}
    u32 off_node_grid                       (tiles_x * tiles_y + 1) x u32 start, then u32 node ids
    u32 off_names, u32 name_count           strings: name_count x u32 offset (from off_names), then UTF-8 + 0
    u32 off_infos, u32 info_count           way info: info_count x {u32 name, ref, lanes_fwd, lanes_bwd,
                                            dest, dest_ref (string ids); u8 maxspeed_fwd, maxspeed_bwd, u16 0}
    u32 off_junctions, u32 junction_count   motorway exits: {u32 node, u32 ref, u32 name} sorted by node
    u32 off_addr, u32 addr_count            addresses: {u32 street, u32 house, u32 place (string ids), i32 x, i32 y}
                                            sorted by street; place = "postcode town"
    u32 off_places                          u32 count, then {u32 name, i32 x, i32 y, u32 kind}
                                            kind 1 city 2 town 3 village 4 suburb 5 hamlet

  draw data of one tile: features, each
    u8 class, u8 kind (0 line, 1 area), u16 parts, then per part: u16 points, points x {i16 dx, i16 dy}
    (metres from the tile's lower-left corner; a feature is stored in every tile its box touches)

  classes: 1 motorway 2 trunk 3 primary 4 secondary 5 tertiary 6 minor 7 service 8 link
           20 water area 21 river line 22 green area
  edge flags: bit 0 roundabout, bit 1 motorway-like (no turns announced at ramps),
              bit 2 against the way's drawing direction (use the *_bwd fields)
  maxspeed: km/h, 0 unknown, 255 no limit
  lanes: OSM turn:lanes as written, e.g. "left|through|through;right" (left to right)
"""
import json
import math
import struct
import sys

R = 6378137.0
TILE = 1000

ROAD = {
    "motorway": 1, "trunk": 2, "primary": 3, "secondary": 4, "tertiary": 5,
    "unclassified": 6, "residential": 6, "living_street": 6, "road": 6,
    "service": 7,
    "motorway_link": 8, "trunk_link": 8, "primary_link": 8, "secondary_link": 8, "tertiary_link": 8,
}
GREEN = {("leisure", "park"), ("landuse", "forest"), ("landuse", "grass"), ("landuse", "meadow"),
         ("landuse", "recreation_ground"), ("landuse", "cemetery"), ("natural", "wood")}


def merc(lon, lat):
    lat = max(-85.0, min(85.0, lat))
    return (int(round(R * math.radians(lon))),
            int(round(R * math.log(math.tan(math.pi / 4 + math.radians(lat) / 2)))))


def classify(p, gtype):
    hw = p.get("highway")
    if hw in ROAD and gtype == "LineString":
        return ROAD[hw], 0
    if gtype in ("Polygon", "MultiPolygon"):
        if p.get("natural") == "water" or "water" in p or p.get("waterway") == "riverbank":
            return 20, 1
        for k, v in GREEN:
            if p.get(k) == v:
                return 22, 1
        return None
    if gtype == "LineString" and p.get("waterway") in ("river", "canal"):
        return 21, 0
    return None


MARGIN = 30           # metres beyond the tile edge: strokes and anti-aliasing never show a seam


def clip_ring(ring, x0, y0, x1, y1):
    """Sutherland-Hodgman against a box; each ring alone (even-odd parity stays right in the box)."""
    def cut(pts, inside, inter):
        out = []
        for k in range(len(pts)):
            a, b = pts[k - 1], pts[k]
            if inside(b):
                if not inside(a):
                    out.append(inter(a, b))
                out.append(b)
            elif inside(a):
                out.append(inter(a, b))
        return out

    def ix(a, b, x):
        t = (x - a[0]) / (b[0] - a[0])
        return (int(round(x)), int(round(a[1] + t * (b[1] - a[1]))))

    def iy(a, b, y):
        t = (y - a[1]) / (b[1] - a[1])
        return (int(round(a[0] + t * (b[0] - a[0]))), int(round(y)))

    pts = ring[:-1] if len(ring) > 1 and ring[0] == ring[-1] else ring
    pts = cut(pts, lambda p: p[0] >= x0, lambda a, b: ix(a, b, x0))
    if pts: pts = cut(pts, lambda p: p[0] <= x1, lambda a, b: ix(a, b, x1))
    if pts: pts = cut(pts, lambda p: p[1] >= y0, lambda a, b: iy(a, b, y0))
    if pts: pts = cut(pts, lambda p: p[1] <= y1, lambda a, b: iy(a, b, y1))
    return pts if len(pts) >= 3 else []


def clip_line(pts, x0, y0, x1, y1):
    """Liang-Barsky per segment; returns the pieces inside the box."""
    pieces, cur = [], []
    for a, b in zip(pts, pts[1:]):
        dx, dy = b[0] - a[0], b[1] - a[1]
        t0, t1, ok = 0.0, 1.0, True
        for p, q in ((-dx, a[0] - x0), (dx, x1 - a[0]), (-dy, a[1] - y0), (dy, y1 - a[1])):
            if p == 0:
                if q < 0: ok = False
            else:
                t = q / p
                if p < 0: t0 = max(t0, t)
                else: t1 = min(t1, t)
        if not ok or t0 > t1:
            if len(cur) > 1: pieces.append(cur)
            cur = []
            continue
        pa = (int(round(a[0] + t0 * dx)), int(round(a[1] + t0 * dy)))
        pb = (int(round(a[0] + t1 * dx)), int(round(a[1] + t1 * dy)))
        if not cur or cur[-1] != pa:
            if len(cur) > 1: pieces.append(cur)
            cur = [pa]
        cur.append(pb)
        if t1 < 1.0:
            pieces.append(cur); cur = []
    if len(cur) > 1: pieces.append(cur)
    return pieces


def maxspeed(v):
    if not v:
        return 0
    v = v.strip().lower()
    table = {"none": 255, "de:motorway": 255, "de:urban": 50, "de:rural": 100, "walk": 7,
             "de:living_street": 7, "de:zone30": 30, "de:zone:30": 30, "de:zone20": 20, "de:zone:20": 20,
             "de:bicycle_road": 30}
    if v in table:
        return table[v]
    num = v.split()[0].split(";")[0]
    try:
        k = int(float(num))
        if "mph" in v:
            k = int(k * 1.609)
        return max(1, min(254, k))
    except ValueError:
        return 0


PLACE = {"city": 1, "town": 2, "village": 3, "suburb": 4, "hamlet": 5}


def centre(g):
    if g["type"] == "Point":
        return g["coordinates"]
    ring = g["coordinates"][0] if g["type"] == "Polygon" else \
        g["coordinates"][0][0] if g["type"] == "MultiPolygon" else g["coordinates"]
    return [sum(c[0] for c in ring) / len(ring), sum(c[1] for c in ring) / len(ring)]


def main(src, dst):
    junctions = []        # ((x, y), ref, name)
    addrs = []            # (street, house, place, (x, y))
    places = []           # (name, kind, (x, y))
    feats = []            # (class, kind, [parts of [(x, y)]])
    ways = []             # (class, oneway, roundabout, name, [(x, y)])
    for line in open(src, encoding="utf-8"):
        line = line.strip().lstrip("\x1e")
        if not line:
            continue
        f = json.loads(line)
        g, p = f["geometry"], f["properties"]
        if p.get("addr:housenumber") and (p.get("addr:street") or p.get("addr:place")):
            town = p.get("addr:city") or p.get("addr:place") or ""
            pc = p.get("addr:postcode") or ""
            addrs.append((p.get("addr:street") or p.get("addr:place"), p["addr:housenumber"],
                          (pc + " " + town).strip(), merc(*centre(g))))
        if p.get("place") in PLACE and p.get("name"):
            places.append((p["name"], PLACE[p["place"]], merc(*centre(g))))
        if g["type"] == "Point":
            if p.get("highway") == "motorway_junction" and (p.get("ref") or p.get("name")):
                junctions.append((merc(*g["coordinates"]), p.get("ref") or "", p.get("name") or ""))
            continue
        c = classify(p, g["type"])
        if not c:
            continue
        cls, kind = c
        if g["type"] == "LineString":
            parts = [[merc(*pt) for pt in g["coordinates"]]]
        elif g["type"] == "Polygon":
            parts = [[merc(*pt) for pt in ring] for ring in g["coordinates"]]
        else:
            parts = [[merc(*pt) for pt in ring] for poly in g["coordinates"] for ring in poly]
        feats.append((cls, kind, parts))
        if cls <= 8:
            ow = p.get("oneway", "")
            rb = p.get("junction") == "roundabout"
            oneway = 1 if ow in ("yes", "1", "true") or rb or p.get("highway") in ("motorway", "motorway_link") else \
                -1 if ow == "-1" else 0
            name = p.get("name") or ""
            ref = (p.get("ref") or "").replace(";", " / ")
            ms = maxspeed(p.get("maxspeed"))
            lf = p.get("turn:lanes:forward") or (p.get("turn:lanes") if oneway == 1 else "") or ""
            lb = p.get("turn:lanes:backward") or (p.get("turn:lanes") if oneway == -1 else "") or ""
            info = (name, ref, lf, lb,
                    p.get("destination") or p.get("destination:forward") or "",
                    p.get("destination:ref") or p.get("destination:ref:forward") or "",
                    maxspeed(p.get("maxspeed:forward")) or ms, maxspeed(p.get("maxspeed:backward")) or ms)
            ways.append((cls, oneway, rb, info, parts[0]))

    xs = [x for _, _, parts in feats for part in parts for x, _ in part]
    ys = [y for _, _, parts in feats for part in parts for _, y in part]
    min_x, min_y = min(xs) // TILE * TILE, min(ys) // TILE * TILE
    max_x, max_y = max(xs), max(ys)
    tx = (max_x - min_x) // TILE + 1
    ty = (max_y - min_y) // TILE + 1

    # ---- draw data per tile
    tiles = [bytearray() for _ in range(tx * ty)]
    skipped = 0
    for cls, kind, parts in feats:
        allp = [pt for part in parts for pt in part]
        bx0 = (min(x for x, _ in allp) - min_x) // TILE
        bx1 = (max(x for x, _ in allp) - min_x) // TILE
        by0 = (min(y for _, y in allp) - min_y) // TILE
        by1 = (max(y for _, y in allp) - min_y) // TILE
        for j in range(by0, by1 + 1):
            for i in range(bx0, bx1 + 1):
                ox, oy = min_x + i * TILE, min_y + j * TILE
                box = (ox - MARGIN, oy - MARGIN, ox + TILE + MARGIN, oy + TILE + MARGIN)
                if kind == 1:
                    cut = [r for r in (clip_ring(part, *box) for part in parts) if r]
                else:
                    cut = [piece for part in parts for piece in clip_line(part, *box)]
                if not cut:
                    continue
                rel = [[(x - ox, y - oy) for x, y in part] for part in cut]
                b = tiles[j * tx + i]
                for k0 in range(0, len(rel), 65535):
                    chunk = rel[k0:k0 + 65535]
                    b += struct.pack("<BBH", cls, kind, len(chunk))
                    for part in chunk:
                        b += struct.pack("<H", len(part))
                        b += b"".join(struct.pack("<hh", x, y) for x, y in part)

    # ---- road graph: one node per distinct way vertex
    node_id, nodes = {}, []
    adj = []
    names, name_id = [""], {"": 0}
    infos, info_id = [], {}

    def sid(text):
        if text not in name_id:
            name_id[text] = len(names)
            names.append(text)
        return name_id[text]

    for cls, oneway, rb, info, pts in ways:
        if info not in info_id:
            info_id[info] = len(infos)
            infos.append(info)
        nid = info_id[info]
        ids = []
        for pt in pts:
            if pt not in node_id:
                node_id[pt] = len(nodes)
                nodes.append(pt)
                adj.append([])
            ids.append(node_id[pt])
        for a, b in zip(ids, ids[1:]):
            if a == b:
                continue
            (x0, y0), (x1, y1) = nodes[a], nodes[b]
            lat = math.degrees(2 * math.atan(math.exp((y0 + y1) / 2 / R)) - math.pi / 2)
            m = max(1, min(65535, int(round(math.hypot(x1 - x0, y1 - y0) * math.cos(math.radians(lat))))))
            flags = (1 if rb else 0) | (2 if cls in (1, 2, 8) else 0)
            if oneway >= 0:
                adj[a].append((b, m, cls, flags, nid))
            if oneway <= 0:
                adj[b].append((a, m, cls, flags | 4, nid))

    # nodes in tile order (and by position inside a tile): a route search and a tile's nodes then
    # touch neighbouring parts of the file, which matters when the unit pages the file in
    def cell(k):
        x, y = nodes[k]
        return ((y - min_y) // TILE, (x - min_x) // TILE, y // 100, x)
    order = sorted(range(len(nodes)), key=cell)
    new_id = [0] * len(nodes)
    for k, old in enumerate(order):
        new_id[old] = k
    nodes = [nodes[old] for old in order]
    adj = [[(new_id[b],) + e[1:] for e in adj[old] for b in (e[0],)] for old in order]
    node_id = {pt: new_id[k] for pt, k in node_id.items()}

    node_bytes, edge_bytes = bytearray(), bytearray()
    first = 0
    for (x, y), out in zip(nodes, adj):
        node_bytes += struct.pack("<iiI", x, y, first)
        for e in out:
            edge_bytes += struct.pack("<IHBBI", *e)
        first += len(out)
    node_bytes += struct.pack("<iiI", 0, 0, first)      # sentinel: end of the last node's edges

    grid = [[] for _ in range(tx * ty)]
    for k, (x, y) in enumerate(nodes):
        grid[((y - min_y) // TILE) * tx + (x - min_x) // TILE].append(k)
    grid_bytes = bytearray()
    start = 0
    for cell in grid:
        grid_bytes += struct.pack("<I", start)
        start += len(cell)
    grid_bytes += struct.pack("<I", start)
    for cell in grid:
        grid_bytes += b"".join(struct.pack("<I", k) for k in cell)

    info_bytes = bytearray()
    for name, ref, lf, lb, dest, dref, mf, mb in infos:
        info_bytes += struct.pack("<IIIIIIBBH", sid(name), sid(ref), sid(lf), sid(lb), sid(dest), sid(dref), mf, mb, 0)
    junc = sorted((node_id[pt], sid(ref), sid(name)) for pt, ref, name in junctions if pt in node_id)
    junc_bytes = b"".join(struct.pack("<III", *j) for j in junc)
    addr_rows = sorted((sid(st), sid(h), sid(pl), x, y) for st, h, pl, (x, y) in addrs)
    addr_bytes = b"".join(struct.pack("<IIIii", *a) for a in addr_rows)
    place_bytes = struct.pack("<I", len(places)) + b"".join(
        struct.pack("<IiiI", sid(n), x, y, k) for n, k, (x, y) in places)

    name_blob = bytearray()
    offs = []
    base = 4 * len(names)
    for n in names:
        offs.append(base + len(name_blob))
        name_blob += n.encode("utf-8") + b"\0"
    names_bytes = b"".join(struct.pack("<I", o) for o in offs) + name_blob

    # ---- write
    out = bytearray(96)
    index = bytearray()
    blob = bytearray()
    data_start = 96 + 8 * tx * ty
    for t in tiles:
        index += struct.pack("<II", data_start + len(blob), len(t))
        blob += t
    out += index + blob
    while len(out) % 4:
        out += b"\0"
    off_nodes = len(out); out += node_bytes
    off_edges = len(out); out += edge_bytes
    off_grid = len(out); out += grid_bytes
    off_names = len(out); out += names_bytes
    while len(out) % 4:
        out += b"\0"
    off_infos = len(out); out += info_bytes
    off_junc = len(out); out += junc_bytes
    off_addr = len(out); out += addr_bytes
    off_places = len(out); out += place_bytes
    struct.pack_into("<4sIiiiiIIIIIIIIIIIIIIIIII", out, 0, b"MSM1", 3, min_x, min_y, max_x, max_y, TILE, tx, ty,
                     96, off_nodes, len(nodes), off_edges, len(edge_bytes) // 12, off_grid, off_names, len(names),
                     off_infos, len(infos), off_junc, len(junc), off_addr, len(addr_rows), off_places)
    open(dst, "wb").write(out)
    print("%s: %d bytes, %dx%d tiles, %d features, %d nodes, %d edges, %d strings, %d way infos, %d exits, "
          "%d addresses, %d places"
          % (dst, len(out), tx, ty, len(feats), len(nodes), len(edge_bytes) // 12, len(names), len(infos), len(junc),
             len(addr_rows), len(places)))


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
