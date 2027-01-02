#!/usr/bin/env python3
"""ancompare: listen to a song as its original, as ANNE (.anne) and as ANCL (.ancl), side by side.

    ancompare.py [FILE] [-b KBPS] [-l LEVEL] [--force]

Asks for an mp3, flac, opus or ogg file when none is given. Makes song.anne (ANLE) and song.ancl
(ANCLE) next to it, or uses them when they are already there and as long as the song (otherwise it
makes song.mp3.anne and so on), then opens a player in the terminal.
All three versions play from one clock, so switching keeps your place to the sample.

Keys
  1 2 3        play the original, ANNE or ANCL          Tab  next version
  space        pause / play                             ← →  back / forward 5 s   ↑ ↓  30 s
  [  ]         section starts / ends here               s    section: the next 8 s from here
  c            cycle: play the section in each version in turn, over and over
  l            loop the section in the current version  - =  section 1 s shorter / longer
  x            clear the section                        q    quit
  w            waveform of the version playing, or all three stacked at the same moment
  z  Z         zoom the waveform in / out (10 ms to 10 s)

Needs ffmpeg, the ancle and anle tools from trail-b1az3r/vmf1 (found on PATH, in $VMF1_DIR, in this
repository's build folders or in ~/.local/lib/highsaber-converter/vmf1), Python with NumPy and curses,
and pw-cat (PipeWire), pacat, aplay or ffplay for sound.
"""
from __future__ import annotations

import argparse
import curses
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

import numpy as np

EXTS = {".mp3", ".flac", ".opus", ".ogg", ".oga"}
NAMES = ("Original", "ANNE", "ANCL")
CACHE = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "ancompare"
HERE = Path(__file__).resolve().parent


# ---- tools ---------------------------------------------------------------------------------------------------------
def find_tool(name):
    env = os.environ.get(name.upper() + "_BIN")
    cands = [env] if env else []
    if shutil.which(name):
        cands.append(shutil.which(name))
    roots = [os.environ.get("VMF1_DIR"), HERE.parent, Path.home() / ".local/lib/highsaber-converter/vmf1",
             Path.home() / "vmf1"]
    for r in roots:
        if r:
            cands.append(str(Path(r) / name / "build" / name))
    for c in cands:
        if c and os.access(c, os.X_OK):
            return c
    return None


def need(name):
    t = find_tool(name)
    if not t:
        where = {"ancle": "ancle", "anle": "anle"}[name]
        sys.exit(f"ancompare: can't find the {name} tool. Build it in your vmf1 checkout:\n"
                 f"  cmake -S {where} -B {where}/build -G Ninja -DCMAKE_BUILD_TYPE=Release && ninja -C {where}/build\n"
                 f"or point {name.upper()}_BIN (or VMF1_DIR) at it.")
    return t


def sink_command(rate):
    if shutil.which("pw-cat"):
        return ["pw-cat", "--playback", "--raw", "--format", "f32", "--rate", str(rate), "--channels", "2",
                "--latency", "40ms", "--media-role", "Music", "-"]
    if shutil.which("pacat"):
        return ["pacat", "--playback", "--format=float32le", f"--rate={rate}", "--channels=2", "--latency-msec=40"]
    if shutil.which("aplay"):
        return ["aplay", "-q", "-f", "FLOAT_LE", "-r", str(rate), "-c", "2", "--buffer-time=60000"]
    if shutil.which("ffplay"):
        return ["ffplay", "-loglevel", "quiet", "-nodisp", "-fflags", "nobuffer", "-f", "f32le", "-ar", str(rate),
                "-ch_layout", "stereo", "-i", "-"]
    sys.exit("ancompare: no sound player found (pw-cat, pacat, aplay or ffplay).")


