#!/usr/bin/env python3
"""
ipod_import.py — add songs to the iPod nano 7's own music library from a Mac.

macOS only (finds the iPod under /Volumes and its GUID with ioreg). Steps:
  verify existing signatures -> back up -> copy music to iPod_Control/Music/Fxx ->
  edit Library/Locations/Dynamic/Extras.itdb (SQLite) -> patch iTunesCDB ->
  re-sign (HashAB, tools/hashab/hashab.c) -> self-check -> write back.
Works on a library iTunes/Finder wrote and on an emptied one (built-in templates).
Needs: Python 3, a C compiler (cc, Xcode command line tools), ffprobe, and ffmpeg
when a song has to be converted (FLAC, WAV, ...).

Sources:
  --netease          songs downloaded on the iPod by the NetEase app ("下载到本地"),
                     read from /Data/NetEase/cache (kept entries not yet imported)
  FILE ...           plain audio files (mp3 / m4a / flac / wav ...); FLAC & co. are
                     converted to Apple Lossless (or AAC with --aac) with ffmpeg

  --dry-run          do everything in a temp work dir (incl. signatures and self-check)
                     but do not touch the iPod
  --noop-check DIR   recompute sort orders on a copy of the library in DIR (no adds)
                     and report how many rows would change (should be 0)
  --selftest         check HashAB against tools/hashab/test-vectors.json

Every write first backs up the library to --backup-dir (default
~/NanoNCM-backups/ipod/<time>/); on any failure it is restored automatically.
"""
import argparse, ctypes, datetime, functools, hashlib, json, os, plistlib, random, shutil
import sqlite3, struct, subprocess, sys, tempfile, unicodedata, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
BACKUP_ROOT = os.path.join(os.path.expanduser("~"), "NanoNCM-backups", "ipod")
UNKNOWN = 4294967295
DB_FILES = ["Library.itdb", "Locations.itdb", "Dynamic.itdb", "Extras.itdb", "Genius.itdb", "Locations.itdb.cbk"]
IPOD_PIDS = {0x1260, 0x1261, 0x1262, 0x1263, 0x1265, 0x1266, 0x1267}


def log(*a):
    print(*a, flush=True)


# ============================================================== HashAB (C port)
_hab = None


def hashab():
    global _hab
    if _hab:
        return _hab
    src = os.path.join(HERE, "hashab", "hashab.c")
    lib = os.path.join(HERE, "build", "libhashab.dylib")
    deps = [src, os.path.join(HERE, "hashab", "hashab_tables.h"), os.path.join(HERE, "hashab", "hashab.h")]
    if not os.path.exists(lib) or os.path.getmtime(lib) < max(map(os.path.getmtime, deps)):
        os.makedirs(os.path.dirname(lib), exist_ok=True)
        subprocess.check_call(["cc", "-O2", "-shared", "-fPIC", "-o", lib, src])
    L = ctypes.CDLL(lib)
    L.hashab_compute.argtypes = [ctypes.c_char_p] * 4
    L.hashab_verify.argtypes = [ctypes.c_char_p] * 3
    L.hashab_verify.restype = ctypes.c_int
    L.hashab_extract_random.argtypes = [ctypes.c_char_p] * 2
    _hab = L
    return L


def hab_compute(sha1, guid):
    out = ctypes.create_string_buffer(57)
    hashab().hashab_compute(sha1, guid, os.urandom(23), out)
    return out.raw


def hab_verify(sig, sha1, guid):
    return hashab().hashab_verify(bytes(sig), sha1, guid) == 1


# ---- Locations.itdb.cbk
def cbk_body(loc):
    hs = b"".join(hashlib.sha1(loc[i:i + 1024]).digest() for i in range(0, len(loc), 1024))
    final = hashlib.sha1(hs).digest()
    return final, final + hs


def cbk_build(loc, guid):
    final, body = cbk_body(loc)
    return hab_compute(final, guid) + body


def cbk_verify(loc, cbk, guid):
    final, body = cbk_body(loc)
    return len(cbk) == 57 + len(body) and cbk[57:] == body and hab_verify(cbk[:57], final, guid)


# ---- iTunesCDB
def cdb_sha(f):
    d = bytearray(f)
    for o, n in ((0x18, 8), (0x32, 20), (0x58, 20), (0x72, 46), (0xAB, 57)):
        d[o:o + n] = bytes(n)
    return hashlib.sha1(d).digest()


def cdb_verify(f, guid):
    return len(f) >= 0xF4 and f[:4] == b"mhbd" and hab_verify(f[0xAB:0xAB + 57], cdb_sha(f), guid)


def cdb_sign(f, guid):
    f[0x30] = 3
    f[0x31] = 0
    f[0xAB:0xAB + 57] = hab_compute(cdb_sha(f), guid)


# ============================================================== device
def find_volume():
    for v in sorted(os.listdir("/Volumes")):
        p = os.path.join("/Volumes", v)
        if os.path.isdir(os.path.join(p, "iPod_Control", "iTunes", "iTunes Library.itlp")):
            return p
    return None


def find_guid():
    """FireWire GUID = the iPod's 16-hex-digit USB serial number."""
    try:
        tree = plistlib.loads(subprocess.check_output(["ioreg", "-p", "IOUSB", "-l", "-a"]))
    except Exception:
        return None
    found = []

    def walk(n):
        if isinstance(n, dict):
            if n.get("idVendor") == 0x05AC and n.get("idProduct") in IPOD_PIDS:
                s = n.get("USB Serial Number") or n.get("kUSBSerialNumberString") or ""
                if len(s) == 16:
                    found.append(bytes.fromhex(s))
            for v in n.values():
                walk(v)
        elif isinstance(n, list):
            for v in n:
                walk(v)
    walk(tree)
    return found[0] if len(found) == 1 else None


# ============================================================== sort order
class _CFRange(ctypes.Structure):
    _fields_ = [("location", ctypes.c_long), ("length", ctypes.c_long)]


class _CF:
    def __init__(self):
        cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
        cf.CFStringCreateWithBytes.restype = ctypes.c_void_p
        cf.CFStringCreateWithBytes.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.c_uint32, ctypes.c_bool]
        cf.CFLocaleCreate.restype = ctypes.c_void_p
        cf.CFLocaleCreate.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
        cf.CFStringCompareWithOptionsAndLocale.restype = ctypes.c_long
        cf.CFStringCompareWithOptionsAndLocale.argtypes = [ctypes.c_void_p, ctypes.c_void_p, _CFRange, ctypes.c_ulong, ctypes.c_void_p]
        cf.CFStringGetLength.restype = ctypes.c_long
        cf.CFStringGetLength.argtypes = [ctypes.c_void_p]
        cf.CFRelease.argtypes = [ctypes.c_void_p]
        self.cf = cf
        self.loc = cf.CFLocaleCreate(None, self.s("zh_CN"))
        self.cache = {}

    def s(self, text):
        b = text.encode("utf-8")
        return self.cf.CFStringCreateWithBytes(None, b, len(b), 0x08000100, False)

    def str(self, text):
        r = self.cache.get(text)
        if r is None:
            r = self.cache[text] = self.s(text)
        return r

    def compare(self, a, b):
        sa, sb = self.str(a), self.str(b)
        # case | numeric | diacritic | width insensitive
        return self.cf.CFStringCompareWithOptionsAndLocale(
            sa, sb, _CFRange(0, self.cf.CFStringGetLength(sa)), 1 | 64 | 128 | 256, self.loc)


