#!/usr/bin/env python3
"""
DECKY v3 — the Mac side of Decky Pocket (ESP8266 + OLED) and the Uno deck.

  python3 mac/deck.py

Home:  Music · Focus · Claude · Coach · Brightness · Quick actions · Notifications
  - Claude makes a morning brief at 06:30 (alarm buzz + chime on the Pocket).
  - Coach: Day (water, moves, plan), Study (exam countdowns, study blocks, quiz cards),
    Fitness (7-min workout, stretch, push-ups, run timer), Trading (demo-only discipline checks).
  - After 5 idle minutes a face comes out (on Music: a little dancer in the corner instead).
Pocket buttons: tap L/M/R = up / select / down, hold L = back, hold M = home, hold R = right.
All menus live here, so changing them never needs a reflash. Standard library only.
Settings: mac/decky.json (created on first run). Daily counters: mac/state.json.
"""
import ctypes, glob, json, urllib.parse, math, os, plistlib, queue, random, select, socket, sqlite3, subprocess, termios, textwrap, threading, time, unicodedata

HERE = os.path.dirname(os.path.abspath(__file__))
IDLE_TO_FACE = 3600                # seconds without a press before the Pocket locks itself (1 hour)

INVERT_Y = False
INVERT_X = False
BAUD = termios.B9600

# LCD glyph bytes defined in the firmware
PLAY, PAUSE, NOTE, SUN, SPK, BELL, HALF, FULL = "\x01", "\x02", "\x03", "\x04", "\x05", "\x06", "\x07", "\xff"

GLYPHS = {
    "icons": [[0x08,0x0c,0x0e,0x0f,0x0e,0x0c,0x08,0], [0x1b]*7+[0], [0x04,0x06,0x05,0x05,0x04,0x1c,0x1c,0],
              [0x04,0x15,0x0e,0x1b,0x0e,0x15,0x04,0], [0x01,0x03,0x1f,0x1f,0x1f,0x03,0x01,0],
              [0x04,0x0e,0x0e,0x0e,0x1f,0,0x04,0], [0x1c]*7+[0]],
    "bars": [[0]*(8-n) + [0x0e]*n for n in range(1, 8)],
}


# ---------------- settings + daily state ----------------
CONFIG_FILE = os.path.join(HERE, "decky.json")
DEFAULT_CONFIG = {
    "sound": True,                     # Pocket buzzer on/off
    "quiet_from": "22:00", "quiet_to": "06:30",   # no chimes in this window (the morning alarm still rings)
    "brief_time": "06:30",
    "nudges": False,                   # water / stand-up reminders (the Coach app was removed 2026-11-30)
    "clicks": True,                    # buzzer click on every button press (not in quiet hours)
    "hourly": True,                    # soft double beep on the hour, 08:00-21:00
    "battery": True,                   # Mac battery: low at 20% / 10%, charger in/out, full
    "screen": 3,                       # Pocket screen brightness level 1-5
    "night_dim": True,                 # drop to level 1 during quiet hours
    "lock": True,                      # Pocket passcode (L L L R M M) at boot and after the idle face
    "mac_focus": True,                 # Pomodoro focus turns on macOS Do Not Disturb (Shortcuts below)
    "focus_on_shortcut": "Decky Focus On", "focus_off_shortcut": "Decky Focus Off",
    "code_approvals": True,            # Claude Code permission prompts go to the Pocket (o yes, v no, < ask in terminal)
    "code_projects": ["~/decky", "~/pga-airpods", "~/wearfaga", "~/game-freaks", "~/shoeroom", "~/klik",
                      "~/running-app", "~/momagic-motors", "~/blues-journal", "~/kampala-life"],
    "water_goal": 8, "move_goal": 6,
    "trade_max": 2, "cooloff_min": 30, "trade_risk": "0.25%",
    "exams": [
        {"code": "BFX1210", "name": "Business Comm", "when": "2026-12-02 10:00",
         "topics": "communication basics, means and media, listening, speech and presentation, group communication"},
        {"code": "BFX1211", "name": "Photography", "when": "2026-12-03 10:00",
         "topics": "exposure triangle, aperture, shutter speed, ISO, composition, lighting, lenses, camera types"},
        {"code": "BFX1208", "name": "2D Animation", "when": "2026-12-04 10:00",
         "topics": "Adobe Animate CC, timeline, frames and keyframes, symbols, classic and motion tweens, principles of animation"},
    ],
}


def load_config():
    cfg = json.loads(json.dumps(DEFAULT_CONFIG))
    try:
        with open(CONFIG_FILE) as f: cfg.update(json.load(f))
    except (OSError, ValueError):
        pass
    save_config(cfg)
    return cfg


def save_config(cfg):
    try:
        with open(CONFIG_FILE, "w") as f: json.dump(cfg, f, indent=1)
    except OSError:
        pass


CFG = load_config()


HISTORY_FILE = os.path.join(HERE, "history.json")


def habit_log_day(day, data):
    """Save one day's habit totals to history.json (study = minutes)."""
    try:
        with open(HISTORY_FILE) as f: h = json.load(f)
    except (OSError, ValueError): h = {}
    h[day] = {"water": data.get("water", 0), "moved": data.get("moved", 0), "workouts": data.get("workouts", 0),
              "study": sum((data.get("study") or {}).values())}
    try:
        with open(HISTORY_FILE, "w") as f: json.dump(h, f, indent=1)
    except OSError: pass


class State:
    """Today's counters (reset at midnight) plus a few things that outlive the day."""
    DAILY = {"water": 0, "moved": 0, "moved_at": 0, "pushups": 0, "trades": 0, "losses": 0, "workouts": 0,
             "study": {}, "nudged_water": 0, "nudged_move": 0, "evening": False}
    KEEP = ("brief_day", "brief_text", "cooloff_until", "xp_total", "best_run", "best_games")
    FILE = os.path.join(HERE, "state.json")
    data = {}
    lock = threading.Lock()

    @classmethod
    def load(cls):
        try:
            with open(cls.FILE) as f: cls.data = json.load(f)
        except (OSError, ValueError):
            cls.data = {}
        cls.roll()

    @classmethod
    def roll(cls):
        today = time.strftime("%Y-%m-%d")
        if cls.data.get("day") != today:
            if cls.data.get("day"): habit_log_day(cls.data["day"], cls.data)      # keep yesterday for the Habits card
            keep = {k: cls.data[k] for k in cls.KEEP if k in cls.data}
            cls.data = {"day": today, **json.loads(json.dumps(cls.DAILY)), **keep}
            cls.save()

    @classmethod
    def save(cls):
        try:
            with open(cls.FILE, "w") as f: json.dump(cls.data, f, indent=1)
        except OSError:
            pass

    @classmethod
    def get(cls, k, default=None):
        with cls.lock:
            cls.roll()
            return cls.data.get(k, cls.DAILY.get(k, default))

    @classmethod
    def set(cls, k, v):
        with cls.lock:
            cls.roll(); cls.data[k] = v; cls.save()

    @classmethod
    def add(cls, k, n=1):
        v = (cls.get(k) or 0) + n
        cls.set(k, v)
        return v


# ---------------- XP: real life levels you up ----------------
TITLES = ["Rookie", "Apprentice", "Builder", "Grinder", "Operator", "Specialist", "Veteran", "Elite", "Master", "Legend"]


def level_of(xp):
    """(level, xp into this level, xp needed for the next)."""
    lvl, need = 1, 100
    while xp >= need:
        xp -= need; lvl += 1; need = int(need * 1.25)
    return lvl, xp, need


def award(xp, why=""):
    before = level_of(State.get("xp_total") or 0)[0]
    total = (State.get("xp_total") or 0) + xp
    State.set("xp_total", total)
    after = level_of(total)[0]
    d = Live.deck
    if after > before and d:
        d.show_banner("Quest", f"LEVEL UP!  L{after}", TITLES[min(after - 1, len(TITLES) - 1)] + f" (+{xp} XP {why})")
        feel("levelup"); cheer()


def hp_now():
    return 40 + round(60 * DayCoach.score() / 100)


class Live:
    deck = None          # the connected deck, if any
    stack = None         # the screen stack, kept across reconnects
    cheer_at = 0         # last "well done" moment (the face celebrates for a few minutes)


# ---------------- feel: haptics (motor) + sounds (buzzer), both played by the board ----------------
HAPTICS = {
    "confirm": "110", "bump": "35,70,35", "back": "", "on": "40,60,90", "off": "60", "tick": "",
    "error": "50,60,50,60,50", "done": "90,80,160", "notify": "120,100,120",
    "focus": "700", "break": "300,250,300,250,300",
    "alarm": "400,200,400,200,400,200,700",
    "cue": "200", "cue_rest": "80,80,80", "cue_end": "150,100,150,100,400", "count": "40",
    "nudge": "60,120,60", "cleared": "40,60,200", "blocked": "350", "pop": "50", "cash": "60,60,60,60,250", "levelup": "60,60,60,60,60,60,400",
}
SOUNDS = {
    "notify":   "1319:70,0:40,1760:90",
    "done":     "784:90,0:30,1047:90,0:30,1568:160",
    "error":    "392:160,0:60,262:280",
    "focus":    "523:140,0:50,784:260",
    "break":    "1047:120,0:50,784:120,0:50,523:260",
    "alarm":    "523:160,0:60,659:160,0:60,784:160,0:60,1047:420,0:300,784:160,0:60,1047:500",
    "cue":      "1047:140",
    "cue_rest": "659:220",
    "cue_end":  "784:110,0:50,1047:110,0:50,1568:360",
    "count":    "1568:40",
    "nudge":    "880:70,0:80,880:70",
    "cleared":  "659:90,0:30,988:200",
    "blocked":  "330:260",
    "pop":      "1568:30,0:25,2093:45",
    "cash":     "1319:60,0:30,1760:60,0:30,2637:220",
    "test":     "523:120,0:30,659:120,0:30,784:120,0:30,1047:300",
    "levelup":  "523:80,0:20,659:80,0:20,784:80,0:20,1047:80,0:20,1319:80,0:20,1568:300",
    "hour":     "1047:60,0:90,1047:60",
    "warn":     "988:50,0:60,988:50,0:60,988:50",                        # 1 minute of focus left
    "lowbatt":  "784:200,0:80,523:200,0:80,392:400",
    "plug":     "659:60,0:30,1319:90",
    "unplug":   "1319:60,0:30,659:90",
    "full":     "784:80,0:30,988:80,0:30,1319:200",
    # per-app notification tones (rhythm differs too, so they're telling even on a one-note buzzer)
    "n_whatsapp": "1568:50,0:50,1568:50,0:50,2093:120",
    "n_mail":     "880:160,0:40,1175:160",
    "n_messages": "1760:60,0:40,1319:60",
    "n_calendar": "1047:100,0:100,1047:100,0:100,1047:100",
    "n_slack":    "1175:70,0:30,1568:70,0:30,1175:70",
    "n_telegram": "1397:60,0:30,1865:120",
}
_haptic_used = False


def haptic(kind):
    global _haptic_used
    _haptic_used = True
    d = Live.deck
    pat = HAPTICS.get(kind, kind)
    if d and pat:
        try: d.write(f"@W{pat}\n")
        except OSError: pass


def quiet_now():
    now, a, b = time.strftime("%H:%M"), CFG["quiet_from"], CFG["quiet_to"]
    return (now >= a or now < b) if a > b else (a <= now < b)


def sound(name, force=False):
    d = Live.deck
    if not d or not d.pocket or not CFG["sound"] or (quiet_now() and not force): return
    seq = SOUNDS.get(name)
    if seq:
        try: d.write(f"@T{seq}\n")
        except OSError: pass


def feel(name, force=False):
    """Motor pattern + matching chime (if there is one)."""
    haptic(name); sound(name, force)


def cheer():
    Live.cheer_at = time.time()


# ---------------- Pocket UI helpers (OLED draws these; the Uno LCD gets plain text) ----------------
BIG, BARROW = "\x0e", "\x0f"

def pocket():
    d = Live.deck
    return bool(d and getattr(d, "pocket", False))

def big(text):
    return BIG + text if pocket() else text.center(20)

def barrow(frac):
    return f"{BARROW}{round(max(0.0, min(1.0, frac)) * 100)}" if pocket() else bar(frac)