# ---- files ---------------------------------------------------------------------------------------------------------
def ask_for_file():
    try:
        import readline

        readline.set_completer_delims(" \t\n")
        readline.parse_and_bind("tab: complete")

        def complete(text, state):
            p = os.path.expanduser(text)
            base = os.path.dirname(p) or "."
            try:
                opts = [os.path.join(os.path.dirname(text), e) + ("/" if os.path.isdir(os.path.join(base, e)) else "")
                        for e in sorted(os.listdir(base)) if e.startswith(os.path.basename(p))]
            except OSError:
                opts = []
            return opts[state] if state < len(opts) else None

        readline.set_completer(complete)
    except ImportError:
        pass
    while True:
        try:
            raw = input("Song to compare (mp3, flac, opus or ogg): ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            sys.exit(1)
        p = check_file(raw, quiet=False)
        if p:
            return p


def check_file(raw, quiet=True):
    raw = raw.strip().strip("'\"")          # paths dropped into a terminal come quoted
    if raw.startswith("file://"):
        raw = raw[7:]
    p = Path(os.path.expanduser(raw))
    msg = None
    if not raw:
        msg = "Type or drop a path."
    elif not p.is_file():
        msg = f"There's no file at {p}."
    elif p.suffix.lower() not in EXTS:
        msg = "That isn't an mp3, flac, opus or ogg file."
    if msg:
        if quiet:
            sys.exit("ancompare: " + msg)
        print("  " + msg)
        return None
    return p.resolve()


def probe(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_streams", "-show_format", "-of",
                          "json", str(path)], capture_output=True, text=True)
    if out.returncode != 0:
        sys.exit(f"ancompare: ffprobe can't read {path.name}: {out.stderr.strip()}")
    j = json.loads(out.stdout)
    if not j.get("streams"):
        sys.exit(f"ancompare: {path.name} has no audio.")
    s, f = j["streams"][0], j.get("format", {})
    bits = int(s.get("bits_per_raw_sample") or s.get("bits_per_sample") or 0)
    return {"codec": s.get("codec_name", "?"), "rate": int(s.get("sample_rate") or 48000),
            "channels": int(s.get("channels") or 2), "bits": bits,
            "duration": float(f.get("duration") or s.get("duration") or 0)}


def spinner(label, procs):
    t0 = time.time()
    marks = "|/-\\"
    i = 0
    while any(p.poll() is None for p in procs):
        print(f"\r  {label} {marks[i % 4]} {time.time() - t0:5.1f} s", end="", flush=True)
        i += 1
        time.sleep(0.15)
    print(f"\r  {label}   {time.time() - t0:5.1f} s")
    return [p.returncode for p in procs]


def pipe(label, first, second, out=None):
    """first | second, with a spinner. Raises SystemExit with the tools' messages when either fails."""
    a = subprocess.Popen(first, stdout=subprocess.PIPE, stderr=subprocess.PIPE, stdin=subprocess.DEVNULL)
    b = subprocess.Popen(second, stdin=a.stdout, stdout=out or subprocess.DEVNULL, stderr=subprocess.PIPE)
    a.stdout.close()
    codes = spinner(label, [a, b])
    if any(codes):
        err = (a.stderr.read() + b.stderr.read()).decode(errors="replace").strip()
        sys.exit(f"ancompare: {label.strip()} failed.\n{err}")


def pcm_args(info, limit48=False):
    rate = info["rate"]
    if limit48 and not 8000 <= rate <= 48000:
        rate = 48000
    codec = "pcm_s16le" if 0 < info["bits"] <= 16 else "pcm_s24le"   # lossy sources decode to 24-bit
    ch = max(1, min(8, info["channels"]))
    return ["-ac", str(ch), "-ar", str(rate), "-c:a", codec, "-f", "wav", "-"]


def length_of(tool, path):
    """Seconds in an .anne or .ancl file, from the tool's info, or None when it can't be read."""
    out = subprocess.run([tool, "info", str(path)], capture_output=True, text=True)
    m = re.search(r"(?:total samples|frames)\s+\d+\s+\(([\d.]+) s\)", out.stdout)
    return float(m.group(1)) if out.returncode == 0 and m else None


def pick_output(src, info, tool, ext, folder, force):
    """song.ext, or song.mp3.ext when a song.ext already there belongs to another file (its length differs)."""
    for cand in (folder / (src.stem + ext), folder / (src.name + ext)):
        if force or not cand.exists():
            return cand, False
        have = length_of(tool, cand)
        if have is not None and abs(have - info["duration"]) < 0.25:
            return cand, True
    return folder / (src.name + ext), False


