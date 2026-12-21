"""Navigation prompts with Gemini TTS: record batches of sentences, cut them at the pauses.

usage: python3 -I make_voice.py KEYFILE OUTDIR [--voice Kore] [--batch 45] [--max 6] [--only ID,ID | --new]
       python3 -I make_voice.py --blocks                    print the 12 text blocks to record by hand
       python3 -I make_voice.py --blocks new                the set of 2026-12-21, for one voice (N1, N2 ...)
       python3 -I make_voice.py --cut OUTDIR BLOCK FILE      cut your own recording of block 1..12
                                                            (or a half: 9a = sentences 1-8, 9b = 9-15)
                                                            (any audio format ffmpeg reads)

Free quota: at most --max requests per run, no automatic retries; prompts already in OUTDIR
are skipped, so a run that stopped can simply be started again later.

Each batch is one request: the sentences one per line, with the instruction to pause clearly
after each. The answer (24 kHz 16-bit mono PCM) is cut where the level stays low for at least
MIN_GAP_MS. If the number of pieces does not match the number of sentences, that batch is
recorded again sentence by sentence. Output: OUTDIR/<id>.mp3 (22.05 kHz mono, for the shell's
Helix decoder), OUTDIR/raw/batchNN.wav (as recorded), OUTDIR/alle.mp3 (everything in a row).

The key is read from KEYFILE and sent only to generativelanguage.googleapis.com.
"""
import base64, json, os, struct, subprocess, sys, time, urllib.request, urllib.error

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from phrases import phrases, RECORD

MODEL = "gemini-3.8-flash-lite-tts"
URL = f"https://generativelanguage.googleapis.com/v1beta/models/{MODEL}:generateContent"
RATE = 24000
FRAME = RATE // 100            # 10 ms
MIN_GAP_MS = 450
PAD_MS = 60
MAX_REQUESTS = 15

# Only the plain sentences: any instruction in the text is read aloud too (tried 2026-12-11).
# A blank line between sentences gives a pause of 0.6-0.8 s, enough to cut.


REQUESTS = 0


class Quota(Exception):
    pass