_cf = None


def _category(s):
    if not s:
        return 5
    c = s[0]
    o = ord(c)
    cat = unicodedata.category(c)
    # order seen in this iPod's iTunes-written library (zh): Han (pinyin), Latin, kana, digits
    if cat == "Nd":
        return 3
    if 0x3040 <= o <= 0x30FF or 0xFF66 <= o <= 0xFF9F:
        return 2
    if 0x3400 <= o <= 0x9FFF or 0xF900 <= o <= 0xFAFF or o > 0xFFFF:
        return 0
    if cat.startswith("L"):
        return 1
    return 4


def sort_cmp(x, y):
    """Han (pinyin), Latin, kana, digits, symbols — category first, then a zh_CN collation."""
    global _cf
    x = x or ""
    y = y or ""
    cx, cy = _category(x), _category(y)
    if cx != cy:
        return -1 if cx < cy else 1
    if _cf is None:
        _cf = _CF()
    return _cf.compare(x, y)


def make_sort_name(name):
    s = name.strip()
    for art in ("the ", "a ", "an "):
        if len(s) > len(art) and s.lower().startswith(art):
            s = s[len(art):]
            break
    i = 0
    while i < len(s) - 1 and not (unicodedata.category(s[i]).startswith("L") or unicodedata.category(s[i]) == "Nd"):
        i += 1
    return s[i:]


def merge_rank(rows):
    """rows: (id, key, old_order, dirty) -> {id: dense 1-based rank}, keeping existing order."""
    def clean(r):
        return not r[3] and r[2] is not None and 0 < r[2] < UNKNOWN
    lst = sorted([r for r in rows if clean(r)], key=lambda r: (r[2], r[0]))
    pending = sorted([r for r in rows if not clean(r)], key=functools.cmp_to_key(lambda a, b: sort_cmp(a[1], b[1])))
    for r in pending:
        lo, hi = 0, len(lst)
        while lo < hi:
            mid = (lo + hi) // 2
            if sort_cmp(lst[mid][1], r[1]) <= 0:
                lo = mid + 1
            else:
                hi = mid
        lst.insert(lo, r)
    out, rank, prev = {}, 0, None
    for r in lst:
        same = prev is not None and (prev[2] == r[2] if clean(prev) and clean(r) else sort_cmp(prev[1], r[1]) == 0)
        if not same:
            rank += 1
        out[r[0]] = rank
        prev = r
    return out


def core_data_now():
    return int((datetime.datetime.now() - datetime.datetime(2001, 1, 1)).total_seconds())


def mac_now():
    return int((datetime.datetime.now() - datetime.datetime(1904, 1, 1)).total_seconds())


def new_pid():
    while True:
        v = struct.unpack("<q", os.urandom(8))[0]
        if v:
            return v


# ============================================================== song model
FORMATS = {  # kind -> (audio_format, extension code, kind name, cdb file type, cdb 0x90)
    "mp3": (301, 0x4D503320, "MPEG 音频文件", 0x4D503320, 0x0C),
    "aac": (502, 0x4D344120, "AAC 音频文件", 0x4D344120, 0x33),
    "alac": (503, 0x4D344120, "Apple Lossless 音频文件", 0x4D344120, 0x33),
    "wav": (110, 0x57415620, "WAV 音频文件", 0x57415620, 0x16),
    "aiff": (111, 0x41494646, "AIFF 音频文件", 0x41494646, 0x16),
}
NATIVE = {".mp3": "mp3", ".m4a": "aac", ".aac": "aac", ".wav": "wav", ".aif": "aiff", ".aiff": "aiff"}
CONVERT = {".flac", ".ogg", ".opus", ".wma", ".ape"}


class Song:
    def __init__(self, path):
        self.path = path            # source file
        self.prepared = path        # file copied to the iPod
        self.ext = ".mp3"
        self.kind = "mp3"
        self.title = os.path.splitext(os.path.basename(path))[0]
        self.artist = self.album = self.album_artist = self.genre = self.composer = self.comment = None
        self.sort_title = self.sort_artist = self.sort_album = self.sort_album_artist = None
        self.track_number = self.track_count = self.disc_number = self.disc_count = self.year = 0
        self.compilation = False
        self.duration_ms = 0.0
        self.bitrate = 0            # kbps
        self.sample_rate = 44100
        self.channels = 2
        self.size = 0
        self.netease_id = None


def ffprobe(path):
    out = subprocess.check_output(["ffprobe", "-v", "error", "-print_format", "json",
                                   "-show_format", "-show_streams", path])
    return json.loads(out)


def _num(v):
    try:
        return int(str(v).split("/")[0])
    except Exception:
        return 0


def _cnt(v):
    p = str(v or "").split("/")
    return _num(p[1]) if len(p) > 1 else 0


def read_song(path):
    s = Song(path)
    ext = os.path.splitext(path)[1].lower()
    info = ffprobe(path)
    fmt = info.get("format", {})
    st = next((x for x in info.get("streams", []) if x.get("codec_type") == "audio"), {})
    tags = {k.lower(): v.strip() for k, v in (fmt.get("tags") or {}).items() if isinstance(v, str) and v.strip()}
    tags.update({k.lower(): v.strip() for k, v in (st.get("tags") or {}).items()
                 if isinstance(v, str) and v.strip() and k.lower() not in tags})
    s.title = tags.get("title") or s.title
    s.artist = tags.get("artist")
    s.album = tags.get("album")
    s.album_artist = tags.get("album_artist") or tags.get("albumartist")
    s.genre = tags.get("genre")
    s.composer = tags.get("composer")
    s.comment = tags.get("comment")
    s.sort_title = tags.get("sort_name") or tags.get("titlesort")
    s.sort_artist = tags.get("sort_artist") or tags.get("artistsort")
    s.sort_album = tags.get("sort_album") or tags.get("albumsort")
    s.sort_album_artist = tags.get("sort_album_artist") or tags.get("albumartistsort")
    s.track_number, s.track_count = _num(tags.get("track")), _cnt(tags.get("track"))
    s.disc_number, s.disc_count = _num(tags.get("disc")), _cnt(tags.get("disc"))
    s.year = _num((tags.get("date") or tags.get("year") or "")[:4])
    s.compilation = tags.get("compilation") == "1"
    _tech(s, info)
    if ext in CONVERT:
        s.ext, s.kind = ".m4a", "alac"
    elif ext in NATIVE:
        s.ext = ".m4a" if ext == ".aac" else ext
        s.kind = NATIVE[ext]
        if s.kind == "aac" and st.get("codec_name") == "alac":
            s.kind = "alac"
    else:
        raise ValueError(f"不支持的格式: {path}")
    s.size = os.path.getsize(path)
    return s