def make_versions(src, info, bitrate, level, force):
    anle, ancle = need("anle"), need("ancle")
    folder = src.parent if os.access(src.parent, os.W_OK) else CACHE
    folder.mkdir(parents=True, exist_ok=True)
    anne, have_anne = pick_output(src, info, anle, ".anne", folder, force)
    ancl, have_ancl = pick_output(src, info, ancle, ".ancl", folder, force)
    dec = ["ffmpeg", "-nostdin", "-v", "error", "-i", str(src), "-map", "0:a:0", "-vn"]
    used = {}
    if have_anne:
        used["anne"] = "already there"
    else:
        enc = [anle, "encode", "-", str(anne)] + (["--level", str(level)] if level else [])
        pipe(f"Making {anne.name}", dec + pcm_args(info), enc)
        used["anne"] = "made now"
    if have_ancl:
        used["ancl"] = "already there"
    else:
        pipe(f"Making {ancl.name}", dec + pcm_args(info, limit48=True), [ancle, "encode", "-", str(ancl), "-b", str(bitrate)])
        used["ancl"] = "made now"
    return anne, ancl, used


def key_of(*paths):
    h = hashlib.sha1()
    for p in paths:
        st = p.stat()
        h.update(f"{p}:{st.st_size}:{st.st_mtime_ns};".encode())
    return h.hexdigest()[:16]