def status_header(title):
    right = []
    if Pomo.running:
        m = int(Pomo.remaining() // 60); right.append(("@" if Pomo.phase == "focus" else "~") + f"{m}m")
    if Cache.spotify[0] == "playing": right.append(PLAY)
    right.append(time.strftime("%H:%M"))
    r = " ".join(right)
    return (title[: 19 - len(r)].ljust(20 - len(r)) + r)[:20]

def split_header(left, right):
    return (left[: 19 - len(right)].ljust(20 - len(right)) + right)[:20]


# ---------------- helpers ----------------
def ascii20(text, n=20):
    text = (text or "").replace("’", "'").replace("‘", "'").replace("“", '"').replace("”", '"').replace("—", "-").replace("–", "-")
    text = unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()
    text = " ".join(text.replace("\\", "/").replace("~", "-").split())
    return text[:n] if n else text


def to_ascii(t):
    return ascii20(t, 0)


def wrap20(text):
    return textwrap.wrap(" ".join(to_ascii(text).split()), 20) or [""]


def osa(script, timeout=8):
    try:
        r = subprocess.run(["osascript", "-e", script], capture_output=True, text=True, timeout=timeout)
        return r.stdout.strip()
    except subprocess.TimeoutExpired:
        return ""


def bar(frac, width=20):
    frac = max(0.0, min(1.0, frac))
    halves = round(frac * width * 2)
    return (FULL * (halves // 2) + (HALF if halves % 2 else "")).ljust(width)


def marquee(text, width=20, t=None):
    if len(text) <= width: return text
    t = time.time() if t is None else t
    span = text + "    "
    off = int(t / 0.35) % len(span)
    return (span + span)[off:off + width]


def mmss(secs):
    secs = max(0, int(secs + 0.999)); m, s = divmod(secs, 60)
    return f"{m:02d}:{s:02d}"


# ---------------- Mac controls ----------------
class Display:
    def __init__(self):
        try:
            self.cg = ctypes.CDLL("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics")
            self.cg.CGMainDisplayID.restype = ctypes.c_uint32
            self.ds = ctypes.CDLL("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices")
            self.ds.DisplayServicesSetBrightness.argtypes = [ctypes.c_uint32, ctypes.c_float]
            self.ok = True
        except OSError:
            self.ok = False

    def get(self):
        if not self.ok: return 0.0
        v = ctypes.c_float(); self.ds.DisplayServicesGetBrightness(self.cg.CGMainDisplayID(), ctypes.byref(v)); return v.value

    def set(self, v):
        if self.ok: self.ds.DisplayServicesSetBrightness(self.cg.CGMainDisplayID(), max(0.0, min(1.0, v)))


DISPLAY = Display()


def volume_get():
    out = osa("set s to get volume settings\nreturn (output volume of s as string) & \"|\" & (output muted of s as string)")
    try:
        v, m = out.split("|"); return int(v), m == "true"
    except ValueError:
        return 0, False


def spotify_status():
    out = osa(
        'if application "Spotify" is running then\n tell application "Spotify"\n  set s to player state as string\n'
        '  try\n   return s & "|" & (sound volume as string) & "|" & (name of current track) & "|" & (artist of current track)\n'
        '  on error\n   return s & "|" & (sound volume as string) & "||"\n  end try\n end tell\nend if\nreturn "closed|0||"')
    p = (out + "|||").split("|")
    try: vol = int(float(p[1] or 0))
    except ValueError: vol = 0
    return p[0] or "closed", vol, ascii20(p[2], 0), ascii20(p[3], 0)


def spotify_position():
    """(position s, duration s) of the current track, or (0, 0)."""
    out = osa('if application "Spotify" is running then tell application "Spotify" to return (player position as string) & "|" & (duration of current track as string)')
    try:
        a, b = out.replace(",", ".").split("|"); return float(a), float(b) / 1000
    except ValueError:
        return 0.0, 0.0


def spotify(cmd):
    osa({"toggle": 'tell application "Spotify" to playpause', "next": 'tell application "Spotify" to next track',
         "prev": 'tell application "Spotify" to previous track'}[cmd])


# ---------------- background work: slow Mac calls never block the screen ----------------
JOBS = queue.Queue()


def do(fn):
    JOBS.put(fn)


def _worker():
    while True:
        fn = JOBS.get()
        try: fn()
        except Exception as e: print("action failed:", e)


class Cache:
    spotify = ("?", 0, "", "")
    spotify_t = 0
    spot_pos = (0.0, 0.0, 0.0)      # position s, duration s, when read
    volume = (0, False)
    volume_t = 0
    want = set()


def _poller():
    while True:
        now = time.time()
        if now - Cache.spotify_t > (1.0 if "spotify" in Cache.want else 5.0):
            Cache.spotify = spotify_status(); Cache.spotify_t = time.time()
            if "spotify" in Cache.want:
                pos, dur = spotify_position(); t = time.time()
                if dur > 0:                                    # a failed read returns 0/0: keep the last good one
                    opos, odur, oat = Cache.spot_pos
                    guess = opos + (t - oat if Cache.spotify[0] == "playing" else 0)
                    # only re-anchor on a real change (new song, seek, pause) so the clock never steps back
                    if abs(dur - odur) > 1 or abs(pos - guess) > 1.5 or Cache.spotify[0] != "playing":
                        Cache.spot_pos = (pos, dur, t)
        if "volume" in Cache.want and now - Cache.volume_t > 1.0:
            Cache.volume = volume_get(); Cache.volume_t = time.time()
        time.sleep(0.1)


NOTIF_DIR = os.path.expanduser("~/Library/Group Containers/group.com.apple.usernoted")


def notifications(limit=15):
    """Recent notifications from macOS's own database. Needs Full Disk Access for Terminal."""
    paths = glob.glob(NOTIF_DIR + "/db2/db") + glob.glob(NOTIF_DIR + "/**/db", recursive=True)
    if not os.access(NOTIF_DIR, os.R_OK) or not paths:
        return None
    try:
        con = sqlite3.connect(f"file:{paths[0]}?mode=ro", uri=True)
        rows = con.execute("select a.identifier, r.data, r.delivered_date from record r join app a on a.app_id = r.app_id "
                           "order by r.delivered_date desc limit ?", (limit,)).fetchall()
        con.close()
    except sqlite3.Error:
        return None
    out = []
    for ident, data, when in rows:
        try: req = plistlib.loads(data).get("req", {})
        except Exception: req = {}
        app = ident.split(".")[-1].capitalize() if ident else "App"
        out.append({"app": ascii20(app, 0), "title": ascii20(req.get("titl", ""), 0), "body": ascii20(req.get("body", ""), 0),
                    "when": (when or 0) + 978307200})
    return out


def ago(ts):
    s = int(time.time() - ts)
    return f"{s // 60}m" if s < 3600 else f"{s // 3600}h" if s < 86400 else f"{s // 86400}d"


# ---------------- screens ----------------
class Screen:
    title = ""
    noface = False
    def lines(self): return ["", "", "", ""]
    def key(self, k, deck): pass
    def tick(self): pass


class ListScreen(Screen):
    def __init__(self): self.i = 0; self.toast, self.toast_until = "", 0
    def items(self): return []
    def header(self): return self.title
    def flash(self, m): self.toast, self.toast_until = m[:20], time.time() + 1.5
    def lines(self):
        items = self.items()
        head = self.toast if time.time() < self.toast_until else self.header()
        if not items: return [head, "", "  (nothing here)", ""]
        self.i = max(0, min(self.i, len(items) - 1))
        top = max(0, min(self.i - 1, len(items) - 3))
        rows = [head]
        for j in range(top, top + 3):
            rows.append(((">" if j == self.i else " ") + items[j])[:20] if j < len(items) else "")
        return rows
    def key(self, k, deck):
        n = len(self.items())
        if k == "U":
            if self.i == 0 and n > 1: haptic("bump")
            self.i = (self.i - 1) % max(n, 1)
        elif k == "D":
            if self.i == n - 1 and n > 1: haptic("bump")
            self.i = (self.i + 1) % max(n, 1)
        elif k in "CR" and n: self.select(self.i, deck)
        elif k == "L": deck.back()
    def select(self, i, deck): pass


class TextScreen(Screen):
    """Scrollable text, 3 lines at a time. Middle copies it."""
    def __init__(self, title, text):
        self.title, self.lines_, self.top, self.copied = title, wrap20(text), 0, False
    def lines(self):
        n = len(self.lines_)
        pos = f"{self.top + 1}-{min(n, self.top + 3)}/{n}" if n > 3 else ""
        head = split_header("Copied!" if self.copied else self.title, pos)
        body = self.lines_[self.top:self.top + 3]
        return [head] + body + [""] * (3 - len(body))
    def key(self, k, deck):
        if k == "U":
            if self.top == 0: haptic("bump")
            self.top = max(0, self.top - 1)
        elif k == "D":
            if self.top >= len(self.lines_) - 3: haptic("bump")
            self.top = min(max(0, len(self.lines_) - 3), self.top + 1)
        elif k == "C":
            subprocess.run(["pbcopy"], input=" ".join(self.lines_), text=True); self.copied = True; haptic("confirm")
        elif k == "L": deck.back()


class FaceHome(Screen):
    """Root: on the Pocket the board draws her face + creepy lines. Hold LEFT+RIGHT (key M) for the apps."""
    def lines(self): return ["DECKY", "", "  o = apps", ""]          # Uno / fallback
    def key(self, k, deck):
        if k == "M" or (not deck.pocket and k == "C"): deck.push(Home())


class Home(ListScreen):
    def __init__(self):
        super().__init__()
        # (list label, screen, pixel icon id on the Pocket)
        self.entries = [(NOTE + " Music", SpotifyScreen, 0), ("@ Focus", board_app(1, PomodoroScreen), 1), ("o Alarm", board_app(2), 14),
                        (") Night stand", board_app(4), 16), ("$ Claude", CodeScreen, 10), ("% Orders", OrdersScreen, 11),
                        ("~ Idle", board_app(3, IdleScreen), 13), ("> Games", GamesScreen, 9), ("& Person", PersonScreen, 15),
                        (SUN + " Brightness", BrightnessScreen, 4), ("* Quick actions", QuickScreen, 5),
                        ("# Settings", SettingsScreen, 7), ("~ Lock", None, 8)]
    def header(self): return status_header("DECKY")
    def items(self): return [e[0] for e in self.entries]
    def payload(self):
        """Pocket icon carousel: selected index, icon ids, label, status (timer + clock)."""
        self.i = max(0, min(self.i, len(self.entries) - 1))
        status = (("@" if Pomo.phase == "focus" else "~") + f"{int(Pomo.remaining() // 60)}m ") if Pomo.running else ""
        ids = "".join(chr(48 + e[2]) for e in self.entries)            # 10 -> ':' (the board reads c - '0')
        return f"{self.i},{ids},{self.entries[self.i][0][2:]}|{status}{time.strftime('%H:%M')}"
    def select(self, i, deck):
        if self.entries[i][1] is None:                 # Lock icon = back to her face (the passcode lock comes after 1 h idle)
            deck.home(); haptic("off"); return
        deck.push(self.entries[i][1]())
    def key(self, k, deck):
        if k == "M": return
        super().key(k, deck)                           # hold LEFT = back to her face


# ---------------- Pulse: widget cards (streak grid, store pulse) ----------------
def focus_streak():
    """Days in a row (ending today, or yesterday if today has none yet) with at least one focus session."""
    import datetime
    d, n = datetime.date.today(), 0
    if not Pomo.history.get(d.isoformat()): d -= datetime.timedelta(days=1)
    while Pomo.history.get(d.isoformat()): n += 1; d -= datetime.timedelta(days=1)
    return n


def focus_grid(weeks=26):
    """3 hex chars per week, Monday..Sunday at 2 bits each (0 none, 1 = 1, 2 = 2-3, 3 = 4+ sessions)."""
    import datetime
    today = datetime.date.today()
    start = today - datetime.timedelta(days=today.weekday() + 7 * (weeks - 1))
    out = []
    for w in range(weeks):
        v = 0
        for d in range(7):
            day = start + datetime.timedelta(days=7 * w + d)
            c = 0 if day > today else Pomo.history.get(day.isoformat(), 0)
            v |= (0 if c == 0 else 1 if c == 1 else 2 if c < 4 else 3) << (d * 2)
        out.append(f"{v:03x}")
    return "".join(out)


def store_pulse():
    """(orders today, money today, per-store line, orders waiting on you)."""
    n = money = waiting = 0; parts = []
    for st in STORES:
        S = Orders.state.get(st["name"]) or {}
        rows = S.get("today") or []
        live = [r for r in rows if r.get("status") != "cancelled"]
        n += len(live); money += sum(r.get("amount_ugx") or 0 for r in live)
        waiting += sum(1 for r in rows if r.get("status") in ("pending_payment", "pending", "new"))
        parts.append(f"{st['short']} {len(live)}" if S.get("ok") else f"{st['short']} --")
    return n, money, "  ".join(parts), waiting


def ugx_short(v):
    if v >= 1_000_000: return f"UGX {v / 1_000_000:.1f}M"
    return f"UGX {v // 1000}K"


HABITS = (("FOC", "focus", 4), ("H2O", "water", 8), ("MOV", "moved", 6), ("GYM", "workouts", 1), ("STD", "study", 50))


def habit_counts(day):
    """Counts for one day: today live, other days from history.json / pomodoro history."""
    import datetime
    if day == datetime.date.today():
        d = {"water": State.get("water") or 0, "moved": State.get("moved") or 0, "workouts": State.get("workouts") or 0,
             "study": sum((State.get("study") or {}).values())}
    else:
        try:
            with open(HISTORY_FILE) as f: d = json.load(f).get(day.isoformat(), {})
        except (OSError, ValueError): d = {}
    d = dict(d); d["focus"] = Pomo.done_today if day == datetime.date.today() else Pomo.history.get(day.isoformat(), 0)
    return d


def habits_payload(days=21):
    """H|LBL,today,hex|... : 2 bits per day, oldest first, little-endian nibbles (0 none, 1 some, 2 goal met)."""
    import datetime
    today = datetime.date.today()
    counts = [habit_counts(today - datetime.timedelta(days=days - 1 - i)) for i in range(days)]
    rows = []
    for lbl, key, goal in HABITS:
        bits = 0
        for i, c in enumerate(counts):
            v = c.get(key, 0) or 0
            bits |= (0 if v <= 0 else 2 if v >= goal else 1) << (i * 2)
        nibs = "".join("0123456789abcdef"[(bits >> (4 * n)) & 15] for n in range((days * 2 + 3) // 4))
        now = counts[-1].get(key, 0) or 0
        rows.append(f"{lbl},{now}/{goal},{nibs}")
    return "H|" + "|".join(rows)


WORDS = [  # (text <= 63 chars, source)   verses: KJV
    ("I can do all things through Christ which strengtheneth me.", "PHIL 4:13"),
    ("Be still, and know that I am God.", "PSALM 46:10"),
    ("The LORD is my shepherd; I shall not want.", "PSALM 23:1"),
    ("Trust in the LORD with all thine heart.", "PROV 3:5"),
    ("In all thy ways acknowledge him.", "PROV 3:6"),
    ("Be strong and of a good courage.", "JOSHUA 1:9"),
    ("Commit thy works unto the LORD.", "PROV 16:3"),
    ("Whatsoever ye do, do it heartily, as to the Lord.", "COL 3:23"),
    ("The joy of the LORD is your strength.", "NEH 8:10"),
    ("Faith without works is dead.", "JAMES 2:26"),
    ("Cast all your care upon him; for he careth for you.", "1 PETER 5:7"),
    ("With God all things are possible.", "MATT 19:26"),
    ("Let us not be weary in well doing.", "GAL 6:9"),
    ("The hand of the diligent maketh rich.", "PROV 10:4"),
    ("Pray without ceasing.", "1 THESS 5:17"),
    ("Fear thou not; for I am with thee.", "ISAIAH 41:10"),
    ("Joy cometh in the morning.", "PSALM 30:5"),
    ("Delight thyself also in the LORD.", "PSALM 37:4"),
    ("Seek ye first the kingdom of God.", "MATT 6:33"),
    ("This is the day which the LORD hath made.", "PSALM 118:24"),
    ("Go to the ant, thou sluggard; consider her ways.", "PROV 6:6"),
    ("Well done is better than well said.", "FRANKLIN"),
    ("It always seems impossible until it's done.", "MANDELA"),
    ("The secret of getting ahead is getting started.", "MARK TWAIN"),
    ("The impediment to action advances action.", "MARCUS AURELIUS"),
    ("Fortune favors the bold.", "VIRGIL"),
    ("Done is better than perfect.", "SANDBERG"),
    ("You miss 100% of the shots you don't take.", "GRETZKY"),
    ("Hard work beats talent when talent doesn't work hard.", "TIM NOTKE"),
    ("Discipline equals freedom.", "JOCKO WILLINK"),
    ("Stay hungry, stay foolish.", "STEVE JOBS"),
    ("Focus on being productive instead of busy.", "TIM FERRISS"),
    ("Action is the foundational key to all success.", "PICASSO"),
    ("Make it work, make it right, make it fast.", "KENT BECK"),
    ("Dream big. Start small. Act now.", "ROBIN SHARMA"),
]


class IdleScreen(Screen):
    """Motivation: short verses and quotes, typed out by the Pocket. New one every 12 s; tap left/right = prev/next."""
    title = "IDLE"
    noface = True
    EVERY, PAUSE = 12, 45
    def __init__(self):
        self.order = list(range(len(WORDS))); random.shuffle(self.order)
        self.i, self.shown_at, self.touched = 0, time.time(), 0
    def current(self): return WORDS[self.order[self.i % len(self.order)]]
    def payload(self):
        now = time.time()
        if now - self.touched > self.PAUSE and now - self.shown_at > self.EVERY:
            self.i += 1; self.shown_at = now
        text, src = self.current()
        clean = lambda t: ascii20(t, 0).replace("|", "/")
        return f"V|{clean(text)}|{clean(src)}"
    def lines(self):                                    # Uno / fallback
        text, src = self.current(); w = wrap20(text)[:3]
        return w + [""] * (3 - len(w)) + [src[:20]]
    def key(self, k, deck):
        if k in ("U", "D", "R", "C"):
            self.i = (self.i + (-1 if k == "U" else 1)) % len(self.order); haptic("tick")
            self.touched = self.shown_at = time.time()
        elif k == "L": deck.back()


class LocalAppScreen(Screen):
    """An app the Pocket runs by itself (1 Focus, 2 Alarm, 3 Idle, 4 Night stand). Hold middle on the board = leave."""
    noface = True
    NAMES = {1: "FOCUS", 2: "ALARM", 3: "IDLE", 4: "NIGHT STAND"}
    def __init__(self, app): self.app = app; self.title = self.NAMES.get(app, "APP")
    def lines(self): return [self.title, "  runs on the Pocket", "", "hold o = home"]
    def key(self, k, deck): deck.back()


def board_app(app, fallback=None):
    """Home factory: the Pocket runs it; an Uno gets the old Mac screen (or a note)."""
    return lambda: LocalAppScreen(app) if pocket() else (fallback() if fallback else LocalAppScreen(app))


DQ = ["Drink 2 glasses of water before noon", "Walk 15 minutes outside", "Do 30 squats", "Read 10 pages",
      "Call or text someone you love", "Pray or reflect for 5 minutes", "Clean your desk", "Learn one new word and use it",
      "Post one product on Instagram", "Reply to every unread customer message", "No sugar today", "Stretch for 5 minutes",
      "Write 3 things you're grateful for", "Do 20 push-ups", "Plan tomorrow in 3 lines", "Sleep before midnight",
      "Eat a fruit with every meal", "Take a 10-minute phone-free walk", "Ask a customer for a review", "Revise one past exam question",
      "Send one cold message for a business", "Tidy your phone home screen", "Hold a 1-minute plank", "Compliment someone sincerely",
      "Back up your files", "No soda today", "Watch one tutorial and take notes", "Write one idea for a new product",
      "Finish one task you've been avoiding", "Read one Bible chapter"]   # same list + rule as the Pocket (pocket.ino DQ[])


def dq_text():
    t = time.localtime()
    key = (t.tm_year % 100) * 400 + (t.tm_yday - 1)
    return DQ[(key * 7919) % len(DQ)]


def dq_complete(from_board=False):
    if State.get("dq_done"): return False
    State.set("dq_done", True); award(50, "daily quest"); cheer()
    if not from_board and Live.deck and Live.deck.pocket: Live.deck.write("@I1\n")
    return True


class DailyQuestScreen(TextScreen):
    def __init__(self): super().__init__("* DAILY QUEST", dq_text() + ("   DONE +50 XP" if State.get("dq_done") else "   o = done"))
    def key(self, k, deck):
        if k == "C":
            if dq_complete(): self.lines_ = wrap20(dq_text() + "   DONE +50 XP"); feel("levelup")
        else: super().key(k, deck)


class PersonScreen(ListScreen):
    """You: one-tap logging + level. Tap middle on a + line to log it."""
    title = "PERSON"
    def header(self):
        lvl = level_of(State.get("xp_total") or 0)[0]
        return split_header("PERSON", f"LV {lvl} HP {hp_now()}")
    def items(self):
        st = sum((State.get("study") or {}).values())
        return [("* Quest done!" if State.get("dq_done") else "* Daily quest"), f"+ Water      {State.get('water') or 0}/{CFG['water_goal']}", f"+ Move       {State.get('moved') or 0}/{CFG['move_goal']}",
                f"+ Workout    {State.get('workouts') or 0}", f"+ 10 push-ups {State.get('pushups') or 0}", f"+ Study 25m  {st}m",
                "Status", "Today's quests"]
    def select(self, i, deck):
        if i == 0: deck.push(DailyQuestScreen()); return
        i -= 1
        if i == 0: n = State.add("water"); award(5, "water"); self.flash(f"Water {n}/{CFG['water_goal']}")
        elif i == 1: n = State.add("moved"); State.set("moved_at", time.time()); award(10, "move"); self.flash(f"Moved {n}/{CFG['move_goal']}")
        elif i == 2: State.add("workouts"); award(40, "workout"); cheer(); self.flash("Workout logged!")
        elif i == 3: n = State.add("pushups", 10); award(10, "push-ups"); self.flash(f"Push-ups {n}")
        elif i == 4:
            st = State.get("study") or {}; st["Study"] = st.get("Study", 0) + 25; State.set("study", st); award(25, "study"); self.flash("+25 min study")
        elif i == 5: deck.push(StatusScreen()); return
        elif i == 6: deck.push(QuestsToday()); return
        feel("pop")


class PulseScreen(Screen):
    """Widget cards drawn by the Pocket. They rotate every 8 s; tap left/right flips (and pauses rotation 1 min)."""
    title = "PULSE"
    CARDS = ("habits", "streak", "store")
    ROTATE, PAUSE = 8, 60
    def __init__(self): self.i, self.shown_at, self.touched = 0, time.time(), 0
    def payload(self):
        now = time.time()
        if now - self.touched > self.PAUSE and now - self.shown_at > self.ROTATE:
            self.i = (self.i + 1) % len(self.CARDS); self.shown_at = now
        card = self.CARDS[self.i]
        if card == "habits": return habits_payload()
        if card == "streak":
            import datetime
            return f"S|{Pomo.done_today}|FOCUS TODAY|{focus_streak()}D|STREAK|{focus_grid()}|{datetime.date.today().weekday()}"
        n, money, line, waiting = store_pulse()
        return f"P|{n}|ORDERS|{ugx_short(money)}|{line}|{waiting}|WAITING|{time.strftime('%H:%M')}"
    def lines(self):                                    # Uno / fallback text
        if self.CARDS[self.i] == "habits":
            c = habit_counts(__import__("datetime").date.today())
            return ["HABITS TODAY", f"FOC {c['focus']}/4 H2O {c['water']}/8", f"MOV {c['moved']}/6 GYM {c['workouts']}/1", f"STD {c['study']}/50m"]
        if self.CARDS[self.i] == "streak":
            return [split_header("FOCUS", f"{focus_streak()}d streak"), f"Today: {Pomo.done_today} sessions", "", "<> next card"]
        n, money, line, waiting = store_pulse()
        return [split_header("STORES", time.strftime("%H:%M")), f"{n} orders {ugx_short(money)}", line[:20], f"{waiting} waiting" if waiting else "all clear"]
    def key(self, k, deck):
        if k in ("U", "D", "R", "C"):
            self.i = (self.i + (-1 if k == "U" else 1)) % len(self.CARDS); haptic("tick")
            self.touched = self.shown_at = time.time()
        elif k == "L": deck.back()


# ---------------- Music ----------------
class SpotifyScreen(Screen):
    glyphs = "bars"
    needs = ("spotify", "volume")
    def __init__(self):
        self.toast, self.toast_until = "", 0
        self.hint_until = time.time() + 5
        self.levels = [0.0] * 20
        Cache.spotify_t = 0; Cache.volume_t = 0
    def meter(self):
        """Animated 20-band sound profile: bass-heavy, with a ~118 bpm pulse. Flat when paused."""
        t = time.time()
        playing = Cache.spotify[0] == "playing"
        beat = max(0.0, math.cos(t * 2 * math.pi * 118 / 60)) ** 6
        out = ""
        for i in range(20):
            target = (0.85 - 0.45 * (i / 19)) * (0.45 + 0.55 * random.random()) + 0.35 * beat * (1 - i / 25) if playing else 0.0
            self.levels[i] = max(target, self.levels[i] * 0.6)
            h = round(min(1.0, self.levels[i]) * 7)
            out += chr(h) if h else ("_" if not playing else " ")
        return out
    def flash(self, m): self.toast, self.toast_until = m, time.time() + 1.2
    def payload(self):
        """Pocket music screen: state|pos|dur|vol|title|artist|toast."""
        state, _, track, artist = Cache.spotify
        st = {"playing": "p", "paused": "s"}.get(state, "c")
        pos, dur, at = Cache.spot_pos
        if st == "p": pos += time.time() - at
        vol, muted = Cache.volume
        toast = self.toast if time.time() < self.toast_until else ""
        clean = lambda t, n: ascii20(t, n).replace("|", "/")
        return f"{st}|{int(pos)}|{int(dur)}|{0 if muted else vol}|{clean(track, 46)}|{clean(artist, 30)}|{clean(toast, 20)}"
    def lines(self):
        state, _, track, artist = Cache.spotify
        if state == "?": return [NOTE + " Music", "", "  loading...", ""]
        if state == "closed": return [NOTE + " Music", "Spotify is closed", "o = open + play", "hold < = back"]
        vol, muted = Cache.volume
        info = time.strftime("%H:%M") + ("muted" if muted else f"vol {vol}").rjust(15)
        now = time.time()
        if now < self.toast_until: foot = self.toast
        elif now < self.hint_until: foot = "tap -/+ vol hold skip" if pocket() else "<>skip v^ vol o=play"
        else: foot = self.meter()
        return [marquee(track), artist[:20], info, foot]
    def setvol(self, delta):
        v, _ = Cache.volume
        new = max(0, min(100, round(v / 5) * 5 + delta))
        if new in (0, 100): haptic("bump")
        Cache.volume = (new, False); Cache.volume_t = time.time() + 1.5
        do(lambda: osa(f"set volume output volume {new} without output muted"))
        self.flash(f"volume {new}")
    def key(self, k, deck):
        state, vol, track, artist = Cache.spotify
        if state == "closed" and k == "C":
            do(lambda: osa('tell application "Spotify" to play')); self.flash("opening Spotify..."); haptic("confirm")
        elif state == "closed" and k == "L": deck.back()
        elif k == "C":
            Cache.spotify = ("paused" if state == "playing" else "playing", vol, track, artist)
            Cache.spotify_t = time.time() + 0.6
            do(lambda: spotify("toggle")); self.flash("play / pause"); haptic("off" if state == "playing" else "on")
        elif k == "R": do(lambda: spotify("next")); self.flash("next >>"); Cache.spotify_t = time.time() - 0.4; haptic("confirm")
        elif k == "L": do(lambda: spotify("prev")); self.flash("<< previous"); Cache.spotify_t = time.time() - 0.4; haptic("confirm")
        elif k == "D": self.setvol(+5)          # Pocket: tap right = louder
        elif k == "U": self.setvol(-5)          #         tap left  = quieter


# ---------------- Brightness ----------------
class BrightnessScreen(Screen):
    def __init__(self): self.saved = None; self.v = DISPLAY.get()
    def set(self, v): self.v = max(0.0, min(1.0, v)); DISPLAY.set(self.v)
    def lines(self):
        if pocket(): return [SUN + " Brightness", big(f"{round(self.v * 100)}%"), "", barrow(self.v)]
        return [(SUN + " Brightness").ljust(15) + f"{round(self.v * 100):4d}%", bar(self.v), "", "v^ adjust o=dim/max"]
    def key(self, k, deck):
        snap = lambda v: max(0.0, min(1.0, round(v * 20) / 20))
        if k in "UD":
            old = snap(self.v); new = snap(old + (0.05 if k == "D" else -0.05))     # Pocket: right = brighter
            if new == old or new in (0.0, 1.0): haptic("bump")
            self.set(new)
        elif k == "C":
            if self.v > 0.25: self.saved = self.v; self.set(0.15)
            else: self.set(self.saved or 1.0)
            haptic("confirm")
        elif k == "L": deck.back()


# ---------------- Notifications ----------------
class NotificationsScreen(ListScreen):
    title = BELL + " Notifications"
    def __init__(self):
        super().__init__(); self.data = notifications(); self.last = time.time()
    def tick(self):
        if time.time() - self.last > 5: self.data = notifications(); self.last = time.time()
    def lines(self):
        if self.data is None:
            return [BELL + " Notifications", "Needs Full Disk", "Access for Terminal", "o = open setting"]
        return super().lines()
    def items(self): return [f"{n['app'][:8]}:{n['title'] or n['body']}"[:19] for n in (self.data or [])]
    def key(self, k, deck):
        if self.data is None:
            if k == "C": subprocess.run(["open", "x-apple.systempreferences:com.apple.preference.security?Privacy_AllFiles"])
            elif k == "L": deck.back()
            return
        super().key(k, deck)
    def select(self, i, deck):
        n = self.data[i]
        deck.push(TextScreen(f"{n['app'][:12]} {ago(n['when'])}", n["title"] + " - " + n["body"]))


# ---------------- Focus (Pomodoro, runs on the Mac, survives screen changes) ----------------
POMO_FILE = os.path.join(HERE, "pomodoro.json")


class Pomo:
    FOCUS, BREAK, LONG = 25 * 60, 5 * 60, 15 * 60
    phase, running, ends_at, left = "focus", False, 0.0, 25 * 60
    streak = 0
    done_today, day = 0, ""
    label = ""                      # e.g. an exam code when started from the study coach
    board = False                   # the Pocket runs the timer (events come as @E...)
    history = {}                    # "YYYY-MM-DD" -> focus sessions done that day

    @classmethod
    def load(cls):
        try:
            with open(POMO_FILE) as f: d = json.load(f)
            cls.history = d.get("history", {})
            if d.get("day") == time.strftime("%Y-%m-%d"): cls.done_today, cls.day = d.get("done", 0), d["day"]
            if cls.done_today: cls.history[cls.day] = max(cls.history.get(cls.day, 0), cls.done_today)
        except (OSError, ValueError): pass

    @classmethod
    def save(cls):
        cls.day = time.strftime("%Y-%m-%d")
        try:
            cls.history[cls.day] = cls.done_today
            with open(POMO_FILE, "w") as f: json.dump({"day": cls.day, "done": cls.done_today, "history": cls.history}, f)
        except OSError: pass

    @classmethod
    def length(cls): return {"focus": cls.FOCUS, "break": cls.BREAK, "long": cls.LONG}[cls.phase]
    @classmethod
    def remaining(cls): return max(0, cls.ends_at - time.time()) if cls.running else cls.left

    @classmethod
    def toggle(cls):
        if cls.running: cls.left, cls.running = cls.remaining(), False
        else: cls.ends_at, cls.running = time.time() + cls.left, True

    @classmethod
    def start(cls, label=""):
        cls.label, cls.phase, cls.left = label, "focus", cls.FOCUS
        cls.ends_at, cls.running = time.time() + cls.left, True

    @classmethod
    def reset(cls):
        cls.left = cls.length()
        if cls.running: cls.ends_at = time.time() + cls.left

    @classmethod
    def add(cls, secs):
        if cls.running: cls.ends_at += secs
        else: cls.left += secs

    @classmethod
    def advance(cls, deck=None, finished=True):
        if cls.phase == "focus":
            if finished:
                if time.strftime("%Y-%m-%d") != cls.day: cls.done_today = 0
                cls.done_today += 1; cls.streak += 1; cls.save(); cheer(); award(25, "focus")
                if cls.label:
                    st = State.get("study") or {}; st[cls.label] = st.get(cls.label, 0) + 25; State.set("study", st)
            cls.phase = "long" if cls.streak >= 4 else "break"
            if cls.phase == "long": cls.streak = 0
            msg = ("Break time!", "15 min, walk around" if cls.phase == "long" else "5 min, stand up")
            pattern = "break"
            State.set("moved_at", time.time() + cls.length())     # the break counts as moving
        else:
            cls.phase = "focus"; msg = ("Focus time", (cls.label + ": " if cls.label else "") + "25 min, phone away"); pattern = "focus"
        cls.left = cls.length()
        if cls.running: cls.ends_at = time.time() + cls.left
        if deck:
            deck.show_banner("Focus", *msg)
            feel(pattern)

    warned = 0.0
    @classmethod
    def update(cls, deck):
        if cls.board: return
        if cls.running and cls.phase == "focus" and 0 < cls.ends_at - time.time() <= 60 and cls.warned != cls.ends_at:
            cls.warned = cls.ends_at; sound("warn")
        if cls.running and time.time() >= cls.ends_at: cls.advance(deck)


class PomodoroScreen(Screen):
    def lines(self):
        P = Pomo
        label = {"focus": "FOCUS", "break": "BREAK", "long": "LONG BREAK"}[P.phase]
        if P.phase == "focus" and P.label: label = P.label
        rem = P.remaining()
        frac = 1 - rem / P.length()
        if pocket():
            blink = (not P.running) and int(time.time() * 2) % 2
            return [split_header("@ " + label, f"{P.done_today}*"), big("" if blink else mmss(rem)), "", barrow(frac)]
        m, sec = divmod(int(rem + 0.999), 60)
        return ["Focus" + label.rjust(15), f"  {m:02d}:{sec:02d}".ljust(11) + ("" if P.running else "paused").rjust(9),
                (FULL * int(frac * 20)).ljust(20, "."), f"o {'pause' if P.running else 'start'} >skip {P.done_today:>2}*"]
    def key(self, k, deck):
        if k == "C": Pomo.toggle(); haptic("on" if Pomo.running else "off")
        elif k == "D": Pomo.advance(deck, finished=False)
        elif k == "U": Pomo.reset(); haptic("bump")
        elif k == "R": Pomo.add(5 * 60); haptic("confirm")
        elif k == "L": deck.back()


# ---------------- Claude (the Mac relays to `claude -p`; answers fit the tiny screen) ----------------
CLAUDE_BIN = os.path.expanduser("~/.local/bin/claude")
ASK_PERSONA = ("You are Claude, the user's pocket assistant, shown on a tiny 20x4 character screen. "
               "The user lives in Kampala, Uganda, studies at ISBAT University and runs several small online businesses. "
               "Plain ASCII only, no markdown, no emoji, no lists with symbols. Be direct and useful. "
               "Hard limit: 220 characters unless told otherwise.")


def kampala_weather():
    try:
        import urllib.request
        url = ("https://api.open-meteo.com/v1/forecast?latitude=0.3476&longitude=32.5825&current=temperature_2m,weather_code"
               "&daily=precipitation_probability_max,temperature_2m_max&timezone=Africa%2FKampala&forecast_days=1")
        d = json.load(urllib.request.urlopen(url, timeout=6))
        return (f"{d['current']['temperature_2m']}C now (WMO code {d['current']['weather_code']}), "
                f"high {d['daily']['temperature_2m_max'][0]}C, rain chance {d['daily']['precipitation_probability_max'][0]}%")
    except Exception:
        return "unavailable"


def clipboard():
    try: return subprocess.run(["pbpaste"], capture_output=True, text=True, timeout=3).stdout.strip()[:4000]
    except Exception: return ""


def ask_claude(prompt, limit=220):
    r = subprocess.run([CLAUDE_BIN, "-p", "--model", "haiku", "--tools", "", "--system-prompt",
                        ASK_PERSONA.replace("220", str(limit)), prompt],
                       capture_output=True, text=True, timeout=90)
    out = r.stdout.strip()
    if not out: raise RuntimeError((r.stderr.strip().splitlines() or ["no answer"])[-1])
    return out


def exams_upcoming():
    out = []
    for e in CFG.get("exams", []):
        try: t = time.mktime(time.strptime(e["when"], "%Y-%m-%d %H:%M"))
        except (KeyError, ValueError): continue
        if t > time.time() - 3 * 3600: out.append(dict(e, t=t))
    return sorted(out, key=lambda e: e["t"])


def until(t):
    s = max(0, int(t - time.time())); d, s = divmod(s, 86400); h, s = divmod(s, 3600); m = s // 60
    return f"{d}d {h}h" if d else f"{h}h {m}m" if h else f"{m}m"


def exam_summary():
    ex = exams_upcoming()
    return "; ".join(f"{e['code']} {e['name']} in {until(e['t'])} ({e['when']})" for e in ex) or "none scheduled"


def brief_prompt():
    return ("Write my morning brief. It is " + time.strftime("%A %d %B %Y, %H:%M") + " in Kampala. "
            f"Weather: {kampala_weather()}. Upcoming exams: {exam_summary()}. "
            f"Goals today: {CFG['water_goal']} glasses of water, {CFG['move_goal']} movement breaks, 4 focus blocks. "
            "In 4-5 short plain sentences: the weather in a few words, the most urgent exam and exactly what to revise first, "
            "one workout idea, and a one-line push. Then a line 'TO DO:' with 3-5 numbered short tasks for today "
            "(exam revision, focus blocks, business follow-ups). Under 600 characters.")


def local_brief():
    ex = exams_upcoming()
    nxt = f"Next exam: {ex[0]['code']} {ex[0]['name']} in {until(ex[0]['t'])}. " if ex else ""
    return (time.strftime("%A %d %B. ") + f"Kampala: {kampala_weather()}. " + nxt
            + f"TO DO: 1) 4 focus blocks 2) {CFG['water_goal']} glasses of water 3) revise for the next exam 4) check orders. (Claude was unreachable.)")


class AnswerScreen(TextScreen):
    """Asks Claude in the background, then scrolls the answer."""
    def __init__(self, name, build):
        super().__init__("Claude", "")
        self.name, self.state, self.started, self.auto_copy = name, "thinking", time.time(), False
        threading.Thread(target=self._run, args=(build,), daemon=True).start()
    def _run(self, build):
        try:
            prompt, limit, self.auto_copy = build()
            if "clip" in self.name.lower() and not prompt.split("\n\n", 1)[-1].strip():
                raise RuntimeError("Clipboard is empty. Copy some text first.")
            text = to_ascii(ask_claude(prompt, limit))
            if self.auto_copy: subprocess.run(["pbcopy"], input=text, text=True); self.copied = True
            self.lines_ = wrap20(text); self.state = "done"
            feel("done")
        except Exception as e:
            self.lines_ = wrap20(str(e))[:6]; self.state = "error"; feel("error")
    def lines(self):
        if self.state == "thinking":
            dots = "." * (int((time.time() - self.started) * 3) % 4)
            return [split_header("? " + self.name[:13], f"{int(time.time() - self.started)}s"), "", "  thinking" + dots, ""]
        return super().lines()
    def key(self, k, deck):
        if self.state == "thinking":
            if k == "L": deck.back()
            return
        super().key(k, deck)


class Brief:
    busy = False

    @classmethod
    def due(cls):
        now = time.strftime("%H:%M")
        return State.get("brief_day") != time.strftime("%Y-%m-%d") and CFG["brief_time"] <= now < "12:00"

    @classmethod
    def loop(cls):
        while True:
            try:
                if Live.deck and cls.due() and not cls.busy: cls.make(announce=True)
            except Exception as e:
                print("brief failed:", e)
            time.sleep(20)

    @classmethod
    def make(cls, announce=False):
        cls.busy = True
        try:
            try: text = to_ascii(ask_claude(brief_prompt(), 600))
            except Exception as e: print("brief: claude failed:", e); text = local_brief()
            State.set("brief_text", text); State.set("brief_day", time.strftime("%Y-%m-%d"))
            print("morning brief ready")
        finally:
            cls.busy = False
        d = Live.deck
        if announce and d: d.announce_brief()


class BriefScreen(TextScreen):
    def __init__(self):
        super().__init__(SUN + " Brief", State.get("brief_text") or "No brief yet today.")
        self.loading = Brief.busy
    def lines(self):
        if self.loading:
            if not Brief.busy:
                self.loading = False; self.lines_ = wrap20(State.get("brief_text") or "No brief yet."); self.top = 0
            else:
                return [SUN + " Morning brief", "", "  writing it" + "." * (int(time.time() * 3) % 4), ""]
        return super().lines()


ASKS = [
    ("Explain clipboard", lambda: ("Explain this simply, like to a smart student:\n\n" + clipboard(), 300, False)),
    ("Summarize clip", lambda: ("Summarize in 2-3 short sentences:\n\n" + clipboard(), 240, False)),
    ("Draft reply (clip)", lambda: ("Write a short friendly reply I can send to this message. Output only the reply:\n\n"
                                     + clipboard(), 300, True)),
    ("Ask clipboard", lambda: ("Answer this question:\n\n" + clipboard(), 300, False)),
    ("Focus tip", lambda: ("One sharp, practical focus tip for a founder-student juggling many projects.", 160, False)),
]


class ClaudeScreen(ListScreen):
    title = "? Ask Claude"
    def items(self):
        has = State.get("brief_day") == time.strftime("%Y-%m-%d")
        return ["Morning brief" + ("" if has else "  new"), "Brief me now"] + [a[0] for a in ASKS]
    def select(self, i, deck):
        if i == 0:
            if State.get("brief_day") != time.strftime("%Y-%m-%d") and not Brief.busy:
                Brief.busy = True; threading.Thread(target=Brief.make, daemon=True).start()
            deck.push(BriefScreen())
        elif i == 1:
            deck.push(AnswerScreen("Brief me", lambda: (brief_prompt(), 420, False)))
        else:
            deck.push(AnswerScreen(*ASKS[i - 2]))


# ---------------- Coach ----------------
class CoachScreen(ListScreen):
    title = "! Coach"
    def items(self):
        ex = exams_upcoming()
        return [f"Day          {DayCoach.score():>3}%",
                "Study" + (f"{ex[0]['code'][3:]} {until(ex[0]['t'])}".rjust(14) if ex else ""),
                f"Fitness      {State.get('workouts')} done",
                "Trading      demo"]
    def select(self, i, deck):
        deck.push([DayCoach, StudyCoach, FitnessCoach, TradeCoach][i]())


# -- day coach: water, movement, focus, a plan, an evening check-in --
class DayCoach(ListScreen):
    @staticmethod
    def score():
        parts = [min(1, State.get("water") / max(1, CFG["water_goal"])), min(1, State.get("moved") / max(1, CFG["move_goal"])),
                 min(1, Pomo.done_today / 4)]
        return round(100 * sum(parts) / len(parts))
    def header(self): return split_header("Day coach", f"{self.score()}%")
    def items(self):
        return [f"Water   {State.get('water')}/{CFG['water_goal']}  +1", f"Moved   {State.get('moved')}/{CFG['move_goal']}  +1",
                f"Focus   {Pomo.done_today}/4", "Plan my day", "Coach me"]
    def select(self, i, deck):
        if i == 0:
            n = State.add("water"); feel("pop"); award(5, "water")
            if n == CFG["water_goal"]: feel("done"); cheer(); self.flash("Water goal hit!")
            else: self.flash(f"Glass {n} logged")
        elif i == 1:
            n = State.add("moved"); State.set("moved_at", time.time()); feel("pop"); award(10, "move")
            if n == CFG["move_goal"]: feel("done"); cheer(); self.flash("Move goal hit!")
            else: self.flash(f"Move {n} logged")
        elif i == 2: deck.push(PomodoroScreen())
        elif i == 3:
            deck.push(AnswerScreen("Plan my day", lambda: (
                "Plan my day in 3 numbered priorities (1) 2) 3)), most important first, each under 60 characters. "
                f"Context: {time.strftime('%A %H:%M')}. Exams: {exam_summary()}. This morning's brief: {State.get('brief_text') or 'none'}.", 260, False)))
        elif i == 4:
            deck.push(AnswerScreen("Coach me", lambda: (
                f"Be my blunt but kind day coach. It is {time.strftime('%H:%M')}. Today so far: water {State.get('water')}/{CFG['water_goal']}, "
                f"movement breaks {State.get('moved')}/{CFG['move_goal']}, focus blocks {Pomo.done_today}/4, push-ups {State.get('pushups')}, "
                f"study minutes {State.get('study')}. Exams: {exam_summary()}. Say how I'm doing and the single next action.", 260, False)))


def battery():
    """(percent, on_charger) from pmset, or None on a Mac without a battery."""
    try: out = subprocess.run(["pmset", "-g", "batt"], capture_output=True, text=True, timeout=5).stdout
    except Exception: return None
    import re
    m = re.search(r"(\d+)%", out)
    if not m: return None
    return int(m.group(1)), "AC Power" in out


def chimes():
    """Hourly chime and Mac battery alerts."""
    last_hour, last = None, battery()
    warned = set()
    while True:
        time.sleep(20)
        d = Live.deck
        lt = time.localtime()
        if lt.tm_min == 0 and lt.tm_hour != last_hour:
            last_hour = lt.tm_hour
            if d and CFG["hourly"] and 8 <= lt.tm_hour <= 21: sound("hour")
        b = battery()
        if not b or not d or not CFG["battery"]: last = b or last; continue
        pct, ac = b
        if last and ac != last[1]:
            sound("plug" if ac else "unplug"); haptic("pop")
        if ac: warned.clear()
        if ac and pct >= 100 and last and last[0] < 100:
            d.show_banner("Mac", "Battery full", "100%. You can unplug."); sound("full")
        for lvl in (20, 10):
            if not ac and pct <= lvl and lvl not in warned:
                warned.add(lvl); d.show_banner("Mac", f"Battery {pct}%", "Plug in the charger"); sound("lowbatt", force=lvl == 10); haptic("nudge")
                break
        last = b


def nudger():
    """Gentle reminders while the deck is connected: water pace, stand up, evening check-in."""
    while True:
        time.sleep(60)
        d = Live.deck
        if not d or not CFG.get("nudges", True): continue
        try:
            now, hm = time.time(), time.strftime("%H:%M")
            if "08:00" <= hm < "21:00" and not quiet_now():
                lt = time.localtime(); mins = (lt.tm_hour - 8) * 60 + lt.tm_min
                water, goal = State.get("water"), CFG["water_goal"]
                if water < goal * mins / 780 - 1 and now - State.get("nudged_water") > 90 * 60:
                    State.set("nudged_water", now); d.show_banner("Coach", "Drink some water", f"{water}/{goal} so far. Log it in Coach"); feel("nudge")
                    continue
                focusing = Pomo.running and Pomo.phase == "focus"
                since = now - max(State.get("moved_at"), State.get("nudged_move"), now - mins * 60)
                if not focusing and since > 75 * 60:
                    State.set("nudged_move", now); d.show_banner("Coach", "Stand up + stretch", "1 minute. Log it as a move"); feel("nudge")
                    continue
            if "21:00" <= hm < "21:30" and not State.get("evening"):
                State.set("evening", True); d.show_banner("Coach", "Evening check-in", "Coach > Day > Coach me"); feel("nudge")
        except Exception as e:
            print("nudge failed:", e)


# -- study coach: exam countdowns, study blocks, quiz cards --
class StudyCoach(ListScreen):
    def header(self):
        total = sum((State.get("study") or {}).values())
        return split_header("Study coach", f"{total}m today")
    def items(self):
        ex = exams_upcoming()
        if not ex: return ["No exams set", "edit mac/decky.json"]
        return [f"{e['code'][3:]} {e['name'][:7]:<7}" + until(e["t"]).rjust(7) for e in ex] + ["Quiz me: next exam"]
    def select(self, i, deck):
        ex = exams_upcoming()
        if not ex: return
        if i < len(ex): deck.push(ExamScreen(ex[i]))
        else: deck.push(QuizScreen(ex[0]))


class ExamScreen(Screen):
    def __init__(self, e): self.e, self.hint_until = e, time.time() + 4
    def lines(self):
        e = self.e
        studied = (State.get("study") or {}).get(e["code"], 0)
        head = split_header(f"{e['code']} {e['name']}", "")
        if pocket():
            foot = "o study  v quiz" if time.time() < self.hint_until else barrow(studied / 120)
            return [head, big(until(e["t"])), "", foot]
        return [head, "in " + until(e["t"]), f"studied {studied}m today", "o study 25m  v quiz"]
    def key(self, k, deck):
        if k == "C":
            Pomo.start(self.e["code"]); feel("on"); deck.back(); deck.push(PomodoroScreen())
        elif k == "D": deck.push(QuizScreen(self.e))
        elif k == "L": deck.back()


class QuizScreen(TextScreen):
    """One exam-style question at a time. Middle: show answer, then the next question."""
    def __init__(self, e):
        super().__init__(f"Quiz {e['code'][3:]}", "")
        self.e, self.q, self.a, self.state, self.n = e, "", "", "thinking", 0
        self.ask()
    def ask(self):
        self.state, self.started, self.n = "thinking", time.time(), self.n + 1
        threading.Thread(target=self._run, daemon=True).start()
    def _run(self):
        try:
            seed = random.randint(1, 10000)
            text = to_ascii(ask_claude(
                f"Course {self.e['code']} {self.e['name']} (ISBAT University). Topics: {self.e['topics']}. "
                f"Write ONE short exam-style question (variation #{seed}, pick a random topic) and its answer. "
                "Format exactly: Q: <question> A: <answer>", 300))
            q, _, a = text.partition("A:")
            self.q, self.a = q.replace("Q:", "").strip(), a.strip() or "(no answer given)"
            self.lines_, self.top, self.state = wrap20(self.q), 0, "question"
            feel("pop")
        except Exception as e:
            self.lines_, self.state = wrap20(str(e))[:6], "error"; feel("error")
    def lines(self):
        if self.state == "thinking":
            return [self.title, "", "  thinking" + "." * (int((time.time() - self.started) * 3) % 4), ""]
        rows = super().lines()
        rows[0] = split_header(("Answer " if self.state == "answer" else "Q") + f"{self.n}", rows[0][-7:].strip())
        return rows
    def key(self, k, deck):
        if k == "C":
            if self.state == "question": self.lines_, self.top, self.state = wrap20("A: " + self.a), 0, "answer"; feel("cleared"); award(5, "quiz")
            elif self.state in ("answer", "error"): self.ask()
        elif k == "L": deck.back()
        elif self.state != "thinking": super().key(k, deck)


# -- fitness coach: interval workouts, push-ups, run timer --
WORKOUT_7 = ["Jumping jacks", "Wall sit", "Push-ups", "Crunches", "Step-ups", "Squats", "Triceps dips", "Plank",
             "High knees", "Lunges", "Push-up rotate", "Side plank"]
STRETCHES = ["Neck rolls", "Shoulder rolls", "Chest opener", "Side bend", "Hamstring reach", "Hip flexor"]


class FitnessCoach(ListScreen):
    def header(self): return split_header("Fitness coach", f"{State.get('workouts')} done")
    def items(self): return ["7-min workout", "Stretch 3 min", f"Push-ups   {State.get('pushups')} today", "Run timer"]
    def select(self, i, deck):
        if i == 0: deck.push(IntervalScreen("7-min", [(m, 30, "work") for m in WORKOUT_7], rest=10))
        elif i == 1: deck.push(IntervalScreen("Stretch", [(m, 30, "work") for m in STRETCHES], rest=0))
        elif i == 2: deck.push(PushupScreen())
        elif i == 3: deck.push(RunScreen())


class IntervalScreen(Screen):
    def __init__(self, name, moves, rest):
        self.name, self.plan = name, []
        for j, (m, secs, kind) in enumerate(moves):
            self.plan.append((m, secs, "work"))
            if rest and j < len(moves) - 1: self.plan.append(("Rest: next " + moves[j + 1][0], rest, "rest"))
        self.moves = len(moves)
        self.i, self.running, self.started, self.ends, self.left, self.done, self.beeped = 0, False, False, 0, 0, False, -1
    @property
    def noface(self): return self.started and not self.done
    def move_no(self): return sum(1 for p in self.plan[: self.i + 1] if p[2] == "work")
    def begin(self, i):
        self.i = i; label, secs, kind = self.plan[i]
        self.ends, self.left, self.beeped = time.time() + secs, secs, -1
        feel("cue" if kind == "work" else "cue_rest")
    def remaining(self): return max(0, self.ends - time.time()) if self.running else self.left
    def tick(self):
        if not self.running: return
        rem = self.remaining()
        s = int(rem + 0.999)
        if self.plan[self.i][2] == "work" and s in (3, 2, 1) and s != self.beeped: self.beeped = s; feel("count")
        if rem <= 0:
            if self.i + 1 < len(self.plan): self.begin(self.i + 1)
            else:
                self.running, self.done = False, True
                State.add("workouts"); feel("cue_end"); cheer(); award(40, "workout")
    def lines(self):
        if self.done:
            return [f"{self.name} done!", big("NICE"), "", "any key = back"] if pocket() else [f"{self.name} done!", "", "  Nice work.", "any key = back"]
        if not self.started:
            return [f"{self.name} workout", big("READY"), "", f"o start  {self.moves} moves"]
        label, secs, kind = self.plan[self.i]
        rem = self.remaining()
        head = split_header(label if kind == "work" else "Rest", f"{self.move_no()}/{self.moves}")
        if not pocket(): return [head, f"  {mmss(rem)}", bar(1 - rem / secs), "o pause  v skip"]
        foot = ("next: " + label[11:])[:20] if kind == "rest" else barrow(1 - rem / secs)
        if not self.running: foot = "paused  o resume"
        return [head, big(str(int(rem + 0.999))), "", foot]
    def key(self, k, deck):
        if self.done: deck.back(); return
        if k == "C":
            if not self.started: self.started = self.running = True; self.begin(0)
            elif self.running: self.left, self.running = self.remaining(), False; haptic("off")
            else: self.ends, self.running = time.time() + self.left, True; haptic("on")
        elif k == "D" and self.started:
            if self.i + 1 < len(self.plan): self.running = True; self.begin(self.i + 1)
        elif k == "L": deck.back()


class PushupScreen(Screen):
    def lines(self):
        n = State.get("pushups")
        if pocket(): return [split_header("Push-ups today", "o +1"), big(str(n)), "", barrow(min(1, n / 100))]
        return ["Push-ups today", f"  {n}", "", "o +1  ^ +10  v -1"]
    def key(self, k, deck):
        if k == "C":
            n = State.add("pushups"); feel("count"); award(1, "push-up")
            if n % 10 == 0: feel("pop")
            if n == 100: feel("done"); cheer()
        elif k == "U": State.add("pushups", 10); feel("pop")
        elif k == "D": State.set("pushups", max(0, State.get("pushups") - 1)); haptic("bump")
        elif k == "L": deck.back()


class RunScreen(Screen):
    def __init__(self): self.running, self.t0, self.acc, self.laps, self.cued = False, 0, 0.0, [], 0
    @property
    def noface(self): return self.running
    def elapsed(self): return self.acc + (time.time() - self.t0 if self.running else 0)
    def tick(self):
        e = self.elapsed()
        if self.running and int(e // 300) > self.cued: self.cued = int(e // 300); feel("cue")     # every 5 minutes
    def lines(self):
        e = self.elapsed()
        lap = f"lap {len(self.laps)} {mmss(self.laps[-1])}" if self.laps else ("o start  v lap" if not self.running else "v = lap")
        if not pocket(): return ["Run timer", f"  {mmss(e)}", lap, "o start/pause v lap"]
        return [split_header("Run timer", "" if self.running else ("paused" if e else "")), big(mmss(e)), "", lap]
    def key(self, k, deck):
        if k == "C":
            if self.running: self.acc += time.time() - self.t0; self.running = False; haptic("off")
            else: self.t0, self.running = time.time(), True; feel("cue")
        elif k == "D" and self.running:
            total = self.elapsed(); self.laps.append(total - sum(self.laps)); feel("cue")
        elif k == "U" and not self.running: self.acc, self.laps, self.cued = 0.0, [], 0; haptic("bump")
        elif k == "L":
            if self.elapsed() > 60 and not getattr(self, "logged", False): State.add("workouts"); self.logged = True; award(30, "run")
            deck.back()


# -- trading coach: demo-only discipline. It checks the plan; it never gives signals. --
TRADE_RULES = [
    "Inside London 10-13 or NY 15-18 EAT?",
    "Asian range (03-10) swept first?",
    "M5 reclaim + structure shift?",
    "Entry at the FVG, not chasing?",
    "With the H1 50 EMA bias?",
    f"Stop set, risk {CFG['trade_risk']} max?",
    "Calm, not revenge or FOMO?",
]
SESSIONS = [("Asia range", 3 * 60, 10 * 60), ("London", 10 * 60, 13 * 60), ("New York", 15 * 60, 18 * 60)]


def session_now():
    lt = time.localtime(); m = lt.tm_hour * 60 + lt.tm_min + lt.tm_sec / 60
    for name, a, b in SESSIONS:
        if a <= m < b: return name, b - m, True
    for name, a, b in SESSIONS + [(n, a + 1440, b + 1440) for n, a, b in SESSIONS]:
        if a > m: return name, a - m, False
    return "London", 0, False


def hm(mins):
    mins = int(mins); return f"{mins // 60}h{mins % 60:02d}" if mins >= 60 else f"{mins}m"


def trade_block():
    cool = State.get("cooloff_until") or 0
    if cool > time.time(): return f"cool-off {hm((cool - time.time()) / 60 + 1)}"
    if State.get("trades") >= CFG["trade_max"]: return f"{CFG['trade_max']}/{CFG['trade_max']} trades: done today"
    return ""


class TradeCoach(ListScreen):
    def header(self): return split_header("Trade coach", "DEMO")
    def items(self):
        name, mins, inside = session_now()
        blk = trade_block()
        return [(f"Now {name} " if inside else f"{name} in ") + hm(mins),
                "Pre-trade check" + ("  X" if blk else ""),
                f"Log result   {State.get('trades')}/{CFG['trade_max']}",
                blk or "No cool-off", "The rules"]
    def select(self, i, deck):
        if i == 0: deck.push(SessionScreen())
        elif i == 1:
            blk = trade_block()
            if blk: feel("blocked"); self.flash("No: " + blk)
            else: deck.push(ChecklistScreen())
        elif i == 2: deck.push(LogResultScreen())
        elif i == 4: deck.push(TextScreen("The rules", " ".join(f"{n + 1}) {r}" for n, r in enumerate(TRADE_RULES))
                                          + f" Max {CFG['trade_max']} trades a day. After a loss: {CFG['cooloff_min']} min cool-off. "
                                          "Demo only until the journal proves an edge."))


class SessionScreen(Screen):
    def lines(self):
        name, mins, inside = session_now()
        foot = (f"{hm(mins)} left" if inside else f"opens in {hm(mins)}")
        if not pocket(): return ["Sessions (EAT)", ("NOW " if inside else "NEXT ") + name, foot, "< back"]
        return [split_header("Sessions EAT", "now" if inside else "next"), big(name), "", foot]
    def key(self, k, deck):
        if k in "LC": deck.back()


class ChecklistScreen(Screen):
    def __init__(self): self.i, self.result, self.fail = 0, None, ""
    def lines(self):
        if self.result == "pass":
            return ["Pre-trade check", big("CLEARED"), "", f"demo, {CFG['trade_risk']} risk"]
        if self.result == "fail":
            return ["Pre-trade check", big("NO TRADE"), "", ("No: " + self.fail)[:20]]
        w = wrap20(TRADE_RULES[self.i])
        return [split_header("Check", f"{self.i + 1}/{len(TRADE_RULES)}"), w[0], w[1] if len(w) > 1 else "", "o yes        v no"]
    def key(self, k, deck):
        if self.result: deck.back(); return
        if k == "C":
            self.i += 1; haptic("pop")
            if self.i >= len(TRADE_RULES): self.result = "pass"; feel("cleared")
        elif k == "D":
            self.result, self.fail = "fail", TRADE_RULES[self.i].split("?")[0][:16]; feel("blocked")
        elif k == "L": deck.back()


class LogResultScreen(ListScreen):
    title = "Log demo result"
    def items(self): return ["Win", "Loss", "Break-even"]
    def select(self, i, deck):
        State.add("trades")
        if i == 1:
            State.add("losses"); State.set("cooloff_until", time.time() + CFG["cooloff_min"] * 60)
            feel("blocked"); deck.back(); deck.show_banner("Coach", f"Cool-off {CFG['cooloff_min']} min", "Walk. Journal it. No revenge.")
        else:
            feel("done" if i == 0 else "pop"); deck.back()


# ---------------- Claude Code mode: approvals, status, presets, quick replies, Remote Control ----------------
# Claude Code hooks (~/.claude/settings.json) run mac/claude_hook.py, which talks to us on UDP 127.0.0.1:4212.
CODE_PORT = 4212
CODE_TASKS = [
    ("Run tests", "Run this project's tests (or its build and lint if it has no tests). Report pass or fail in 2 short plain sentences."),
    ("Fix the build", "Build the project, fix any errors you find, and say in 2 short plain sentences what you changed."),
    ("Review changes", "Review the uncommitted git changes for bugs. Answer in 3 short plain sentences."),
    ("Repo status", "Summarize git status and the last 3 commits in 2 short plain sentences."),
    ("Commit + push", "Commit all current changes with a clear message and push the current branch. Report the commit hash in one plain sentence."),
]


def code_projects():
    out = []
    for p in CFG.get("code_projects", []):
        p = os.path.expanduser(p)
        if os.path.isdir(p): out.append(p)
    return out


class Code:
    sessions = {}          # session id -> {"project", "state", "at"}
    pending = []           # permission requests waiting for a button
    sock = None

    @classmethod
    def start(cls):
        cls.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        cls.sock.bind(("127.0.0.1", CODE_PORT))
        threading.Thread(target=cls._listen, daemon=True).start()

    @classmethod
    def reply(cls, req, answer):
        try: cls.sock.sendto(json.dumps({"id": req["id"], "answer": answer}).encode(), req["addr"])
        except OSError: pass

    @classmethod
    def _listen(cls):
        while True:
            try:
                data, addr = cls.sock.recvfrom(4096); m = json.loads(data.decode())
            except (OSError, ValueError):
                continue
            ev, sid, proj = m.get("event"), m.get("session") or "?", m.get("project") or "?"
            d = Live.deck
            ses = cls.sessions.setdefault(sid, {"project": proj, "state": "idle", "at": time.time()})
            ses["project"], ses["at"] = proj, time.time()
            if ev == "PermissionRequest":
                if not d or not CFG.get("code_approvals", True):
                    cls.reply(dict(m, addr=addr), "pass"); continue
                cls.reply(dict(m, addr=addr), "wait")
                ses["state"] = "asking"
                cls.pending.append(dict(m, addr=addr, at=time.time()))
                feel("notify")
            elif ev == "UserPromptSubmit": ses["state"] = "working"
            elif ev == "Notification":
                if m.get("ntype") != "idle_prompt" or ses["state"] != "done":
                    ses["state"] = "waiting"
                    if d: d.show_banner("Claude Code", f"{proj}: needs you", m.get("what", "")[:40]); feel("nudge")
            elif ev == "Stop":
                if ses["state"] in ("working", "asking"):
                    if d: d.show_banner("Claude Code", f"{proj}: done", "Task finished"); feel("done")
                ses["state"] = "done"
            elif ev == "SessionStart": ses["state"] = "idle"
            elif ev == "SessionEnd": cls.sessions.pop(sid, None)


class ApproveScreen(Screen):
    noface = True
    def __init__(self, req): self.req, self.done = req, False
    def tick(self):
        if not self.done and time.time() - self.req["at"] > 85: self.done = True     # the hook gave up: terminal asks
    def lines(self):
        r = self.req
        w = wrap20(f"{r.get('tool') or 'Tool'}: {r.get('what') or ''}")
        return [split_header("ALLOW?", r.get("project", "")[:10]), w[0], w[1] if len(w) > 1 else "", "o yes  v no  <ask"]
    def key(self, k, deck):
        if k == "C": Code.reply(self.req, "allow"); feel("cleared"); self.finish(deck, "allow")
        elif k == "D": Code.reply(self.req, "deny"); feel("blocked"); self.finish(deck, "deny")
        elif k == "L": Code.reply(self.req, "ask"); haptic("off"); self.finish(deck, "ask")
    def finish(self, deck, ans):
        self.done = True
        for s_ in Code.sessions.values():
            if s_["project"] == self.req.get("project") and s_["state"] == "asking": s_["state"] = "working"
        if deck.stack and deck.stack[-1] is self: deck.back()


class CodeScreen(ListScreen):
    def header(self):
        busy = sum(1 for x in Code.sessions.values() if x["state"] in ("working", "asking", "waiting"))
        return split_header("$ Claude", f"{busy} busy" if busy else "")
    def items(self):
        ses = sorted(Code.sessions.values(), key=lambda x: -x["at"])[:4]
        rows = [f"{x['project'][:10]:<10}{x['state']:>9}" for x in ses]
        has = State.get("brief_day") == time.strftime("%Y-%m-%d")
        return rows + ["Ask Claude" + ("" if has else "  new"), "Preset task", "Quick reply", "Remote Control",
                       "Approvals: " + ("ON" if CFG.get("code_approvals", True) else "off")]
    def select(self, i, deck):
        n = min(4, len(Code.sessions))
        if i < n: self.flash("live in its terminal"); return
        i -= n
        if i == 0: deck.push(ClaudeScreen())           # brief + clipboard helpers (the old Claude app)
        elif i == 1: deck.push(ProjectPicker("Task: project", lambda p: TaskPicker(p)))
        elif i == 2: deck.push(QuickReply())
        elif i == 3: deck.push(ProjectPicker("Remote: project", None))
        elif i == 4:
            CFG["code_approvals"] = not CFG.get("code_approvals", True); save_config(CFG)
            haptic("on" if CFG["code_approvals"] else "off")


class ProjectPicker(ListScreen):
    def __init__(self, title, then):
        super().__init__(); self.title, self.then = title, then
    def items(self): return [os.path.basename(p)[:19] for p in code_projects()] or ["(add code_projects)"]
    def select(self, i, deck):
        ps = code_projects()
        if not ps: return
        p = ps[i]
        if self.then: deck.push(self.then(p)); return
        name = os.path.basename(p)                        # Remote Control in a new Terminal window
        do(lambda: osa(f'tell application "Terminal"\nactivate\ndo script "cd {json.dumps(p)[1:-1]} && claude remote-control --name \\"Decky {name}\\""\nend tell'))
        self.flash("RC starting..."); feel("cleared")
        deck.show_banner("Claude Code", f"Remote Control: {name}", "Open the Claude app > Code")


class TaskPicker(ListScreen):
    def __init__(self, path): super().__init__(); self.path = path; self.title = "Task: " + os.path.basename(path)[:13]
    def items(self): return [t[0] for t in CODE_TASKS]
    def select(self, i, deck): deck.push(CodeTaskScreen(self.path, *CODE_TASKS[i]))


class CodeTaskScreen(TextScreen):
    """Runs `claude -p` in the project; permission prompts come to the Pocket through the hook."""
    def __init__(self, path, name, prompt):
        super().__init__(name, "")
        self.state, self.started = "working", time.time()
        threading.Thread(target=self._run, args=(path, prompt), daemon=True).start()
    def _run(self, path, prompt):
        try:
            r = subprocess.run([CLAUDE_BIN, "-p", prompt + " Plain ASCII, no markdown.", "--permission-mode", "acceptEdits"],
                               cwd=path, capture_output=True, text=True, timeout=1200)
            out = (r.stdout.strip() or r.stderr.strip() or "No output.")[-700:]
            self.lines_, self.state = wrap20(out), "done"; feel("done")
        except Exception as e:
            self.lines_, self.state = wrap20(str(e))[:6], "error"; feel("error")
    def lines(self):
        if self.state == "working":
            return [split_header("$ " + self.title, f"{int(time.time() - self.started)}s"), "", "  working" + "." * (int(time.time() * 3) % 4), "  < leave it running"]
        return super().lines()
    def key(self, k, deck):
        if self.state == "working":
            if k == "L": deck.back()
            return
        super().key(k, deck)


class QuickReply(ListScreen):
    title = "Reply (front window)"
    REPLIES = [("yes", "yes"), ("no", "no"), ("continue", "continue"), ("1", "1"), ("2", "2"), ("stop (Esc)", None)]
    def items(self): return [r[0] for r in self.REPLIES]
    def select(self, i, deck):
        text = self.REPLIES[i][1]
        if text is None: do(lambda: osa('tell application "System Events" to key code 53'))
        else: do(lambda: osa(f'tell application "System Events"\nkeystroke "{text}"\nkey code 36\nend tell'))
        self.flash("sent: " + self.REPLIES[i][0]); haptic("confirm")


# ---------------- Store orders: Combo Guy + NextGen (Supabase, read with each store's service key) ----------------
STORES = [
    {"name": "Combo Guy", "short": "COMBO", "env": "comboguy_env", "env_default": "~/combo-guy/.env.local",
     "url": "NEXT_PUBLIC_SUPABASE_URL", "key": "SUPABASE_SERVICE_ROLE_KEY", "table": "orders",
     "select": "id,customer_name,amount_ugx,payment_method,status,created_at,items"},
    {"name": "NextGen", "short": "NEXTGEN", "env": "nextgen_env", "env_default": "~/pga-airpods/.new-sb.env",
     "url": "NEW_URL", "key": "NEW_KEY", "table": "pa_orders",
     "select": "id,customer_name,amount_ugx,payment_method,status,created_at,items,address"},
]


def read_env(path):
    env = {}
    try:
        for line in open(os.path.expanduser(path)):
            if "=" in line and not line.lstrip().startswith("#"):
                k, v = line.strip().split("=", 1); env[k] = v.strip().strip('"').strip("'")
    except OSError:
        pass
    return env


def items_text(items):
    out = []
    for i in items or []:
        if isinstance(i, dict):
            out.append(f"{i.get('qty') or i.get('quantity') or 1} x {i.get('name') or i.get('title') or 'item'}")
    return ", ".join(out)


class Sales:
    """Daily sales for the phone's Sales Report: last 3 months as day dots, month / year totals, per store."""
    lines = []
    @classmethod
    def build(cls):
        import urllib.request, datetime, re
        now = datetime.datetime.now().astimezone(); jan1 = now.replace(month=1, day=1, hour=0, minute=0, second=0, microsecond=0)
        days, per_store_month, year_total = {}, {}, 0
        for st in STORES:
            env = read_env(CFG.get(st["env"], st["env_default"])); url, key = env.get(st["url"]), env.get(st["key"])
            per_store_month[st["name"]] = 0
            if not url or not key: continue
            q = f"/rest/v1/{st['table']}?select=created_at,amount_ugx,status&created_at=gte.{urllib.parse.quote(jan1.isoformat())}&limit=5000"
            try: rows = json.load(urllib.request.urlopen(urllib.request.Request(url + q, headers={"apikey": key, "Authorization": f"Bearer {key}"}), timeout=20))
            except Exception: continue
            for r in rows:
                if r.get("status") == "cancelled": continue
                ts = re.sub(r"\.(\d+)", lambda m: "." + (m.group(1) + "000000")[:6], r["created_at"].replace("Z", "+00:00"))
                t = datetime.datetime.fromisoformat(ts).astimezone()
                amt = r.get("amount_ugx") or 0; year_total += amt
                days[t.date()] = days.get(t.date(), 0) + amt
                if t.year == now.year and t.month == now.month: per_store_month[st["name"]] += amt
        months = []
        y, m = now.year, now.month
        for back in (2, 1, 0):
            mm, yy = m - back, y
            while mm < 1: mm += 12; yy -= 1
            months.append((yy, mm))
        peak = max([v for d, v in days.items() if (d.year, d.month) in months] or [1])
        out = []
        for i, (yy, mm) in enumerate(months):
            ndays = (datetime.date(yy + (mm == 12), mm % 12 + 1, 1) - datetime.timedelta(days=1)).day
            lv = "".join(str(0 if not days.get(datetime.date(yy, mm, d)) else min(4, 1 + int(3.999 * days[datetime.date(yy, mm, d)] / peak))) for d in range(1, ndays + 1))
            tot = sum(v for d, v in days.items() if (d.year, d.month) == (yy, mm))
            out.append(f"@DM{i}|{datetime.date(yy, mm, 1).strftime('%B')}|{tot}|{lv}")
        this_m = sum(v for d, v in days.items() if (d.year, d.month) == months[2])
        last_m = sum(v for d, v in days.items() if (d.year, d.month) == months[1])
        pct = round(100 * (this_m - last_m) / last_m) if last_m else 0
        today = days.get(now.date(), 0)
        names = list(per_store_month.items()) + [("", 0)] * 2
        out.append(f"@DS|{this_m}|{pct}|{year_total}|0|{today}|{names[0][0]}|{names[0][1]}|{names[1][0]}|{names[1][1]}")
        cls.lines = out

    @classmethod
    def loop(cls):
        built, sent_to, sent_lines = 0, None, None
        while True:
            if time.time() - built > 600:
                try: cls.build()
                except Exception as e: print("sales failed:", e)
                built = time.time()
            d = Live.deck
            if d and d.pocket and cls.lines and (d is not sent_to or cls.lines != sent_lines or time.time() % 120 < 5):
                for l in cls.lines: d.write(l + "\n")
                sent_to, sent_lines = d, list(cls.lines)
            time.sleep(5)


class Orders:
    state = {}       # store name -> {"ok", "err", "today", "seen"}

    @classmethod
    def fetch(cls, st):
        import urllib.request, urllib.error, datetime
        S = cls.state.setdefault(st["name"], {"ok": None, "err": "", "today": [], "seen": None})
        env = read_env(CFG.get(st["env"], st["env_default"]))
        url, key = env.get(st["url"]), env.get(st["key"])
        if not url or not key: S["ok"], S["err"] = False, "no key"; return
        start = datetime.datetime.now().astimezone().replace(hour=0, minute=0, second=0, microsecond=0)
        q = (f"/rest/v1/{st['table']}?select={st['select']}"
             f"&created_at=gte.{urllib.parse.quote(start.isoformat())}&order=created_at.desc&limit=100")
        req = urllib.request.Request(url + q, headers={"apikey": key, "Authorization": f"Bearer {key}"})
        try:
            rows = json.load(urllib.request.urlopen(req, timeout=10))
        except urllib.error.HTTPError as e:
            S["ok"], S["err"] = False, ("key rejected" if e.code in (401, 403) else f"HTTP {e.code}"); return
        except Exception:
            S["ok"], S["err"] = False, "offline"; return
        S["ok"], S["err"], S["today"] = True, "", rows
        if S["seen"] is not None:
            for r in reversed(rows):
                if r["id"] not in S["seen"]: cls.announce(st, r)
        S["seen"] = (S["seen"] or set()) | {r["id"] for r in rows}

    @classmethod
    def announce(cls, st, r):
        d = Live.deck
        if not d: return
        clean = lambda t, n: ascii20(t or "", n).replace("|", "/")
        pay = "COD" if r.get("payment_method") == "cod" else "MoMo"
        items = items_text(r.get("items")) or "order"
        what = f"{items} | UGX {r['amount_ugx'] // 1000}k {pay}"
        loc = r.get("address") or "location by phone"
        if d.pocket: d.write(f"@O{st['short']}|{clean(r['customer_name'], 20)}|{clean(loc, 40)}|{clean(what, 58)}\n")
        else: d.show_banner(st["name"], "NEW ORDER", f"{clean(r['customer_name'], 10)} {what}", 8)
        d.last_input = time.time()
        feel("cash", force=True)

    @classmethod
    def loop(cls):
        while True:
            for st in STORES:
                try: cls.fetch(st)
                except Exception as e: cls.state.setdefault(st["name"], {"ok": False, "err": "", "today": [], "seen": None}).update(ok=False, err=str(e)[:20])
            time.sleep(30)


class OrdersScreen(ListScreen):
    def header(self): return split_header("ORDERS TODAY", time.strftime("%H:%M"))
    def items(self):
        rows = []
        for st in STORES:
            S = Orders.state.get(st["name"], {})
            if not S or S.get("ok") is None: rows.append(f"{st['name']}: loading"); continue
            if not S["ok"]: rows.append(f"{st['name']}: {S['err']}"[:19]); continue
            t = S["today"]
            total = sum(r["amount_ugx"] for r in t if r["status"] not in ("rejected", "cancelled"))
            rows.append(f"{st['name'][:8]:<8}{len(t):>3} {total // 1000:>5}k")
        for st in STORES:
            for r in Orders.state.get(st["name"], {}).get("today", [])[:6]:
                rows.append(f"{st['short'][0]} {ascii20(r['customer_name'], 9):<9}{r['amount_ugx'] // 1000:>4}k {r['status'][:3]}")
        return rows


class MacFocus:
    """Pomodoro focus <-> macOS Do Not Disturb, through two Shortcuts the user makes once."""
    on = False

    @classmethod
    def loop(cls):
        while True:
            time.sleep(3)
            want = bool(CFG.get("mac_focus", True) and Pomo.running and Pomo.phase == "focus")
            if want != cls.on:
                name = CFG.get("focus_on_shortcut" if want else "focus_off_shortcut")
                try: subprocess.run(["shortcuts", "run", name], capture_output=True, timeout=20)
                except Exception: pass
                cls.on = want


# ---------------- Quest: your stats + RUN ----------------
class QuestScreen(ListScreen):
    def header(self):
        lvl = level_of(State.get("xp_total") or 0)[0]
        return split_header("QUEST", f"L{lvl}")
    def items(self):
        return ["Status", "RUN  (arcade)", "Today's quests", f"Best run  {State.get('best_run') or 0}"]
    def select(self, i, deck):
        if i == 0: deck.push(StatusScreen())
        elif i == 1: deck.push(RunGame())
        elif i == 2: deck.push(QuestsToday())


class StatusScreen(Screen):
    def lines(self):
        lvl, x, need = level_of(State.get("xp_total") or 0)
        title = TITLES[min(lvl - 1, len(TITLES) - 1)]
        return [split_header("STATUS", f"LV {lvl}"), f"HP {hp_now():>3}/100 {title}"[:20], barrow(x / need), f"XP {x}/{need}"]
    def key(self, k, deck):
        if k in "LC": deck.back()


QUESTS = [  # (label, progress, xp)
    ("Water", lambda: f"{State.get('water')}/{CFG['water_goal']}", "+5"),
    ("Move", lambda: f"{State.get('moved')}/{CFG['move_goal']}", "+10"),
    ("Focus", lambda: f"{Pomo.done_today}/4", "+25"),
    ("Workout", lambda: f"{State.get('workouts')}/1", "+40"),
    ("Push-ups", lambda: f"{State.get('pushups')}", "+1"),
    ("Quiz card", lambda: "", "+5"),
]


class QuestsToday(ListScreen):
    title = "Today's quests"
    def items(self): return [f"{n:<9}{p():>6} {x:>3}"[:19] for n, p, x in QUESTS]
    def select(self, i, deck):
        deck.push([DayCoach, DayCoach, PomodoroScreen, FitnessCoach, PushupScreen, StudyCoach][i]())


GAMES = (("RUN", "tap = jump"), ("FLAP", "tap = flap"), ("SNAKE", "< > = turn"), ("PONG", "hold < > = move"), ("DODGE", "< > = lane"))


def game_best(i): return (State.get("best_run") if i == 0 else (State.get("best_games") or {}).get(str(i))) or 0


class GamesScreen(ListScreen):
    title = "> Games"
    def items(self): return [f"{n:<6}best {game_best(i)}" for i, (n, _) in enumerate(GAMES)]
    def select(self, i, deck):
        if not deck.pocket: self.flash("needs the Pocket"); return
        deck.push(BoardGame(i))


class BoardGame(Screen):
    """The board plays the game by itself; this screen waits for the score (@G or @G<id>:<score>)."""
    noface = True
    def __init__(self, gid): self.gid, self.started = gid, False
    def lines(self):
        if not self.started:
            Live.deck.write(f"@R{game_best(0)}\n" if self.gid == 0 else f"@A{self.gid},{game_best(self.gid)}\n"); self.started = True
        n, how = GAMES[self.gid]
        return [n, "  playing on the", "  Pocket... " + how[:8], ""]
    def key(self, k, deck): deck.back()


class RunGame(Screen):
    """The board plays RUN by itself; this screen just waits for the score."""
    noface = True
    def __init__(self): self.started = False
    def lines(self):
        if not pocket(): return ["RUN", "Needs the Pocket", "", "< back"]
        if not self.started:
            Live.deck.write(f"@R{State.get('best_run') or 0}\n"); self.started = True
        return ["RUN", "  playing on the", "  Pocket...", ""]
    def key(self, k, deck): deck.back()


# ---------------- Settings ----------------
SCREEN_LEVELS = [None, 1, 12, 48, 140, 255]          # level 1-5 -> SSD1306 contrast


def screen_contrast():
    lvl = CFG.get("screen", 3)
    if CFG.get("night_dim", True) and quiet_now(): lvl = 1
    return SCREEN_LEVELS[max(1, min(5, lvl))]


class ScreenBrightness(Screen):
    def lines(self):
        lvl = CFG.get("screen", 3)
        night = " night" if CFG.get("night_dim", True) and quiet_now() else ""
        if pocket(): return [split_header("Screen", f"{lvl}/5{night}"), big(f"{lvl * 20}%"), "", barrow(lvl / 5)]
        return ["Screen brightness", f"  level {lvl}/5", "", "< less  > more"]
    def key(self, k, deck):
        if k in "UD":
            lvl = CFG.get("screen", 3) + (1 if k == "D" else -1)          # right = brighter
            if not 1 <= lvl <= 5: haptic("bump"); return
            CFG["screen"] = lvl; save_config(CFG)
            if lvl in (1, 5): haptic("bump")
        elif k == "L": deck.back()


class SettingsScreen(ListScreen):
    title = "Settings"
    TOGGLES = [("lock", "Passcode lock"), ("mac_focus", "Mac Focus sync"), ("night_dim", "Night dim"), ("sound", "Sounds"), ("clicks", "Clicks"), ("hourly", "Hourly chime"),
               ("battery", "Battery alerts"), ("nudges", "Nudges")]
    def items(self):
        return [f"Screen        {CFG.get('screen', 3)}/5"] + \
               [f"{name:<14}" + ("ON" if CFG.get(key, True) else "off") for key, name in self.TOGGLES] + ["Test buzzer"]
    def select(self, i, deck):
        if i == 0: deck.push(ScreenBrightness()); return
        if i == len(self.TOGGLES) + 1: sound("test", force=True); self.flash("Beep beep"); haptic("confirm"); return
        key, name = self.TOGGLES[i - 1]
        CFG[key] = not CFG.get(key, True); save_config(CFG)
        self.flash(f"{name} {'on' if CFG[key] else 'off'}"); haptic("on" if CFG[key] else "off")


# ---------------- Quick actions ----------------
class QuickScreen(ListScreen):
    title = "* Quick actions"
    caf = None
    def items(self):
        return ["Mission Control", "Dark mode on/off", "Screenshot", ("Keep awake: ON" if QuickScreen.caf else "Keep awake: off"),
                "Sleep display", "Show Desktop folder"]
    def select(self, i, deck):
        msg, h = "Done", "confirm"
        if i == 0: subprocess.Popen(["open", "-a", "Mission Control"])
        elif i == 1:
            do(lambda: osa('tell application "System Events" to tell appearance preferences to set dark mode to not dark mode')); msg = "Dark mode toggled"
        elif i == 2:
            path = os.path.expanduser(time.strftime("~/Desktop/Deck shot %Y-%m-%d %H.%M.%S.png"))
            do(lambda: subprocess.run(["screencapture", "-x", path])); msg = "Saved to Desktop"
        elif i == 3:
            if QuickScreen.caf: QuickScreen.caf.terminate(); QuickScreen.caf = None; msg, h = "Normal sleep", "off"
            else: QuickScreen.caf = subprocess.Popen(["caffeinate", "-d"]); msg, h = "Mac stays awake", "on"
        elif i == 4: subprocess.run(["pmset", "displaysleepnow"]); msg = "Display asleep"
        elif i == 5: subprocess.Popen(["open", os.path.expanduser("~/Desktop")]); msg = "Opened Desktop"
        self.flash(msg); haptic(h)


# ---------------- the face: mood from the time of day and what's going on ----------------
def current_mood():
    h = time.localtime().tm_hour
    if h >= 22 or h < 6: return "s"
    if time.time() - Live.cheer_at < 300: return "x"
    if Pomo.running: return "f" if Pomo.phase == "focus" else "h"
    if Cache.spotify[0] == "playing": return "m"
    if 6 <= h < 9: return "w"
    return "c"


# ---------------- deck engine ----------------
class Deck:
    def __init__(self, link):
        self.link, self.sent = link, [None] * 4
        self.stack = Live.stack or [FaceHome()]       # survive Wi-Fi drops: same screen after reconnect
        Live.stack = self.stack
        self.idle_locked = False
        self.pocket = link.wireless
        self.last_input = time.time()
        self.lock = threading.Lock()
        self.banner, self.banner_until, self.seen_notif = None, 0, None
        self.glyphset = None
        self.face_sent, self.face_at = None, 0
        self.home_sent, self.home_at = None, 0
        self.sent_scroll = None

    def write(self, s):
        with self.lock:
            self.link.send(s.encode("latin-1", "replace"))

    def push(self, scr): self.stack.append(scr)
    def back(self):
        if len(self.stack) > 1: self.stack.pop()
    def home(self): self.stack[:] = self.stack[:1]

    def show_banner(self, app, title, body, secs=6):
        self.banner, self.banner_until = {"app": app, "title": title, "body": body}, time.time() + secs

    def announce_brief(self):
        self.home(); self.push(Home()); self.push(ClaudeScreen()); self.push(BriefScreen())
        self.last_input = time.time()
        feel("alarm", force=True)
        def again():                                            # rings again until you press something
            for wait in (4, 60, 120):
                t0 = time.time(); time.sleep(wait)
                if self.last_input > t0 or Live.deck is not self: return
                sound("alarm", force=True); haptic("alarm")
        threading.Thread(target=again, daemon=True).start()

    def load_glyphs(self, name):
        if name == self.glyphset: return
        self.glyphset = name
        for slot, rows in enumerate(GLYPHS[name], start=1):
            self.write(f"@G{slot}" + "".join(f"{b:02x}" for b in rows) + "\n")
        self.sent = [None] * 4

    def face_state(self):
        """(mode, mood, label): 0 no face, 1 full face, 2 little person in the corner (Music)."""
        if not self.pocket: return (0, "", "")
        scr = self.stack[-1]
        if time.time() - self.last_input < IDLE_TO_FACE or getattr(scr, "noface", False) or time.time() < self.banner_until:
            return (0, "", "")
        if isinstance(scr, SpotifyScreen): return (2, "m" if Cache.spotify[0] == "playing" else "c", "")
        return (0, "", "")
        label = ""
        if Pomo.running:                                       # "62|@24m": progress for the WORK bar + minutes left
            pct = int(100 * (1 - Pomo.remaining() / Pomo.length()))
            label = f"{pct}|" + ("@" if Pomo.phase == "focus" else "~") + f"{int(Pomo.remaining() // 60)}m"
        return (1, current_mood(), label)

    def render(self, force=False):
        if Code.pending:                                           # a Claude Code permission request: show it now
            req = Code.pending.pop(0)
            self.push(ApproveScreen(req)); self.last_input = time.time()
        if isinstance(self.stack[-1], ApproveScreen) and self.stack[-1].done: self.stack.pop()
        scr = self.stack[-1]
        # idle 5 min (not on Music / a running workout): back to her face, and lock once
        if (self.pocket and time.time() - self.last_input >= IDLE_TO_FACE and not getattr(scr, "noface", False)
                and not isinstance(scr, SpotifyScreen) and not self.idle_locked):
            self.idle_locked = True                            # stay on this screen; only lock (face = LEFT+RIGHT only)
            if CFG.get("lock", True): self.write("@Yq\n")
        fm = self.face_state()
        if force or fm != self.face_sent or (fm[0] and time.time() - self.face_at > (2 if self.link.wireless else 15)):
            if fm[0]: self.write(f"@F{fm[0]}{fm[1]}{time.strftime('%H%M%S')}{fm[2]}\n")
            elif force or (self.face_sent and self.face_sent[0]): self.write("@F0\n"); self.sent = [None] * 4
            self.face_sent, self.face_at = fm, time.time()
        if self.pocket:
            con = screen_contrast()
            if force or con != getattr(self, "contrast_sent", None): self.write(f"@B{con}\n"); self.contrast_sent = con
        if self.pocket and (force or CFG.get("lock", True) != getattr(self, "lock_sent", None)):
            self.lock_sent = CFG.get("lock", True); self.write(f"@Z{1 if self.lock_sent else 0}\n")
        clicks = self.pocket and CFG["clicks"] and CFG["sound"] and not quiet_now()
        if force or clicks != getattr(self, "clicks_sent", None):
            if self.pocket: self.write(f"@C{1 if clicks else 0}\n")
            self.clicks_sent = clicks
        if fm[0] == 1: return                                  # the board animates the face by itself
        banner_on = time.time() < self.banner_until and self.banner
        Cache.want = set(getattr(scr, "needs", ()) or ())             # board-drawn screens (Music) need live data too
        if self.pocket:                                               # today's habits -> the Pocket (the phone app reads them there)
            hab = f"@M{State.get('water') or 0},{State.get('moved') or 0},{State.get('workouts') or 0},{State.get('pushups') or 0},{sum((State.get('study') or {}).values())},{Pomo.done_today},{level_of(State.get('xp_total') or 0)[0]},{TITLES[min(level_of(State.get('xp_total') or 0)[0] - 1, len(TITLES) - 1)]}"
            if force or hab != getattr(self, "hab_sent", None) or (self.link.wireless and time.time() - getattr(self, "hab_at", 0) > 30):
                self.write(hab + "\n"); self.hab_sent, self.hab_at = hab, time.time()
        want_app = scr.app if (self.pocket and isinstance(scr, LocalAppScreen)) else 0
        if force or want_app != getattr(self, "app_sent", 0):
            self.write(f"@X{want_app}" + (f",{Pomo.done_today}" if want_app == 1 else "") + "\n"); self.app_sent = want_app
        if want_app: self.sent = [None] * 4; return                   # the board draws it
        mode = None                                                   # her face (@H) or the app icons (@N), drawn by the board
        if self.pocket and not banner_on:
            if isinstance(scr, FaceHome): mode = "@H1"
            elif isinstance(scr, Home): mode = "@N" + scr.payload()
            elif isinstance(scr, SpotifyScreen): mode = "@J" + scr.payload()
            elif isinstance(scr, (PulseScreen, IdleScreen)): mode = "@Q" + scr.payload()
        if mode:
            if force or mode != self.home_sent or (self.link.wireless and time.time() - self.home_at > 2):
                if self.home_sent and self.home_sent[:2] != mode[:2]: self.write(self.home_sent[:2] + "-\n")
                self.write(mode + "\n"); self.home_sent, self.home_at = mode, time.time()
            self.sent = [None] * 4; self.sent_scroll = None
            return
        if self.home_sent:
            self.write(self.home_sent[:2] + "-\n"); self.home_sent = None; self.sent = [None] * 4; self.sent_scroll = None
        Cache.want = set(getattr(scr, "needs", ()) or ())
        self.load_glyphs(getattr(scr, "glyphs", "icons") if time.time() >= self.banner_until else "icons")
        try:
            scr.tick(); rows = scr.lines()
        except Exception as e:
            rows = ["Error", ascii20(str(e)), "", "hold o = home"]
        if time.time() < self.banner_until and self.banner:
            b = self.banner
            rows = [BELL + " " + b["app"][:17], b["title"][:20], b["body"][:20], b["body"][20:40]]
        if fm[0] == 2: rows = [rows[0]] + [r[:18] for r in rows[1:]]
        if self.pocket:
            sc = (scr.i, len(scr.items())) if isinstance(scr, ListScreen) else (0, 0)
            if time.time() < self.banner_until: sc = (0, 0)
            if force or sc != self.sent_scroll:
                self.write(f"@S{sc[0]},{sc[1]}\n"); self.sent_scroll = sc
        for r in range(4):
            line = (rows[r] if r < len(rows) else "")[:20]
            if force or line != self.sent[r]:
                self.write(f"@L{r}{line}\n"); self.sent[r] = line

    def on_key(self, k):
        was_face = self.face_sent[0] if self.face_sent else 0
        self.last_input = time.time(); self.idle_locked = False
        if was_face:                                           # the board already hid the face on press
            self.face_sent = (0, "", ""); self.write("@F0\n"); self.sent = [None] * 4
            if was_face == 1: return                           # first press only wakes it up
        if k in "UD" and INVERT_Y: k = "D" if k == "U" else "U"
        if k in "LR" and INVERT_X: k = "R" if k == "L" else "L"
        if time.time() < self.banner_until: self.banner_until = 0; return
        global _haptic_used
        k = {"2": "U", "8": "D", "4": "L", "6": "R", "5": "C", "#": "H", "*": "L"}.get(k, k)
        if k == "H":                                           # hold MIDDLE = home button: app -> apps -> face -> apps
            top = self.stack[-1]
            if isinstance(top, FaceHome): self.stack[:] = [self.stack[0], Home()]
            elif isinstance(top, Home): self.stack[:] = [self.stack[0]]
            else: self.stack[:] = [self.stack[0], Home()]
            haptic("confirm"); return
        if k == "M":                                           # LEFT+RIGHT: the face from anywhere; on the face = apps
            if isinstance(self.stack[-1], FaceHome): self.stack[:] = [self.stack[0], Home()]
            else: self.stack[:] = [self.stack[0]]
            return
        _haptic_used = False
        self.stack[-1].key(k, self)

    def watch_notifications(self):
        while True:
            data = notifications(3)
            if data:
                newest = data[0]
                key = (newest["app"], newest["title"], newest["when"])
                if self.seen_notif is not None and key != self.seen_notif and time.time() - newest["when"] < 60 and not MacFocus.on:
                    self.banner, self.banner_until = newest, time.time() + 5
                    app = newest["app"].lower()
                    tone = next((f"n_{k}" for k in ("whatsapp", "mail", "messages", "calendar", "slack", "telegram") if k in app), "notify")
                    haptic("notify"); sound(tone)
                self.seen_notif = key
            time.sleep(3)


def find_port():
    ports = sorted(glob.glob("/dev/cu.usbserial-*") + glob.glob("/dev/cu.usbmodem*") + glob.glob("/dev/cu.wchusbserial*"))
    return ports[0] if ports else None


def open_serial(path):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    a = termios.tcgetattr(fd)
    a[0] = 0; a[1] = 0; a[3] = 0; a[2] |= termios.CLOCAL | termios.CREAD; a[4] = a[5] = BAUD
    termios.tcsetattr(fd, termios.TCSANOW, a)
    return fd


class SerialLink:
    wireless = False
    def __init__(self, path): self.name, self.fd = path, open_serial(path)
    def fileno(self): return self.fd
    def recv(self):
        chunk = os.read(self.fd, 256)
        if not chunk: raise OSError("disconnected")
        return chunk
    def send(self, b): os.write(self.fd, b)
    def close(self): os.close(self.fd)


UDP_PORT = 4210

def udp_socket():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.bind(("0.0.0.0", UDP_PORT))
    s.setblocking(False)
    return s


class UdpLink:
    wireless = True
    def __init__(self, sock, addr): self.sock, self.addr, self.name = sock, addr, f"wifi {addr[0]}"
    def fileno(self): return self.sock.fileno()
    def recv(self):
        try: data, a = self.sock.recvfrom(1024)
        except BlockingIOError: return b""
        if a[0] != self.addr[0]: return b""
        self.addr = a
        return data
    def send(self, b):
        try: self.sock.sendto(b, self.addr)
        except OSError: pass
    def close(self): pass


def wait_for_wifi_pocket(sock, seconds=3):
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([sock], [], [], 0.5)
        if not r: continue
        try: data, a = sock.recvfrom(1024)
        except BlockingIOError: continue
        if b"@HELLO" in data: return a
    return None


FAST = ()   # filled in below (screens that animate)


def board_event(deck, ev):
    name, _, arg = ev.partition(":")
    now = time.time()
    if name in ("focus", "break"):
        Pomo.board = True; Pomo.phase = "focus" if name == "focus" else "break"; Pomo.running = True
        Pomo.ends_at = now + int(arg or 25) * 60
    elif name == "pause": Pomo.left, Pomo.running = Pomo.remaining(), False
    elif name == "resume": Pomo.running = True; Pomo.ends_at = now + Pomo.left
    elif name == "idle": Pomo.running = False; Pomo.phase = "focus"; Pomo.left = Pomo.FOCUS
    elif name == "done":
        if time.strftime("%Y-%m-%d") != Pomo.day: Pomo.done_today = 0
        Pomo.done_today += 1; Pomo.save(); cheer(); award(25, "focus")
    elif name == "log":                                           # logged on the phone app / Pocket
        key, _, n = arg.partition(":"); n = int(n or 1)
        if key == "study":
            st = State.get("study") or {}; st["Study"] = st.get("Study", 0) + n; State.set("study", st); award(n, "study")
        elif key in ("water", "moved", "workouts", "pushups"):
            State.add(key, n); award({"water": 5, "moved": 10, "workouts": 40, "pushups": n}[key], key)
            if key == "moved": State.set("moved_at", now)
    elif name == "quest": dq_complete(from_board=True)
    elif name == "morning":                                       # alarm stopped in night stand: good morning
        if State.get("brief_day") != time.strftime("%Y-%m-%d") and not Brief.busy:
            Brief.busy = True; threading.Thread(target=Brief.make, daemon=True).start()
        deck.last_input = now; deck.stack[:] = [deck.stack[0], Home(), BriefScreen()]
    deck.render(force=True)


def run_once(link):
    deck = Deck(link)
    Live.deck = deck
    print(f"Decky connected on {link.name}. Ctrl+C to quit.")
    threading.Thread(target=deck.watch_notifications, daemon=True).start()
    buf, last_render, last_ping, last_rx, last_full = b"", 0, 0, time.time(), time.time()
    deck.write("@?\n")
    started, last_ask = time.time(), time.time()
    if link.wireless: deck.render(force=True)
    try:
        while True:
            r, _, _ = select.select([link], [], [], 0.05)
            if time.time() - last_rx > 15:
                link.close(); raise OSError("no signal from the deck for 15 s")
            if r:
                chunk = link.recv()
                if chunk: buf += chunk; last_rx = time.time()
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.decode(errors="ignore").strip()
                    if line.startswith("@HELLO"):
                        deck.pocket = "POCKET" in line
                        if deck.pocket and not getattr(deck, "said_pocket", False): print("Deck is a Decky Pocket: graphics UI on"); deck.said_pocket = True
                        if deck.pocket:
                            for l in Sales.lines: deck.write(l + "\n")
                        deck.sent = [None] * 4; deck.glyphset = None; deck.sent_scroll = None; deck.face_sent = None; deck.clicks_sent = None; deck.home_sent = None; deck.contrast_sent = None; deck.lock_sent = None; deck.render(force=True)
                    elif line.startswith("@G"):                  # a game finished: "@G<score>" (RUN) or "@G<id>:<score>"
                        gid, _, sc = line[2:].rpartition(":")
                        try: score, gid = int(sc or 0), int(gid or 0)
                        except ValueError: score, gid = 0, 0
                        best = game_best(gid)
                        if score > best:
                            if gid == 0: State.set("best_run", score)
                            else: bg = State.get("best_games") or {}; bg[str(gid)] = score; State.set("best_games", bg)
                        xp = score // (20 if gid in (0, 4) else 2)
                        if isinstance(deck.stack[-1], (RunGame, BoardGame)): deck.back()
                        deck.last_input = time.time()
                        deck.show_banner("Games", f"{GAMES[min(gid, 4)][0]} over: {score}" + ("  NEW BEST" if score > best else ""), f"+{xp} XP")
                        if xp: award(xp, "run")
                        deck.render(force=True)
                    elif line.startswith("@E"):                  # board app events: focus/break/pause/resume/idle/done/alarm/morning
                        board_event(deck, line[2:])
                    elif line.startswith("@U"):                  # unlocked: a fresh wake, no face for 5 min
                        deck.last_input = time.time(); deck.idle_locked = False; deck.face_sent = (0, "", ""); deck.write("@F0\n"); deck.render(force=True)
                    elif line.startswith("@K") and len(line) >= 3:
                        deck.on_key(line[2]); deck.render()
            now = time.time()
            fast = isinstance(deck.stack[-1], FAST)
            Pomo.update(deck)
            if now - last_render > (0.13 if fast else 0.35): deck.render(); last_render = now
            if link.wireless and now - last_full > 2:          # UDP can drop a packet: repaint every 2 s
                deck.sent = [None] * 4
                if now - last_full > 10: deck.glyphset = None
                deck.render(); last_full = now
            if now - last_ping > 3: deck.write("@P\n"); last_ping = now
            if not deck.pocket and now - started < 15 and now - last_ask > 2:
                deck.write("@?\n"); last_ask = now
    finally:
        if Live.deck is deck: Live.deck = None


FAST = (CodeTaskScreen, ApproveScreen, SpotifyScreen, PomodoroScreen, AnswerScreen, IntervalScreen, RunScreen, QuizScreen, BriefScreen)


def prime_permissions():
    osa('tell application "System Events" to tell appearance preferences to get dark mode')
    osa('if application "Spotify" is running then tell application "Spotify" to get sound volume')
    notifications(1)


def main():
    State.load(); Pomo.load()
    Code.start()
    for fn in (prime_permissions, _worker, _poller, Brief.loop, nudger, chimes, Orders.loop, MacFocus.loop, Sales.loop):
        threading.Thread(target=fn, daemon=True).start()
    sock = udp_socket()
    told = False
    while True:
        port = find_port()
        try:
            if port:
                run_once(SerialLink(port)); continue
            addr = wait_for_wifi_pocket(sock)
            if addr:
                run_once(UdpLink(sock, addr)); continue
            if not told: print("Waiting for a deck (USB or Wi-Fi)..."); told = True
        except KeyboardInterrupt:
            print("\nDeck closed."); return
        except OSError as e:
            print(f"Lost the deck ({e}). Reconnecting..."); told = False
            time.sleep(2)


if __name__ == "__main__":
    main()