def _tech(s, info):
    fmt = info.get("format", {})
    st = next((x for x in info.get("streams", []) if x.get("codec_type") == "audio"), {})
    d = float(fmt.get("duration") or st.get("duration") or 0)
    if d > 0:
        s.duration_ms = d * 1000.0
    br = int(st.get("bit_rate") or fmt.get("bit_rate") or 0)
    if br:
        s.bitrate = int(round(br / 1000))
    if st.get("sample_rate"):
        s.sample_rate = int(st["sample_rate"])
    if st.get("channels"):
        s.channels = int(st["channels"])


def prepare(s, work, aac=False):
    """Convert formats the iPod cannot play; refresh technical fields from the result."""
    if os.path.splitext(s.path)[1].lower() not in CONVERT:
        s.prepared = s.path
        return
    out = os.path.join(work, f"tx{random.randrange(1 << 30)}.m4a")
    codec = ["-c:a", "aac", "-b:a", "256k"] if aac else ["-c:a", "alac", "-sample_fmt", "s16p"]
    subprocess.check_call(["ffmpeg", "-v", "error", "-y", "-i", s.path, "-map", "0:a:0", *codec,
                           "-ar", "44100", "-ac", "2", "-map_metadata", "0", out])
    s.prepared, s.ext, s.kind = out, ".m4a", ("aac" if aac else "alac")
    _tech(s, ffprobe(out))
    s.size = os.path.getsize(out)


