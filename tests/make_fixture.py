#!/usr/bin/env python3
"""Build a fake Lutris + RetroArch tree for divan tests/screenshots."""
import json, os, sqlite3, struct, sys, zlib

root = sys.argv[1]
data = os.path.join(root, "data")
config = os.path.join(root, "config")
ra = os.path.join(root, "retroarch")
for d in [data + "/coverart", config + "/games", ra + "/playlists"]:
    os.makedirs(d, exist_ok=True)

def png(path, w, h, rgb):
    def chunk(tag, payload):
        c = struct.pack(">I", len(payload)) + tag + payload
        return c + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
    raw = b"".join(b"\x00" + bytes(rgb) * w for _ in range(h))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)))
        f.write(chunk(b"IDAT", zlib.compress(raw)))
        f.write(chunk(b"IEND", b""))

games = [
    ("Virtua Fighter 3", "virtua-fighter-3", "linux", "Sega - Model 3", 1996, 1, 12.5, 1766000000, (30, 60, 140)),
    ("Last Bronx", "last-bronx", "linux", "Arcade", 1996, 0, 3.2, 1765900000, (140, 40, 40)),
    ("Soul Surfer", "soul-surfer", "linux", "Sega - Naomi", 2001, 0, 1.1, 1765800000, (40, 140, 160)),
    ("Fahrenheit", "fahrenheit", "wine", "Windows", 2005, 1, 8.0, 1765700000, (160, 90, 30)),
    ("P.N.03", "pn03", "linux", "Nintendo - GameCube", 2003, 0, 0.5, 0, (90, 90, 100)),
    ("Bushido Blade 2", "bushido-blade-2", "linux", "Sony - PlayStation", 1998, 0, 2.4, 1765600000, (120, 30, 60)),
    ("Cannon Spike", "cannon-spike", "linux", "Sega - Dreamcast", 2000, 0, 0.9, 0, (200, 140, 40)),
    ("Urban Reign", "urban-reign", "linux", "Sony - PlayStation 2", 2005, 0, 4.4, 1765500000, (60, 60, 70)),
]
db = sqlite3.connect(os.path.join(data, "pga.db"))
db.executescript("""
DROP TABLE IF EXISTS games; DROP TABLE IF EXISTS categories;
DROP TABLE IF EXISTS games_categories;
CREATE TABLE games (id INTEGER PRIMARY KEY, name TEXT, slug TEXT, runner TEXT,
  platform TEXT, year INTEGER, favorite INTEGER, installed INTEGER,
  playtime REAL, lastplayed INTEGER, configpath TEXT, directory TEXT);
CREATE TABLE categories (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE games_categories (game_id INTEGER, category_id INTEGER);
INSERT INTO categories VALUES (1, 'RetroArch History'), (2, 'Fighting');
""")
for i, (name, slug, runner, platform, year, fav, hours, last, rgb) in enumerate(games, 1):
    db.execute("INSERT INTO games VALUES (?,?,?,?,?,?,?,?,?,?,?,?)",
               (i, name, slug, runner, platform, year, fav, 1, hours, last,
                f"{slug}-1700000000", "/roms"))
    if i <= 3:
        db.execute("INSERT INTO games_categories VALUES (?,1)", (i,))
    if "Fighter" in name or "Blade" in name or "Bronx" in name:
        db.execute("INSERT INTO games_categories VALUES (?,2)", (i,))
    png(os.path.join(data, "coverart", slug + ".png"), 300, 400, rgb)
    with open(os.path.join(config, "games", f"{slug}-1700000000.yml"), "w") as f:
        f.write(f"game:\n  exe: /usr/bin/retroarch\n  args: -L /cores/x.so /roms/{slug}.zip\n  working_dir: /home/user/.config/retroarch\n")
db.commit(); db.close()

history = {"version": "1.5", "items": [
    {"path": "/roms/vf3.zip", "label": "Virtua Fighter 3",
     "core_path": "/cores/supermodel.so", "core_name": "Sega - Model 3"},
    {"path": "/roms/lastbrnx.zip", "label": "",
     "core_path": "/cores/mame.so", "core_name": "Arcade (MAME)"},
    {"path": "/roms/soulsurf.zip", "label": "Soul Surfer",
     "core_path": "/cores/flycast.so", "core_name": "Sega - Flycast"},
]}
with open(os.path.join(ra, "playlists", "content_history.lpl"), "w") as f:
    json.dump(history, f)
with open(os.path.join(root, "radio.m3u"), "w") as f:
    f.write("#EXTM3U\n")
    f.write('#EXTINF:-1 group-title="Jazz",SomaFM Sonic Universe\nhttps://ice1.somafm.com/sonicuniverse-128-mp3\n')
    f.write('#EXTINF:-1 group-title="Jazz" tvg-logo="https://example.invalid/wbgo.png",WBGO Jazz 88.3\nhttps://ais-sa8.cdnstream1.com/3629_128.mp3\n')
    f.write('#EXTINF:-1 group-title="News/Talk",Nationwide 90FM (Jamaica)\nhttp://stream.zenolive.com/a3wmsfazfv5tv\n')
    f.write('#EXTINF:-1 group-title="News/Talk",Migrant FM\nhttps://halo.streamerr.co/listen/migrant_fm/radio.mp3\n')
print("fixture at", root)