def tts(key, text, voice):
    """One request, no automatic retry (free quota): errors stop the run, done prompts are kept."""
    global REQUESTS
    body = {
        "contents": [{"parts": [{"text": text}]}],
        "generationConfig": {
            "responseModalities": ["AUDIO"],
            "speechConfig": {"voiceConfig": {"prebuiltVoiceConfig": {"voiceName": voice}}},
        },
    }
    if REQUESTS >= MAX_REQUESTS:
        raise Quota(f"request budget of {MAX_REQUESTS} used up")
    REQUESTS += 1
    req = urllib.request.Request(URL, data=json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json", "x-goog-api-key": key})
    try:
        with urllib.request.urlopen(req, timeout=180) as r:
            ans = json.load(r)
    except urllib.error.HTTPError as e:
        raise Quota(f"HTTP {e.code}: {e.read().decode(errors='replace')[:300]}")
    for part in ans["candidates"][0]["content"]["parts"]:
        if "inlineData" in part:
            return base64.b64decode(part["inlineData"]["data"])
    raise Quota("no audio in answer: " + json.dumps(ans)[:300])


def samples(pcm):
    return struct.unpack(f"<{len(pcm) // 2}h", pcm[: len(pcm) // 2 * 2])


def cut(pcm, min_gap=MIN_GAP_MS):
    """-> list of (start, end) sample ranges of speech, split at pauses >= MIN_GAP_MS."""
    s = samples(pcm)
    nf = len(s) // FRAME
    rms = []
    for f in range(nf):
        seg = s[f * FRAME:(f + 1) * FRAME]
        rms.append((sum(v * v for v in seg) / FRAME) ** 0.5)
    if not rms:
        return []
    peak = sorted(rms)[int(len(rms) * 0.95)] or 1
    thr = max(peak * 0.04, 60)
    loud = [r > thr for r in rms]
    runs, f = [], 0
    while f < nf:
        if loud[f]:
            g = f
            while g < nf and loud[g]:
                g += 1
            runs.append([f, g]); f = g
        else:
            f += 1
    merged = []
    for r in runs:                                    # join runs split by short gaps (inside a sentence)
        if merged and (r[0] - merged[-1][1]) * 10 < min_gap:
            merged[-1][1] = r[1]
        else:
            merged.append(r)
    # short bursts (a quiet first syllable like "Die", "Jetzt") belong to the neighbour within
    # MIN_GAP_MS; only isolated ones are clicks or breaths
    k = 0
    while k < len(merged):
        r = merged[k]
        if (r[1] - r[0]) * 10 < 150:
            gp = (r[0] - merged[k - 1][1]) * 10 if k > 0 else 1e9
            gn = (merged[k + 1][0] - r[1]) * 10 if k + 1 < len(merged) else 1e9
            if min(gp, gn) < MIN_GAP_MS:
                if gn <= gp:
                    merged[k + 1][0] = r[0]
                else:
                    merged[k - 1][1] = r[1]
            del merged[k]
            continue
        k += 1
    pad = PAD_MS // 10
    return [(max(0, a - pad) * FRAME, min(nf, b + pad) * FRAME) for a, b in merged]


def plausible(text, secs):
    """German speech: about 10-22 characters per second."""
    return len(text) / 22 <= secs <= len(text) / 9 + 0.6


def write_wav(path, pcm):
    with open(path, "wb") as f:
        f.write(b"RIFF" + struct.pack("<I", 36 + len(pcm)) + b"WAVEfmt " +
                struct.pack("<IHHIIHH", 16, 1, 1, RATE, RATE * 2, 2, 16) + b"data" + struct.pack("<I", len(pcm)) + pcm)


def to_mp3(wav, mp3):
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-i", wav, "-af",
                    "afade=t=in:d=0.01,areverse,afade=t=in:d=0.03,areverse,loudnorm=I=-16:TP=-1.5",
                    "-ar", "22050", "-ac", "1", "-b:a", "48k", mp3], check=True)


def save_piece(out, pid, pcm):
    wav = os.path.join(out, "raw", pid + ".wav")
    write_wav(wav, pcm)
    to_mp3(wav, os.path.join(out, pid + ".mp3"))


def record(key, voice, out, part, tag):
    """One request for a batch; saves the pieces only if count and lengths fit. -> number saved."""
    text = "\n\n".join(t for _, t in part)
    print(f"request {tag}: {len(part)} sentences ...", flush=True)
    pcm = tts(key, text, voice)
    write_wav(os.path.join(out, "raw", f"req{tag}.wav"), pcm)
    pieces = cut_to(pcm, part)
    if len(pieces) != len(part):
        print(f"  {len(pieces)} pieces for {len(part)} sentences: skipped", flush=True)
        return 0
    bad = [pid for (pid, t), (s, e) in zip(part, pieces) if not plausible(t, (e - s) / RATE)]
    if bad:
        print(f"  lengths do not fit ({', '.join(bad)}): skipped", flush=True)
        return 0
    for (pid, _), (s, e) in zip(part, pieces):
        save_piece(out, pid, pcm[s * 2:e * 2])
    return len(part)


BLOCK = 15                     # sentences per hand-made recording: 180 prompts = 12 blocks
API_BATCH = 45                 # sentences per API request: 4 requests (free quota about 10 a day)


def blocks():
    p = phrases()
    return [p[b:b + BLOCK] for b in range(0, len(p), BLOCK)]


def new_blocks():
    """The set with one voice (phrases.py RECORD): blocks N1, N2 ... of 16 sentences."""
    text = dict(phrases())
    p = [(i, text[i]) for i in RECORD]
    return [p[b:b + 16] for b in range(0, len(p), 16)]


def print_blocks(new=False):
    for n, part in ([(f"N{k}", b) for k, b in enumerate(new_blocks(), 1)] if new else enumerate(blocks(), 1)):
        print(f"===== Block {n} ({len(part)} Saetze) =====\n")
        print("\n\n".join(t for _, t in part))
        print()


def cut_to(pcm, part):
    """Cut at every pause, then join neighbouring pieces into exactly len(part) sentences so that
    each sentence's length fits its text best (a sentence like "Route berechnet. Gute Fahrt!"
    has a pause inside and must not shift the following ones). -> list of (start, end)."""
    fine = cut(pcm, 160)                               # every pause; the matching below joins them
    n, k = len(fine), len(part)
    if n < k:
        return fine
    chars = [len(t) for _, t in part]
    speech = sum(e - s for s, e in fine) / RATE
    rate = sum(chars) / speech                         # characters per second of this speaker
    import math
    INF = float("inf")
    # best[i][j]: cost of placing the first i sentences on the first j pieces
    best = [[INF] * (n + 1) for _ in range(k + 1)]
    back = [[0] * (n + 1) for _ in range(k + 1)]
    best[0][0] = 0.0
    for i in range(1, k + 1):
        want = chars[i - 1] / rate
        for j in range(i, n - (k - i) + 1):
            for h in range(i - 1, j):
                if best[i - 1][h] == INF:
                    continue
                dur = (fine[j - 1][1] - fine[h][0]) / RATE
                c = best[i - 1][h] + math.log(dur / want) ** 2
                if c < best[i][j]:
                    best[i][j], back[i][j] = c, h
    out, j = [], n
    for i in range(k, 0, -1):
        h = back[i][j]
        out.append((fine[h][0], fine[j - 1][1]))
        j = h
    return out[::-1]


def cut_own(out, n, path):
    """Cut a recording of block n (made by hand, e.g. in AI Studio) into the prompt files."""
    os.makedirs(os.path.join(out, "raw"), exist_ok=True)
    n = str(n)
    part = new_blocks()[int(n[1:]) - 1] if n[0] == "N" else blocks()[int(n.rstrip("ab")) - 1]
    if n.endswith("a"):                         # half blocks when a whole one is too long
        part = part[:8]
    elif n.endswith("b"):
        part = part[8:]
    pcm = subprocess.run(["ffmpeg", "-loglevel", "error", "-i", path, "-f", "s16le", "-ac", "1",
                          "-ar", str(RATE), "-"], check=True, capture_output=True).stdout
    pieces = cut_to(pcm, part)
    print(f"block {n}: {len(pieces)} pieces found, {len(part)} sentences expected")
    if len(pieces) != len(part):
        for k, (s, e) in enumerate(pieces[:60]):
            print(f"  piece {k + 1}: {s / RATE:6.1f} - {e / RATE:6.1f} s")
        print("not saved: the count does not match (a sentence skipped, doubled or split?)")
        sys.exit(2)
    bad = [pid for (pid, t), (s, e) in zip(part, pieces) if not plausible(t, (e - s) / RATE)]
    for (pid, t), (s, e) in zip(part, pieces):
        save_piece(out, pid, pcm[s * 2:e * 2])
    print(f"saved {len(part)} prompts in {out}" + (f"; check by ear: {', '.join(bad)}" if bad else ""))


def main():
    a = sys.argv[1:]
    if a and a[0] == "--blocks":
        print_blocks("new" in a); return
    if a and a[0] == "--cut":
        cut_own(a[1], a[2], a[3]); return
    if len(a) < 2:
        print(__doc__); sys.exit(1)
    key = open(a[0]).read().strip()
    out = a[1]
    voice = a[a.index("--voice") + 1] if "--voice" in a else "Kore"
    batch = int(a[a.index("--batch") + 1]) if "--batch" in a else API_BATCH
    global MAX_REQUESTS
    MAX_REQUESTS = int(a[a.index("--max") + 1]) if "--max" in a else 6
    only = set(a[a.index("--only") + 1].split(",")) if "--only" in a else set(RECORD) if "--new" in a else None
    os.makedirs(os.path.join(out, "raw"), exist_ok=True)

    todo = [p for p in phrases() if not only or p[0] in only]
    left = [p for p in todo if not os.path.exists(os.path.join(out, p[0] + ".mp3"))]
    print(f"{len(todo) - len(left)} prompts already there, {len(left)} to record, "
          f"at most {MAX_REQUESTS} requests", flush=True)
    retry = []
    try:
        for b in range(0, len(left), batch):
            part = left[b:b + batch]
            n = record(key, voice, out, part, f"{REQUESTS + 1:02d}")
            if n != len(part):
                retry += [p for p in part if not os.path.exists(os.path.join(out, p[0] + ".mp3"))]
        if retry:                                   # one more try for the leftovers, in small batches
            print(f"{len(retry)} prompts again in batches of 5", flush=True)
            for b in range(0, len(retry), 5):
                record(key, voice, out, retry[b:b + 5], f"{REQUESTS + 1:02d}")
    except Quota as e:
        print("stopped:", e, flush=True)
    print(f"{REQUESTS} requests used", flush=True)

    files = [os.path.join(out, p + ".mp3") for p, _ in todo if os.path.exists(os.path.join(out, p + ".mp3"))]
    if not files:
        print("no prompts yet"); return
    lst = os.path.join(out, "raw", "list.txt")
    with open(lst, "w") as f:
        for x in files:
            f.write(f"file '{os.path.abspath(x)}'\n")
    subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-f", "concat", "-safe", "0", "-i", lst,
                    "-ar", "22050", "-ac", "1", "-b:a", "48k", os.path.join(out, "alle.mp3")], check=True)
    print(f"{len(files)} of {len(todo)} prompts in {out}")


if __name__ == "__main__":
    main()