# ============================================================== SQLite library
class LibraryDb:
    def __init__(self, d, readonly=False):
        uri = "file:" + os.path.join(d, "Library.itdb") + ("?mode=ro" if readonly else "")
        self.c = sqlite3.connect(uri, uri=True, isolation_level=None)
        self.c.execute("ATTACH DATABASE ? AS loc", (os.path.join(d, "Locations.itdb"),))
        if not readonly:
            self.c.execute("ATTACH DATABASE ? AS dyn", (os.path.join(d, "Dynamic.itdb"),))
            self.c.execute("ATTACH DATABASE ? AS ext", (os.path.join(d, "Extras.itdb"),))
        self.albums, self.artists, self.track_artists, self.composers, self.genres = set(), set(), set(), set(), set()
        self.dirty_items = set()
        self.d_albums, self.d_artists, self.d_track_artists, self.d_composers, self.d_genres = set(), set(), set(), set(), set()

    def close(self):
        self.c.close()

    def x(self, sql, *p):
        return self.c.execute(sql, p)

    def one(self, sql, *p):
        r = self.c.execute(sql, p).fetchone()
        return None if r is None else r[0]

    def begin(self):
        self.x("BEGIN")

    def commit(self):
        self.x("COMMIT")

    # ---- reading
    def track_count(self):
        return self.one("SELECT COUNT(*) FROM item")

    def empty_locations(self):
        return self.one("""SELECT COUNT(*) FROM item i LEFT JOIN loc.location l ON l.item_pid = i.pid AND l.sub_id = 0
                           WHERE l.location IS NULL OR l.location = ''""")

    def all_locations(self):
        return {r[0].lower() for r in self.x("SELECT location FROM loc.location") if r[0]}

    def find(self, title, artist):
        return self.one("SELECT pid FROM item WHERE title = ? AND IFNULL(artist,'') = IFNULL(?, '')", title, artist)

    # ---- entities
    def _unknown(self, table, col, create):
        v = self.one(f"SELECT {col} FROM {table} WHERE is_unknown = 1 ORDER BY {col} LIMIT 1")
        return v if v is not None else create()

    def genre(self, name):
        if not (name or "").strip():
            def mk():
                nid = (self.one("SELECT MAX(id) FROM genre_map") or 0) + 1
                self.x("INSERT INTO genre_map (id, genre, genre_order, is_unknown, has_music) VALUES (?, 'Unknown Genre', ?, 1, 1)", nid, UNKNOWN)
                return nid
            i = self._unknown("genre_map", "id", mk)
        else:
            i = self.one("SELECT id FROM genre_map WHERE genre = ? AND is_unknown = 0", name) or 0
            if not i:
                i = (self.one("SELECT MAX(id) FROM genre_map") or 0) + 1
                self.x("INSERT INTO genre_map (id, genre, genre_order, is_unknown, has_music) VALUES (?, ?, 0, 0, 1)", i, name)
                self.d_genres.add(i)
        self.genres.add(i)
        return i

    def track_artist(self, name, sort):
        if not (name or "").strip():
            def mk():
                np_ = (self.one("SELECT MAX(pid) FROM track_artist") or 0) + 1
                self.x("INSERT INTO track_artist (pid, name, name_order, sort_name, has_songs, is_unknown) VALUES (?, 'Unknown Artist', ?, 'Unknown Artist', 1, 1)", np_, UNKNOWN)
                return np_
            p = self._unknown("track_artist", "pid", mk)
        else:
            p = self.one("SELECT pid FROM track_artist WHERE name = ? AND is_unknown = 0", name) or 0
            if not p:
                p = (self.one("SELECT MAX(pid) FROM track_artist") or 0) + 1
                self.x("INSERT INTO track_artist (pid, name, name_order, sort_name, has_songs, is_unknown) VALUES (?, ?, 0, ?, 1, 0)",
                       p, name, sort or make_sort_name(name))
                self.d_track_artists.add(p)
        self.track_artists.add(p)
        return p

    def artist(self, name, sort):
        if not (name or "").strip():
            def mk():
                np_ = new_pid()
                self.x("INSERT INTO artist (pid, kind, artwork_status, name, name_order, sort_name, is_unknown, has_songs) VALUES (?, 2, 0, 'Unknown Artist', ?, 'Unknown Artist', 1, 1)", np_, UNKNOWN)
                return np_
            p = self._unknown("artist", "pid", mk)
        else:
            p = self.one("SELECT pid FROM artist WHERE name = ? AND is_unknown = 0 ORDER BY has_songs DESC LIMIT 1", name) or 0
            if not p:
                p = new_pid()
                self.x("INSERT INTO artist (pid, kind, artwork_status, name, name_order, sort_name, is_unknown, has_songs) VALUES (?, 2, 0, ?, 0, ?, 0, 1)",
                       p, name, sort or make_sort_name(name))
                self.d_artists.add(p)
        self.artists.add(p)
        return p

    def album(self, name, sort, artist_pid):
        cols = ("INSERT INTO album (pid, kind, artwork_status, artist_pid, name, name_order, is_unknown, has_songs, sort_order, "
                "artist_order, sort_name, artist_count_calc, item_count) ")
        if not (name or "").strip():
            def mk():
                np_ = new_pid()
                self.x(cols + "VALUES (?, 2, 0, ?, 'Unknown Album', ?, 1, 1, 0, ?, 'Unknown Album', 0, 0)", np_, artist_pid, UNKNOWN, UNKNOWN)
                return np_
            p = self._unknown("album", "pid", mk)
        else:
            p = self.one("SELECT pid FROM album WHERE name = ? AND artist_pid = ? AND is_unknown = 0", name, artist_pid) or 0
            if not p:
                p = new_pid()
                self.x(cols + "VALUES (?, 2, 0, ?, ?, 0, 0, 1, 0, 0, ?, 0, 0)", p, artist_pid, name, sort or make_sort_name(name))
                self.d_albums.add(p)
        self.albums.add(p)
        return p

    def composer(self, name):
        if not (name or "").strip():
            def mk():
                np_ = (self.one("SELECT MAX(pid) FROM composer") or 0) + 1
                self.x("INSERT INTO composer (pid, name, name_order, sort_name, is_unknown, has_music) VALUES (?, 'Unknown Composer', ?, 'Unknown Composer', 1, 1)", np_, UNKNOWN)
                return np_
            p = self._unknown("composer", "pid", mk)
        else:
            p = self.one("SELECT pid FROM composer WHERE name = ? AND is_unknown = 0", name) or 0
            if not p:
                p = (self.one("SELECT MAX(pid) FROM composer") or 0) + 1
                self.x("INSERT INTO composer (pid, name, name_order, sort_name, is_unknown, has_music) VALUES (?, ?, 0, ?, 0, 1)",
                       p, name, make_sort_name(name))
                self.d_composers.add(p)
        self.composers.add(p)
        return p

    def kind_id(self, kind):
        i = self.one("SELECT id FROM location_kind_map WHERE kind = ?", kind)
        if i is not None:
            return i
        n = (self.one("SELECT MAX(id) FROM location_kind_map") or 0) + 1
        self.x("INSERT INTO location_kind_map (id, kind) VALUES (?, ?)", n, kind)
        return n

    def base_location_id(self):
        i = self.one("SELECT id FROM loc.base_location WHERE path = 'iPod_Control/Music'")
        if i is not None:
            return i
        n = (self.one("SELECT MAX(id) FROM loc.base_location") or 0) + 1
        self.x("INSERT INTO loc.base_location (id, path) VALUES (?, 'iPod_Control/Music')", n)
        return n

    def master(self):
        v = self.one("SELECT primary_container_pid FROM db_info LIMIT 1")
        if v is None:
            v = self.one("SELECT pid FROM container WHERE distinguished_kind IS NULL OR distinguished_kind = 0 ORDER BY name_order LIMIT 1")
        if v is None:
            raise RuntimeError("找不到主播放列表 (master container)")
        return v

    # ---- add
    def add_track(self, s, location):
        while True:
            pid = new_pid()
            if self.one("SELECT 1 FROM item WHERE pid = ?", pid) is None:
                break
        now = core_data_now()
        aa_name = s.album_artist or s.artist
        aa_sort = s.sort_album_artist if s.album_artist else s.sort_artist
        genre_id = self.genre(s.genre)
        ta = self.track_artist(s.artist, s.sort_artist)
        ar = self.artist(aa_name, aa_sort)
        al = self.album(s.album, s.sort_album, ar)
        co = self.composer(s.composer)
        master = self.master()
        mx = self.one("SELECT MAX(physical_order) FROM item")
        phys = (mx if mx is not None else -1) + 1

        def sn(v, sort):
            return None if v is None else (sort or make_sort_name(v))
        self.x("""INSERT INTO item (pid, media_kind, is_song, date_modified, year, is_compilation, artwork_status, artwork_cache_id,
                 total_time_ms, track_number, track_count, disc_number, disc_count, genre_id, album_pid, artist_pid, composer_pid,
                 title, artist, album, album_artist, composer, sort_title, sort_artist, sort_album, sort_album_artist, sort_composer,
                 title_order, artist_order, album_order, genre_order, composer_order, album_artist_order, series_name_order,
                 comment, track_artist_pid, physical_order, has_lyrics, date_released)
               VALUES (?, 1, 1, ?, ?, ?, 2, 0, ?, ?, ?, ?, ?, ?, ?, ?, ?,
                 ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 0, 0, 0, 0, 0, 0, 100, ?, ?, ?, 0, 0)""",
               pid, now, s.year, 1 if s.compilation else 0, float(round(s.duration_ms)),
               s.track_number, s.track_count, s.disc_number, s.disc_count, genre_id, al, ar, co,
               s.title, s.artist, s.album, s.album_artist, s.composer,
               s.sort_title or make_sort_name(s.title), sn(s.artist, s.sort_artist), sn(s.album, s.sort_album),
               sn(s.album_artist, s.sort_album_artist), s.composer, s.comment, ta, phys)
        afmt, ext, kind, _, _ = FORMATS[s.kind]
        samples = int(round(s.duration_ms / 1000.0 * s.sample_rate))
        self.x("INSERT INTO avformat_info (item_pid, sub_id, audio_format, bit_rate, channels, sample_rate, duration) VALUES (?, 0, ?, ?, 0, ?, ?)",
               pid, afmt, s.bitrate, float(s.sample_rate), samples)
        self.x("INSERT INTO item_to_container (item_pid, container_pid, physical_order, shuffle_order) VALUES (?, ?, ?, NULL)", pid, master, phys)
        self.x("""INSERT INTO loc.location (item_pid, sub_id, base_location_id, location_type, location, extension, kind_id, date_created, file_size)
                  VALUES (?, 0, ?, ?, ?, ?, ?, ?, ?)""",
               pid, self.base_location_id(), 0x46494C45, location, ext, self.kind_id(kind), now, s.size)
        self.x("INSERT INTO dyn.item_stats (item_pid) VALUES (?)", pid)
        self.dirty_items.add(pid)
        return pid

    # ---- derived data
    def finish(self):
        self._renumber()
        self._aggregates()
        self._orders()
        self.x("UPDATE track_size_calc SET size = (SELECT IFNULL(SUM(l.file_size), 0) FROM loc.location l JOIN item i ON i.pid = l.item_pid WHERE i.media_kind = 1) WHERE kind = 'audio'")
        self.x("UPDATE container SET date_modified = ? WHERE pid = ?", core_data_now(), self.master())

    def _renumber(self):
        m = self.master()
        pids = [r[0] for r in self.x("SELECT pid FROM item ORDER BY physical_order, pid").fetchall()]
        for i, p in enumerate(pids):
            self.x("UPDATE item SET physical_order = ? WHERE pid = ? AND (physical_order IS NULL OR physical_order <> ?)", i, p, i)
            self.x("UPDATE item_to_container SET physical_order = ? WHERE item_pid = ? AND container_pid = ? AND (physical_order IS NULL OR physical_order <> ?)", i, p, m, i)

    def _aggregates(self):
        for a in self.albums:
            n = self.one("SELECT COUNT(*) FROM item WHERE album_pid = ?", a)
            if n == 0 and self.one("SELECT is_unknown FROM album WHERE pid = ?", a) != 1:
                self.x("DELETE FROM album WHERE pid = ?", a)
                continue
            self.x("""UPDATE album SET item_count = ?, has_songs = ?,
                     artist_count_calc = (SELECT COUNT(DISTINCT track_artist_pid) FROM item WHERE album_pid = ?),
                     has_any_compilations = (SELECT IFNULL(MAX(is_compilation), 0) FROM item WHERE album_pid = ?)
                   WHERE pid = ?""", n, 1 if n else 0, a, a, a)
        for a in self.artists:
            n = self.one("SELECT COUNT(*) FROM item WHERE artist_pid = ?", a)
            used = self.one("SELECT 1 FROM album WHERE artist_pid = ? LIMIT 1", a) is not None
            if n == 0 and self.one("SELECT is_unknown FROM artist WHERE pid = ?", a) != 1 and not used:
                self.x("DELETE FROM artist WHERE pid = ?", a)
                continue
            self.x("""UPDATE artist SET has_songs = ?,
                     album_count = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE artist_pid = ?),
                     has_non_compilation_tracks = (SELECT COUNT(*) > 0 FROM item WHERE artist_pid = ? AND IFNULL(is_compilation, 0) = 0)
                   WHERE pid = ?""", 1 if n else 0, a, a, a)
        for a in self.track_artists:
            n = self.one("SELECT COUNT(*) FROM item WHERE track_artist_pid = ?", a)
            if n == 0 and self.one("SELECT is_unknown FROM track_artist WHERE pid = ?", a) != 1:
                self.x("DELETE FROM track_artist WHERE pid = ?", a)
                continue
            self.x("""UPDATE track_artist SET has_songs = ?,
                     album_count = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE track_artist_pid = ?),
                     has_non_compilation_tracks = (SELECT COUNT(*) > 0 FROM item WHERE track_artist_pid = ? AND IFNULL(is_compilation, 0) = 0)
                   WHERE pid = ?""", 1 if n else 0, a, a, a)
        for a in self.composers:
            n = self.one("SELECT COUNT(*) FROM item WHERE composer_pid = ?", a)
            if n == 0 and self.one("SELECT is_unknown FROM composer WHERE pid = ?", a) != 1:
                self.x("DELETE FROM composer WHERE pid = ?", a)
                continue
            self.x("UPDATE composer SET has_music = ? WHERE pid = ?", 1 if n else 0, a)
        for g in self.genres:
            n = self.one("SELECT COUNT(*) FROM item WHERE genre_id = ?", g)
            if n == 0 and self.one("SELECT is_unknown FROM genre_map WHERE id = ?", g) != 1:
                self.x("DELETE FROM genre_map WHERE id = ?", g)
                continue
            self.x("""UPDATE genre_map SET has_music = ?,
                     artist_count_calc = (SELECT COUNT(DISTINCT track_artist_pid) FROM item WHERE genre_id = ?),
                     album_count_calc = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE genre_id = ?),
                     compilation_count_calc = (SELECT COUNT(DISTINCT album_pid) FROM item WHERE genre_id = ? AND is_compilation = 1),
                     album_artist_count_calc = (SELECT COUNT(DISTINCT artist_pid) FROM item WHERE genre_id = ?)
                   WHERE id = ?""", 1 if n else 0, g, g, g, g, g)

    def _rank_table(self, table, idc, namec, sortc, orderc, dirty, mult):
        rows = self.x(f"SELECT {idc}, {namec}, {sortc}, {orderc}, is_unknown FROM {table}").fetchall()
        named = [(r[0], r[2] if r[2] is not None else r[1], r[3], r[0] in dirty)
                 for r in rows if (r[4] or 0) != 1 and r[1] is not None]
        ranks = merge_rank(named)
        mx = max(ranks.values()) if ranks else 0
        out = {}
        for i, name, _, old, unk in rows:
            order = UNKNOWN if (unk or 0) == 1 else (mx + 1) * mult if name is None else ranks[i] * mult
            out[i] = order
            if old != order:
                self.x(f"UPDATE {table} SET {orderc} = ? WHERE {idc} = ?", order, i)
        return out, mx * mult

    def _orders(self):
        genre, max_genre = self._rank_table("genre_map", "id", "genre", "genre", "genre_order", self.d_genres, 1)
        ta, max_ta = self._rank_table("track_artist", "pid", "name", "sort_name", "name_order", self.d_track_artists, 100)
        artist, _ = self._rank_table("artist", "pid", "name", "sort_name", "name_order", self.d_artists, 100)
        comp, max_co = self._rank_table("composer", "pid", "name", "sort_name", "name_order", self.d_composers, 100)
        alname, max_al = self._rank_table("album", "pid", "name", "sort_name", "name_order", self.d_albums, 100)

        album_sort = {}
        for pid, so, ao, apid, unk, name in self.x("SELECT pid, sort_order, artist_order, artist_pid, is_unknown, name FROM album").fetchall():
            unk = (unk or 0) == 1
            sort = max_al + 100 if unk else so if name is None else alname[pid]
            aorder = UNKNOWN if unk else artist[apid] if apid in artist else ao
            if sort is not None:
                album_sort[pid] = sort
            if sort != so or aorder != ao:
                self.x("UPDATE album SET sort_order = ?, artist_order = ? WHERE pid = ?", sort, aorder, pid)

        ta_unk, co_unk, genre_unk = max_ta + 100, max_co + 100, (max_genre + 1) * 100

        def pick(d, i, unk):
            o = d.get(i) if i is not None else None
            return unk if o is None or o == UNKNOWN else o
        items = self.x("""SELECT pid, title, sort_title, title_order, track_artist_pid, artist_pid, album_pid, genre_id, composer_pid,
                                 artist_order, album_artist_order, album_order, genre_order, composer_order,
                                 COALESCE(sort_album_artist, album_artist, sort_artist, artist) FROM item""").fetchall()
        tranks = merge_rank([(i[0], i[2] if i[2] is not None else (i[1] or ""), i[3], i[0] in self.dirty_items) for i in items])
        aaranks = merge_rank([(i[0], i[14], i[10], i[0] in self.dirty_items) for i in items if i[14] is not None])
        ar_unk = (max(aaranks.values()) if aaranks else 0) * 100 + 100
        for (p, _, _, ot, tap, _, alp, gid, cop, oa, oaa, oal, og, oc, _) in items:
            t = tranks[p] * 100
            a = pick(ta, tap, ta_unk)
            aa = aaranks[p] * 100 if p in aaranks else ar_unk
            al = album_sort.get(alp, max_al + 100) if alp is not None else max_al + 100
            go = genre.get(gid) if gid is not None else None
            g = go * 100 if go is not None and go != UNKNOWN else genre_unk
            c = pick(comp, cop, co_unk)
            if (t, a, aa, al, g, c) != (ot, oa, oaa, oal, og, oc):
                self.x("""UPDATE item SET title_order = ?, artist_order = ?, album_artist_order = ?, album_order = ?,
                          genre_order = ?, composer_order = ? WHERE pid = ?""", t, a, aa, al, g, c, p)