def decode_all(src, anne, ancl, rate):
    """Decodes the three versions to float32 stereo at the original's rate, cached, and maps them into memory."""
    folder = CACHE / key_of(src, anne, ancl)
    folder.mkdir(parents=True, exist_ok=True)
    out = [folder / "original.f32", folder / "anne.f32", folder / "ancl.f32"]
    to_f32 = ["-ac", "2", "-ar", str(rate), "-f", "f32le"]
    jobs = [
        ("Reading the original", None, ["ffmpeg", "-nostdin", "-v", "error", "-y", "-i", str(src), "-map", "0:a:0", "-vn", *to_f32]),
        ("Decoding ANNE", [need("anle"), "decode", str(anne), "-"], ["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "wav", "-i", "-", *to_f32]),
        ("Decoding ANCL", [need("ancle"), "decode", str(ancl), "-", "--bits", "24"],
         ["ffmpeg", "-nostdin", "-v", "error", "-y", "-f", "wav", "-i", "-", *to_f32]),
    ]
    for dst, (label, first, conv) in zip(out, jobs):
        if dst.exists() and dst.stat().st_size > 0:
            continue
        tmp = dst.with_suffix(".part")
        if first is None:
            p = subprocess.Popen(conv + [str(tmp)], stderr=subprocess.PIPE)
            if spinner(label, [p])[0]:
                sys.exit(f"ancompare: {label} failed.\n{p.stderr.read().decode(errors='replace')}")
        else:
            pipe(label, first, conv + [str(tmp)])
        tmp.replace(dst)
    bufs = [np.memmap(p, dtype=np.float32, mode="r").reshape(-1, 2) for p in out]
    return bufs


# ---- player --------------------------------------------------------------------------------------------------------
class Player:
    CHUNK = 1024   # frames written at a time (about 21 ms at 48 kHz)

    def __init__(self, bufs, rate):
        self.bufs, self.rate = bufs, rate
        self.n = min(len(b) for b in bufs)
        self.cur, self.pos, self.paused = 0, 0, False
        self.a = self.b = None          # section, in frames
        self.mode = "off"               # off, loop, cycle
        self.lock = threading.Lock()
        self.alive = True
        self.proc = subprocess.Popen(sink_command(rate), stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                                     stderr=subprocess.DEVNULL)
        self.silence = np.zeros((self.CHUNK, 2), np.float32).tobytes()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while self.alive:
            with self.lock:
                if self.paused or self.pos >= self.n:
                    data = None
                else:
                    end = min(self.pos + self.CHUNK, self.n)
                    if self.mode != "off" and self.a is not None and self.b is not None and self.pos < self.b:
                        end = min(end, self.b)
                    data = self.bufs[self.cur][self.pos:end].tobytes()
                    self.pos = end
                    if self.mode != "off" and self.b is not None and self.pos >= self.b:
                        self.pos = self.a
                        if self.mode == "cycle":
                            self.cur = (self.cur + 1) % 3
                    elif self.pos >= self.n:
                        self.paused = True
            try:
                if data is None:
                    time.sleep(0.02)
                else:
                    self.proc.stdin.write(data)
            except (BrokenPipeError, ValueError):
                self.alive = False

    def seek(self, seconds):
        with self.lock:
            self.pos = int(min(max(0, self.pos + seconds * self.rate), self.n - 1))

    def close(self):
        self.alive = False
        try:
            self.proc.stdin.close()
        except Exception:
            pass
        self.proc.terminate()


def fmt_time(s):
    s = max(0, s)
    return f"{int(s // 60)}:{s % 60:04.1f}"


def fmt_size(n):
    return f"{n / 1048576:.1f} MB" if n >= 1048576 else f"{n / 1024:.0f} KB"


BRAILLE = ((0x01, 0x08), (0x02, 0x10), (0x04, 0x20), (0x40, 0x80))   # dot bits by (row in cell, column in cell)
ZOOMS = (0.01, 0.02, 0.05, 0.1, 0.25, 0.5, 1.0, 2.0, 5.0, 10.0)      # seconds across the waveform


def waveform(x, cols, rows, scale):
    """Min/max envelope of mono samples x, drawn with braille dots: rows strings of cols characters."""
    cols, rows = max(1, cols), max(1, rows)
    dots_x, dots_y = cols * 2, rows * 4
    grid = [[0] * cols for _ in range(rows)]
    if len(x) == 0:
        return [" " * cols for _ in range(rows)]
    edges = np.linspace(0, len(x), dots_x + 1).astype(int)
    starts = np.minimum(edges[:-1], len(x) - 1)
    hi = np.maximum.reduceat(x, starts)
    lo = np.minimum.reduceat(x, starts)
    def to_y(v):
        return np.clip(np.round((1 - (np.clip(v / scale, -1, 1) + 1) / 2) * (dots_y - 1)), 0, dots_y - 1).astype(int)
    top, bot = to_y(hi), to_y(lo)
    for dx in range(dots_x):
        cx, bx = divmod(dx, 2)
        for dy in range(top[dx], bot[dx] + 1):
            cy, by = divmod(dy, 4)
            grid[cy][cx] |= BRAILLE[by][bx]
    mid = dots_y // 2   # a faint centre line where nothing is drawn
    cy, by = divmod(mid, 4)
    for cx in range(cols):
        if not grid[cy][cx]:
            grid[cy][cx] = BRAILLE[by][0] | BRAILLE[by][1]
    return ["".join(chr(0x2800 + c) if c else " " for c in row) for row in grid]


def mono(buf, start, end):
    start, end = max(0, start), min(len(buf), end)
    if end <= start:
        return np.zeros(0, np.float32)
    seg = np.asarray(buf[start:end], dtype=np.float32)
    return seg.mean(axis=1)


def tui(stdscr, player, rows, title):
    curses.curs_set(0)
    curses.use_default_colors()
    colours = (curses.COLOR_YELLOW, curses.COLOR_GREEN, curses.COLOR_MAGENTA)   # original, ANNE, ANCL
    for i, c in enumerate(colours):
        curses.init_pair(i + 1, c, -1)
        curses.init_pair(i + 4, curses.COLOR_BLACK, c)
    curses.init_pair(7, curses.COLOR_WHITE, -1)
    stdscr.timeout(50)
    rate = player.rate
    view, zoom = "one", ZOOMS.index(0.05)    # waveform: "one" (what's playing) or "all" (the three stacked)
    lag = int(0.06 * rate)                    # sound reaches the speakers about this much after it's written
    while player.alive:
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        with player.lock:
            cur, pos, paused, a, b, mode = player.cur, player.pos, player.paused, player.a, player.b, player.mode
        col = curses.color_pair(cur + 1)

        def put(y, x, text, attr=0):
            if 0 <= y < h and x < w:
                try:
                    stdscr.addnstr(y, x, text, max(0, w - x - 1), attr)
                except curses.error:
                    pass

        put(0, 2, title, curses.A_BOLD)
        for i, (name, detail) in enumerate(rows):
            on = i == cur
            label = f" {i + 1}  {name:<9}"
            put(2 + i, 2, ("▶" if on else " "), curses.color_pair(i + 1) | curses.A_BOLD)
            put(2 + i, 4, label, (curses.color_pair(i + 4) | curses.A_BOLD) if on else curses.color_pair(i + 1) | curses.A_BOLD)
            put(2 + i, 4 + len(label) + 2, detail, curses.color_pair(i + 1) if on else curses.A_DIM)

        # progress bar in the colour of what's playing, with the section marked
        bw = max(10, w - 20)
        y = 6
        filled = int(bw * pos / max(1, player.n))
        bar = ["─"] * bw
        for k in range(filled):
            bar[k] = "━"
        if a is not None:
            ia = min(bw - 1, int(bw * a / player.n))
            ib = min(bw - 1, int(bw * (b if b is not None else player.n) / player.n))
            for k in range(ia, ib + 1):
                bar[k] = "█" if k < filled else "▒"
        put(y, 2, fmt_time(pos / rate), col | curses.A_BOLD)
        put(y, 10, "".join(bar), col)
        put(y, 11 + bw, fmt_time(player.n / rate), curses.A_DIM)

        state = "paused" if paused else "playing"
        sec = (f"section {fmt_time(a / rate)} to {fmt_time(b / rate)}" if a is not None and b is not None
               else f"section from {fmt_time(a / rate)}" if a is not None else "no section")
        what = {"off": "", "loop": "looping the section", "cycle": "cycling the section through all three"}[mode]
        put(7, 2, f"{NAMES[cur]} {state}", col | curses.A_BOLD)
        put(7, 4 + len(NAMES[cur]) + len(state), f"· {sec}" + (f" · {what}" if what else ""))

        # waveform around what you're hearing, at the same moment in each version
        span = int(ZOOMS[zoom] * rate)
        centre = pos if paused else max(0, pos - lag)
        lo, hi = centre - span // 2, centre + span // 2
        top, bottom = 9, h - 4
        wcols = max(10, w - 6)
        shown = [cur] if view == "one" else [0, 1, 2]
        segs = {i: mono(player.bufs[i], lo, hi) for i in set(shown) | {0}}
        peak = max(float(np.abs(v).max()) if len(v) else 0.0 for v in segs.values())
        scale = max(0.02, peak * 1.05)
        put(8, 2, f"waveform · {ZOOMS[zoom] * 1000:g} ms" if ZOOMS[zoom] < 1 else f"waveform · {ZOOMS[zoom]:g} s",
            curses.A_DIM)
        put(8, 2 + 22, "· " + ("the version playing" if view == "one" else "all three, same moment"), curses.A_DIM)
        room = bottom - top
        if room >= 2:
            each = room if view == "one" else max(1, (room - (len(shown) - 1)) // len(shown))
            y0 = top
            for i in shown:
                seg = segs[i]
                if lo < 0:   # keep the playhead in the middle at the start and end of the song
                    seg = np.concatenate([np.zeros(-lo, np.float32), seg])
                if len(seg) < hi - lo:
                    seg = np.concatenate([seg, np.zeros(hi - lo - len(seg), np.float32)])
                lines = waveform(seg, wcols, each, scale)
                mid = wcols // 2     # the playhead, where the waveform leaves room for it
                lines = [ln[:mid] + "│" + ln[mid + 1:] if ln[mid] == " " else ln for ln in lines]
                attr = curses.color_pair(i + 1) | (curses.A_BOLD if i == cur else 0)
                for r, line in enumerate(lines):
                    put(y0 + r, 4, line, attr)
                if view == "all":
                    put(y0, 2, str(i + 1), attr)
                y0 += each + 1

        keys = ["1 2 3 pick   Tab next   space pause   ← → 5 s   ↑ ↓ 30 s   w waveform view   z Z zoom in/out",
                "[ ] section start/end   s next 8 s   c cycle   l loop   - = length   x clear   q quit"]
        for i, k in enumerate(keys):
            put(h - 3 + i, 2, k, curses.A_DIM)
        stdscr.refresh()

        k = stdscr.getch()
        if k == -1:
            continue
        with player.lock:
            here = player.pos
            if k in (ord("q"), ord("Q")):
                player.alive = False
            elif k in (ord("1"), ord("2"), ord("3")):
                player.cur = k - ord("1")
            elif k == 9:
                player.cur = (player.cur + 1) % 3
            elif k == curses.KEY_BTAB:
                player.cur = (player.cur - 1) % 3
            elif k == ord(" "):
                if player.pos >= player.n:
                    player.pos = player.a or 0
                player.paused = not player.paused
            elif k == ord("["):
                player.a = here
                if player.b is not None and player.b <= here:
                    player.b = None
            elif k == ord("]"):
                if player.a is None or here <= player.a:
                    player.a = max(0, here - 8 * rate)
                player.b = here
            elif k in (ord("s"), ord("S")):
                player.a, player.b = here, min(player.n, here + 8 * rate)
            elif k in (ord("c"), ord("C"), ord("l"), ord("L")):
                want = "cycle" if k in (ord("c"), ord("C")) else "loop"
                if player.mode == want:
                    player.mode = "off"
                else:
                    if player.a is None or player.b is None:
                        player.a, player.b = here, min(player.n, here + 8 * rate)
                    player.mode = want
                    player.pos = player.a
                    player.paused = False
            elif k in (ord("-"), ord("_")) and player.a is not None and player.b is not None:
                player.b = max(player.a + rate, player.b - rate)
            elif k in (ord("="), ord("+")) and player.a is not None and player.b is not None:
                player.b = min(player.n, player.b + rate)
            elif k in (ord("w"), ord("W")):
                view = "all" if view == "one" else "one"
            elif k == ord("z"):
                zoom = max(0, zoom - 1)
            elif k == ord("Z"):
                zoom = min(len(ZOOMS) - 1, zoom + 1)
            elif k in (ord("x"), ord("X")):
                player.a = player.b = None
                player.mode = "off"
        if k == curses.KEY_LEFT:
            player.seek(-5)
        elif k == curses.KEY_RIGHT:
            player.seek(5)
        elif k == curses.KEY_UP:
            player.seek(30)
        elif k == curses.KEY_DOWN:
            player.seek(-30)


def bitrate(path, seconds):
    return f"{path.stat().st_size * 8 / max(seconds, 1e-9) / 1000:.0f} kbit/s"


def main():
    ap = argparse.ArgumentParser(description="Compare a song as its original, ANNE and ANCL in the terminal.")
    ap.add_argument("file", nargs="?", help="an mp3, flac, opus or ogg file (asked for when left out)")
    ap.add_argument("-b", "--bitrate", type=int, default=128, help="ANCL bitrate in kbit/s (default 128)")
    ap.add_argument("-l", "--level", type=int, default=0, choices=range(10), metavar="0-9",
                    help="ANNE level: 0 lossless (default), 1-9 nearly lossless")
    ap.add_argument("--force", action="store_true", help="make the .anne and .ancl again even if they exist")
    args = ap.parse_args()
    for t in ("ffmpeg", "ffprobe"):
        if not shutil.which(t):
            sys.exit(f"ancompare: {t} is needed (it comes with Arch's ffmpeg package).")
    src = check_file(args.file) if args.file else ask_for_file()
    info = probe(src)
    anne, ancl, used = make_versions(src, info, args.bitrate, args.level, args.force)
    bufs = decode_all(src, anne, ancl, info["rate"])
    secs = info["duration"] or len(bufs[0]) / info["rate"]
    bits = f"{info['bits']}-bit, " if info["bits"] else ""
    anne_kind = ("" if used["anne"] == "already there"
                 else ", lossless" if args.level == 0 else f", nearly lossless, level {args.level}")
    rows = [
        ("Original", f"{info['codec']}, {info['rate'] / 1000:g} kHz, {bits}{fmt_size(src.stat().st_size)}, {bitrate(src, secs)}"),
        ("ANNE", f"{anne.name}, {fmt_size(anne.stat().st_size)}, {bitrate(anne, secs)}{anne_kind} ({used['anne']})"),
        ("ANCL", f"{ancl.name}, {fmt_size(ancl.stat().st_size)}, {bitrate(ancl, secs)} ({used['ancl']})"),
    ]
    player = Player(bufs, info["rate"])
    signal.signal(signal.SIGTERM, lambda *_: setattr(player, "alive", False))
    try:
        curses.wrapper(tui, player, rows, f"ancompare · {src.name}")
    except KeyboardInterrupt:
        pass
    finally:
        player.close()


if __name__ == "__main__":
    main()
