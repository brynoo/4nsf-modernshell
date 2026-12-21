"""Every navigation prompt with the German voice built into macOS: no internet, no key.

usage: python3 -I make_voice_mac.py OUTDIR [--voice Anna] [--rate 180] [--only ID,ID]

For each sentence of phrases.py: `say` speaks it into an AIFF file, ffmpeg makes it
OUTDIR/<id>.mp3 (22.05 kHz mono, 48 kbit/s, for the shell's Helix decoder), a little louder and
with the silence at both ends cut. Prompts already in OUTDIR are kept: delete one to make it again.
Hand recordings (make_voice.py --cut) can replace single files later.
"""
import os, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from phrases import phrases

FFMPEG = "/opt/homebrew/bin/ffmpeg" if os.path.exists("/opt/homebrew/bin/ffmpeg") else "ffmpeg"


def main():
    args = sys.argv[1:]
    if not args or args[0].startswith("-"):
        print(__doc__)
        return 2
    out = args[0]
    voice, rate, only = "Anna", "180", None
    if "--voice" in args: voice = args[args.index("--voice") + 1]
    if "--rate" in args: rate = args[args.index("--rate") + 1]
    if "--only" in args: only = set(args[args.index("--only") + 1].split(","))
    os.makedirs(out, exist_ok=True)
    made = kept = 0
    with tempfile.TemporaryDirectory() as tmp:
        for pid, text in phrases():
            if only and pid not in only:
                continue
            mp3 = os.path.join(out, pid + ".mp3")
            if os.path.exists(mp3) and not only:
                kept += 1
                continue
            aiff = os.path.join(tmp, pid + ".aiff")
            subprocess.run(["say", "-v", voice, "-r", rate, "-o", aiff, text], check=True)
            subprocess.run([FFMPEG, "-loglevel", "error", "-y", "-i", aiff,
                            "-af", "silenceremove=start_periods=1:start_threshold=-50dB,"
                                   "areverse,silenceremove=start_periods=1:start_threshold=-50dB,areverse,"
                                   "adelay=80,volume=2.0,alimiter=limit=0.95",
                            "-ar", "22050", "-ac", "1", "-b:a", "48k", mp3], check=True)
            made += 1
    print(f"{made} made, {kept} kept, in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