# ============================================================== iTunesCDB editor
LISTS = {b"mhla", b"mhli", b"mhlt", b"mhlp", b"mhlf"}
CONTAINERS = {b"mhsd", b"mhit", b"mhyp", b"mhip", b"mhia", b"mhii"}


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def w32(b, o, v):
    struct.pack_into("<I", b, o, v & 0xFFFFFFFF)


def w64(b, o, v):
    struct.pack_into("<Q", b, o, v & 0xFFFFFFFFFFFFFFFF)


class Chunk:
    __slots__ = ("tag", "h", "kids", "is_list")

    def __init__(self, tag, h, kids=None, is_list=False):
        self.tag, self.h, self.kids, self.is_list = tag, h, kids, is_list


class CdbEditor:
    def __init__(self, f):
        if f[:4] != b"mhbd":
            raise ValueError("iTunesCDB 头部不是 mhbd")
        hl = u32(f, 4)
        self.hdr = bytes(f[:hl])
        body = zlib.decompress(bytes(f[hl:]))
        self.sections, off = [], 0
        while off < len(body):
            c, off = self._parse(body, off)
            self.sections.append(c)
        if len(self.sections) != u32(self.hdr, 0x14):
            raise ValueError("iTunesCDB 区段数量不一致")

    def _parse(self, b, off):
        tag, hl, third = b[off:off + 4], u32(b, off + 4), u32(b, off + 8)
        if tag in LISTS:
            c = Chunk(tag, bytearray(b[off:off + hl]), [], True)
            p = off + hl
            for _ in range(third):
                k, p = self._parse(b, p)
                c.kids.append(k)
            return c, p
        if tag in CONTAINERS:
            end = off + third
            c = Chunk(tag, bytearray(b[off:off + hl]), [])
            p = off + hl
            while p < end:
                k, p = self._parse(b, p)
                c.kids.append(k)
            if p != end:
                raise ValueError(f"{tag} 长度不一致")
            return c, end
        if third < 8 or off + third > len(b):
            raise ValueError(f"无法解析的区块 {tag}")
        return Chunk(tag, bytearray(b[off:off + third])), off + third

    def _write(self, c, out):
        if c.kids is None:
            out += c.h
            return
        start = len(out)
        out += c.h
        for k in c.kids:
            self._write(k, out)
        h = bytearray(c.h)
        if c.is_list:
            w32(h, 8, len(c.kids))
        else:
            w32(h, 8, len(out) - start)
            mhods = sum(1 for k in c.kids if k.tag == b"mhod")
            if c.tag in (b"mhit", b"mhia", b"mhii", b"mhip"):
                w32(h, 12, mhods)
            if c.tag == b"mhyp":
                w32(h, 12, mhods)
                w32(h, 16, sum(1 for k in c.kids if k.tag == b"mhip"))
        out[start:start + len(h)] = h

    def build(self, guid):
        body = bytearray()
        for s in self.sections:
            self._write(s, body)
        f = bytearray(self.hdr) + zlib.compress(bytes(body), 6)
        w32(f, 8, len(f))
        w32(f, 0x14, len(self.sections))
        cdb_sign(f, guid)
        return f

    def _section(self, t):
        return next((s for s in self.sections if u32(s.h, 12) == t), None)

    def tracks(self):
        s = self._section(1)
        return s.kids[0].kids if s and s.kids else []

    def playlists(self):
        for t in (2, 3):
            s = self._section(t)
            if s and s.kids:
                yield from s.kids[0].kids

    def _next_id(self):
        mx = 0
        stack = list(self.sections)
        while stack:
            c = stack.pop()
            if c.tag in (b"mhit", b"mhia", b"mhii"):
                mx = max(mx, u32(c.h, 0x10))
            if c.tag == b"mhip":
                mx = max(mx, u32(c.h, 0x14))
            if c.kids:
                stack.extend(c.kids)
        return mx + 1

    @staticmethod
    def _mhod(t, v):
        s = v.encode("utf-16-le")
        b = bytearray(40 + len(s))
        b[0:4] = b"mhod"
        w32(b, 4, 24)
        w32(b, 8, len(b))
        w32(b, 12, t)
        w32(b, 0x18, 1)
        w32(b, 0x1c, len(s))
        w32(b, 0x20, 1)
        b[40:] = s
        return Chunk(b"mhod", b)

    @staticmethod
    def _empty_track_header():
        """mhit header for a library with no track to copy (cleared, or freshly restored):
        the fields every track has in this firmware's libraries; add_track fills in the rest.
        Same layout as NanoSYNC's empty_track_header()."""
        h = bytearray(0x270)
        h[0:4] = b"mhit"
        w32(h, 4, len(h))
        h[0x134:0x13a] = b"\x80" * 6
        h[0x168] = 1
        h[0x20c] = 2
        return h

    @staticmethod
    def _empty_playlist_entry():
        """master-playlist mhip with no entry to copy: header + one type-100 mhod at position 0."""
        ih = bytearray(0x4c)
        ih[0:4] = b"mhip"
        w32(ih, 4, len(ih))
        m = bytearray(0x2c)
        m[0:4] = b"mhod"
        w32(m, 4, 0x18)
        w32(m, 8, len(m))
        w32(m, 12, 100)
        return ih, [Chunk(b"mhod", m)]

    def add_track(self, pid, s, location):
        tracks = self.tracks()
        if not tracks and self._section(1) is None:
            raise RuntimeError("iTunesCDB 中没有曲目列表")
        tmpl = next((t for t in tracks if len(t.h) > 0xa4 and t.h[0xa4] == 2), tracks[0] if tracks else None)
        h = bytearray(tmpl.h) if tmpl is not None else self._empty_track_header()
        tid = self._next_id()
        now = mac_now()
        _, _, _, ftype, b90 = FORMATS[s.kind]
        n = min(len(h), 0x120) - 0x10
        h[0x10:0x10 + n] = bytes(n)
        if len(h) > 0x1e0 + 4:
            w32(h, 0x1e0, 0)
        if len(h) > 0x1f4 + 4:
            w32(h, 0x1f4, 0)
        w32(h, 0x10, tid)
        w32(h, 0x14, 1)
        w32(h, 0x18, ftype)
        h[0x1e] = 1 if s.compilation else 0
        w32(h, 0x20, now)
        w32(h, 0x24, s.size)
        w32(h, 0x28, int(round(s.duration_ms)))
        w32(h, 0x2c, s.track_number)
        w32(h, 0x30, s.track_count)
        w32(h, 0x34, s.year)
        w32(h, 0x38, s.bitrate)
        w32(h, 0x3c, s.sample_rate << 16)
        w32(h, 0x5c, s.disc_number)
        w32(h, 0x60, s.disc_count)
        w32(h, 0x68, now)
        w64(h, 0x70, pid)
        struct.pack_into("<H", h, 0x7e, 0xFFFF)
        struct.pack_into("<f", h, 0x88, float(s.sample_rate))
        h[0x90] = b90
        h[0xa4] = 2                     # no artwork
        w64(h, 0xa8, pid)
        h[0xb2] = 2
        w64(h, 0xbc, int(round(s.duration_ms / 1000.0 * s.sample_rate)))
        w32(h, 0xd0, 1)                 # media type: audio
        if len(h) >= 0x124:
            w32(h, 0x120, 0)
        if len(h) >= 0x130:
            w32(h, 0x12c, s.size)
        t = Chunk(b"mhit", h, [])
        for typ, v in ((1, s.title), (4, s.artist), (22, s.album_artist), (3, s.album), (5, s.genre),
                       (12, s.composer), (6, FORMATS[s.kind][2]), (2, ":iPod_Control:Music:" + location.replace("/", ":"))):
            if v:
                t.kids.append(self._mhod(typ, v))
        tracks.append(t)
        for pl in self.playlists():
            if pl.h[0x14] != 1:
                continue
            last = next((c for c in reversed(pl.kids) if c.tag == b"mhip"), None)
            if last is not None:
                ih, kids = bytearray(last.h), last.kids
            else:
                ih, kids = self._empty_playlist_entry()
            w32(ih, 0x14, self._next_id())
            w32(ih, 0x18, tid)
            w32(ih, 0x1c, now)
            w64(ih, 0x2c, pid)
            if len(ih) >= 0x44:
                w64(ih, 0x3c, struct.unpack("<Q", os.urandom(8))[0])
            mhip = Chunk(b"mhip", ih, [])
            for ch in kids:
                cp = bytearray(ch.h)
                if ch.tag == b"mhod" and u32(cp, 12) == 100 and len(cp) >= 0x1c:
                    w32(cp, 0x18, u32(cp, 0x18) + 1)     # position
                mhip.kids.append(Chunk(ch.tag, cp))
            pl.kids.append(mhip)


# ============================================================== NetEase downloads
def netease_pending(vol):
    cache = os.path.join(vol, "Data", "NetEase", "cache")
    done = imported_ids(vol)
    songs = []
    try:
        lines = open(os.path.join(cache, "index.txt"), encoding="utf-8").read().splitlines()
    except FileNotFoundError:
        return []
    for ln in lines:
        f = ln.split()
        if len(f) < 6 or f[5] != "1" or f[0] in done:
            continue
        path = os.path.join(cache, f"{f[0]}.{f[2]}")
        if not os.path.exists(path):
            continue
        s = read_song(path)
        s.netease_id = f[0]
        try:
            meta = open(os.path.join(cache, f[0] + ".txt"), encoding="utf-8").read().split("\n")
        except FileNotFoundError:
            meta = []
        meta += [""] * 4
        s.title = meta[0].strip() or s.title
        s.artist = meta[1].strip() or s.artist
        s.album = meta[2].strip() or s.album
        if not s.duration_ms and meta[3].strip().isdigit():
            s.duration_ms = float(meta[3])
        songs.append(s)
    return songs


def imported_path(vol):
    return os.path.join(vol, "Data", "NetEase", "ipod_library.txt")


def imported_ids(vol):
    try:
        return {ln.split()[0] for ln in open(imported_path(vol), encoding="utf-8") if ln.strip()}
    except FileNotFoundError:
        return set()


# ============================================================== main flow
def lib_dir(vol):
    return os.path.join(vol, "iPod_Control", "iTunes", "iTunes Library.itlp")


def cdb_path(vol):
    return os.path.join(vol, "iPod_Control", "iTunes", "iTunesCDB")


def verify_device(vol, guid):
    ld = lib_dir(vol)
    loc = open(os.path.join(ld, "Locations.itdb"), "rb").read()
    cbk = os.path.join(ld, "Locations.itdb.cbk")
    if os.path.exists(cbk) and not cbk_verify(loc, open(cbk, "rb").read(), guid):
        return "Locations.itdb.cbk 签名不一致（GUID 识别错误或数据库已损坏）"
    if os.path.exists(cdb_path(vol)) and not cdb_verify(open(cdb_path(vol), "rb").read(), guid):
        return "iTunesCDB 签名不一致"
    return None


def backup(vol, guid):
    d = os.path.join(BACKUP_ROOT, datetime.datetime.now().strftime("%Y%m%d-%H%M%S"))
    shutil.copytree(lib_dir(vol), os.path.join(d, "iTunes Library.itlp"))
    if os.path.exists(cdb_path(vol)):
        shutil.copy2(cdb_path(vol), d)
    with open(os.path.join(d, "device.txt"), "w") as f:
        f.write(f"{vol}\nGUID {guid.hex().upper()}\n{datetime.datetime.now().isoformat()}\n")
    return d


def replace_on_device(src, dst):
    tmp = dst + ".ipodimport-tmp"
    shutil.copyfile(src, tmp)
    fd = os.open(tmp, os.O_RDWR)
    os.fsync(fd)
    os.close(fd)
    os.replace(tmp, dst)


def restore(vol, bdir):
    lib = os.path.join(bdir, "iTunes Library.itlp")
    for f in os.listdir(lib):
        replace_on_device(os.path.join(lib, f), os.path.join(lib_dir(vol), f))
    if os.path.exists(os.path.join(bdir, "iTunesCDB")):
        replace_on_device(os.path.join(bdir, "iTunesCDB"), cdb_path(vol))


def new_location(vol, taken, ext):
    music = os.path.join(vol, "iPod_Control", "Music")
    folders = sorted(d for d in os.listdir(music) if len(d) == 3 and d[0] == "F" and d[1:].isdigit()) or [f"F{i:02d}" for i in range(20)]
    while True:
        name = "".join(random.choice("ABCDEFGHIJKLMNOPQRSTUVWXYZ") for _ in range(4))
        loc = f"{random.choice(folders)}/{name}{ext}"
        if loc.lower() not in taken and not os.path.exists(os.path.join(music, loc)):
            taken.add(loc.lower())
            return loc


def apply(vol, guid, songs, dry_run=False, aac=False):
    problem = verify_device(vol, guid)
    if problem:
        raise RuntimeError(problem + "；为安全起见已中止，没有修改 iPod。")
    work = tempfile.mkdtemp(prefix="ipodimport-")
    copied, bdir, written = [], None, False
    try:
        for f in DB_FILES:
            p = os.path.join(lib_dir(vol), f)
            if os.path.exists(p):
                shutil.copy2(p, work)
        has_cdb = os.path.exists(cdb_path(vol))
        if has_cdb:
            shutil.copy2(cdb_path(vol), os.path.join(work, "iTunesCDB"))
        if not dry_run:
            bdir = backup(vol, guid)
            log(f"备份: {bdir}")

        db = LibraryDb(work, readonly=True)
        taken = db.all_locations()
        dups = [s for s in songs if db.find(s.title, s.artist)]
        db.close()
        for s in dups:
            log(f"跳过（资料库已有同名歌曲）: {s.title} - {s.artist}")
        songs = [s for s in songs if s not in dups]
        if not songs:
            log("没有需要导入的歌曲。")
            return []

        for s in songs:
            prepare(s, work, aac)
        need = sum(s.size for s in songs)
        free = shutil.disk_usage(vol).free
        if need > free - 50 * 1024 * 1024:
            raise RuntimeError(f"iPod 空间不足：需要 {need >> 20} MB，剩余 {free >> 20} MB")

        locs = {}
        music = os.path.join(vol, "iPod_Control", "Music")
        for i, s in enumerate(songs):
            loc = new_location(vol, taken, s.ext)
            locs[id(s)] = loc
            if dry_run:
                continue
            dst = os.path.join(music, loc)
            log(f"复制 ({i + 1}/{len(songs)}) {s.title} -> {loc}")
            copied.append(dst)
            with open(s.prepared, "rb") as fi, open(dst, "xb") as fo:
                shutil.copyfileobj(fi, fo, 1 << 20)
                fo.flush()
                os.fsync(fo.fileno())
            s.size = os.path.getsize(dst)

        db = LibraryDb(work)
        expected = db.track_count()
        db.begin()
        pids = {}
        for s in songs:
            pids[id(s)] = db.add_track(s, locs[id(s)])
            expected += 1
        db.finish()
        db.commit()
        db.close()

        cdb = None
        if has_cdb:
            ed = CdbEditor(open(os.path.join(work, "iTunesCDB"), "rb").read())
            for s in songs:
                ed.add_track(pids[id(s)], s, locs[id(s)])
            cdb = ed.build(guid)
            open(os.path.join(work, "iTunesCDB"), "wb").write(cdb)
        locb = open(os.path.join(work, "Locations.itdb"), "rb").read()
        open(os.path.join(work, "Locations.itdb.cbk"), "wb").write(cbk_build(locb, guid))

        # self-check before touching the device database
        db = LibraryDb(work, readonly=True)
        n, empty = db.track_count(), db.empty_locations()
        integ = db.one("PRAGMA integrity_check")
        db.close()
        if n != expected:
            raise RuntimeError(f"自检失败：曲目数 {n} ≠ 预期 {expected}")
        if empty:
            raise RuntimeError("自检失败：存在没有文件位置的曲目")
        if integ != "ok":
            raise RuntimeError(f"自检失败：SQLite {integ}")
        if not cbk_verify(locb, open(os.path.join(work, "Locations.itdb.cbk"), "rb").read(), guid):
            raise RuntimeError("自检失败：cbk 签名无效")
        if cdb is not None:
            if not cdb_verify(cdb, guid):
                raise RuntimeError("自检失败：iTunesCDB 签名无效")
            if len(CdbEditor(cdb).tracks()) != expected:
                raise RuntimeError("自检失败：iTunesCDB 曲目数与 SQLite 不一致")
        log(f"自检通过：{expected} 首（新增 {len(songs)}）")

        if dry_run:
            log(f"[dry-run] 未写入 iPod；工作目录: {work}")
            work = None
            return songs

        written = True
        for f in ["Locations.itdb", "Library.itdb", "Dynamic.itdb", "Extras.itdb", "Locations.itdb.cbk"]:
            replace_on_device(os.path.join(work, f), os.path.join(lib_dir(vol), f))
        if cdb is not None:
            replace_on_device(os.path.join(work, "iTunesCDB"), cdb_path(vol))
        # The library is written and verified; from here on nothing may roll it back.
        written = False
        copied = []
        ncm = [s for s in songs if s.netease_id]
        if ncm:
            try:
                os.makedirs(os.path.dirname(imported_path(vol)), exist_ok=True)
                with open(imported_path(vol), "a", encoding="utf-8") as f:
                    for s in ncm:
                        f.write(f"{s.netease_id} {pids[id(s)] & 0xFFFFFFFFFFFFFFFF:016x} {locs[id(s)]}\n")
            except OSError as e:
                log(f"警告：无法写入导入记录 {imported_path(vol)}（{e}），下次 --netease 可能重复导入这些歌")
        log(f"完成：新增 {len(songs)} 首。请先推出 iPod 再拔线。")
        return songs
    except BaseException:
        if written and bdir:
            log("出错，正在从备份恢复数据库…")
            restore(vol, bdir)
        for f in copied:
            try:
                os.remove(f)
            except OSError:
                pass
        raise
    finally:
        if work:
            shutil.rmtree(work, ignore_errors=True)


def noop_check(d):
    """Recompute orders on a copy with nothing marked dirty; count changed rows."""
    work = tempfile.mkdtemp(prefix="ipodnoop-")
    for f in DB_FILES:
        if os.path.exists(os.path.join(d, f)):
            shutil.copy2(os.path.join(d, f), work)
    db = LibraryDb(work)
    db.begin()
    before = db.c.total_changes
    db.finish()
    changed = db.c.total_changes - before
    db.x("ATTACH DATABASE ? AS o", os.path.join(d, "Library.itdb"))
    diff = db.one("""SELECT COUNT(*) FROM item a JOIN o.item b ON a.pid = b.pid
        WHERE a.title_order <> b.title_order OR a.artist_order <> b.artist_order OR a.album_artist_order <> b.album_artist_order
           OR a.album_order <> b.album_order OR a.genre_order <> b.genre_order OR a.composer_order <> b.composer_order""")
    db.x("ROLLBACK")
    db.close()
    shutil.rmtree(work, ignore_errors=True)
    return changed, diff


def selftest():
    vecs = json.load(open(os.path.join(HERE, "hashab", "test-vectors.json")))
    bad = 0
    for v in vecs:
        sha1, uuid, target = (bytes.fromhex(v[k]) for k in ("sha1", "uuid", "target"))
        rnd = ctypes.create_string_buffer(23)
        hashab().hashab_extract_random(target, rnd)   # the random part is embedded in the signature
        out = ctypes.create_string_buffer(57)
        hashab().hashab_compute(sha1, uuid, rnd.raw, out)
        if out.raw != target or not hab_verify(target, sha1, uuid):
            bad += 1
    log(f"HashAB: {len(vecs) - bad}/{len(vecs)} 组测试向量通过")
    return 0 if bad == 0 else 1


def main():
    global BACKUP_ROOT
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="*")
    ap.add_argument("--netease", action="store_true", help="import songs downloaded by the NetEase app")
    ap.add_argument("--volume")
    ap.add_argument("--guid", help="16 hex digits (default: from the USB serial number)")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--aac", action="store_true", help="convert FLAC etc. to AAC 256k instead of ALAC")
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("--noop-check", metavar="DIR")
    ap.add_argument("--backup-dir", metavar="DIR", help=f"where backups go (default {BACKUP_ROOT})")
    ap.add_argument("--selftest", action="store_true", help="check HashAB against the reference vectors")
    a = ap.parse_args()

    if a.backup_dir:
        BACKUP_ROOT = os.path.abspath(os.path.expanduser(a.backup_dir))
    if a.selftest:
        return selftest()

    if a.noop_check:
        changed, diff = noop_check(a.noop_check)
        log(f"noop: {changed} 行被更新，{diff} 首歌的排序字段与原库不同")
        return 0 if diff == 0 else 1

    vol = a.volume or find_volume()
    if not vol:
        sys.exit("找不到 iPod（未挂载？）")
    guid = bytes.fromhex(a.guid) if a.guid else find_guid()
    if not guid or len(guid) != 8:
        sys.exit("无法确定 iPod 的 FireWire GUID，请用 --guid 指定")
    log(f"iPod: {vol}  GUID {guid.hex().upper()}")
    songs = netease_pending(vol) if a.netease else []
    songs += [read_song(f) for f in a.files]
    if a.limit:
        songs = songs[:a.limit]
    if not songs:
        log("没有需要导入的歌曲。")
        return 0
    for s in songs:
        log(f"  {s.title} - {s.artist or '?'} [{s.album or '?'}] {s.kind} {s.bitrate} kbps {s.duration_ms / 1000:.0f} s")
    apply(vol, guid, songs, dry_run=a.dry_run, aac=a.aac)
    return 0


if __name__ == "__main__":
    sys.exit(main())
