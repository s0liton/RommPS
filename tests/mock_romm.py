#!/usr/bin/env python3
"""In-memory stand-in for the RomM endpoints romm-sync uses, for tests.
It is not RomM. Please don't point anything real at it.

Negotiate follows backend/endpoints/sync.py from RomM 5.2.0.

    python3 tests/mock_romm.py 8899 [cert.pem]   (with a cert+key PEM, serves HTTPS)

POST /_admin/save adds a save as if another device uploaded it.
GET /_admin/dump returns everything the mock holds.
GET /_github/release stands in for GitHub's latest-release API: it serves
release.json from $MOCK_RELEASE_DIR, and /_github/assets/<name> the files next to it.
"""
import email.parser
import email.policy
import hashlib
import json
import os
import sys
import threading
import time
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlparse

LOCK = threading.Lock()
NOW = lambda: datetime.now(timezone.utc)

DB = {
    "platforms": [
        {"id": 1, "slug": "snes", "fs_slug": "snes", "name": "Super Nintendo", "display_name": "SNES",
         "rom_count": 3, "firmware_count": 1, "url_logo": ""},
        {"id": 2, "slug": "ps2", "fs_slug": "ps2", "name": "PlayStation 2", "display_name": "PS2",
         "rom_count": 2, "firmware_count": 0, "url_logo": ""},
        {"id": 3, "slug": "psp", "fs_slug": "psp", "name": "PlayStation Portable", "display_name": "PSP",
         "rom_count": 1, "firmware_count": 0, "url_logo": ""},
        {"id": 4, "slug": "ngc", "fs_slug": "ngc", "name": "GameCube", "display_name": "GameCube",
         "rom_count": 1, "firmware_count": 0, "url_logo": ""},
        {"id": 5, "slug": "psx", "fs_slug": "psx", "name": "PlayStation", "display_name": "PlayStation",
         "rom_count": 1, "firmware_count": 0, "url_logo": ""},
        {"id": 6, "slug": "n64", "fs_slug": "n64", "name": "Nintendo 64", "display_name": "N64",
         "rom_count": 2, "firmware_count": 0, "url_logo": ""},
    ],
    "roms": {
        10: {"id": 10, "platform_id": 1, "name": "Chrono Trigger", "fs_name": "Chrono Trigger (USA).sfc"},
        11: {"id": 11, "platform_id": 1, "name": "Super Metroid", "fs_name": "Super Metroid (USA).sfc",
             "summary": "A test summary.",
             # What RomM keeps of ScreenScraper's pictures, and its screenshots.
             "ss_metadata": {"box3d_path": "roms/1/11/box3d/box3d.png", "logo_path": "roms/1/11/logo/logo.png",
                             "box2d_url": "https://screenscraper.example/media.php?ssid=secret"},
             "merged_screenshots": ["/assets/romm/resources/roms/1/11/screenshots/0.jpg"],
             "metadatum": {"first_release_date": 764553600000, "publishers": ["Nintendo"], "developers": ["Nintendo R&D1"],
                           "genres": ["Platform", "Adventure"], "player_count": "1", "average_rating": 92.5},
             "hltb_metadata": {"main_story": 28800, "release_year": 1994},
             "rom_user": {"last_played": "2026-10-01T20:00:00", "status": "finished", "completion": 100, "rating": 9}},
        # One of two versions RomM has of the game.
        12: {"id": 12, "platform_id": 1, "name": "EarthBound", "fs_name": "EarthBound (USA).sfc",
             "regions": ["USA"], "revision": "1", "tags": ["!", "M3", "Beta"], "fs_extension": "sfc",
             "sibling_roms": [{"id": 99, "name": "EarthBound", "is_main_sibling": True}]},
        # A frontend's file a RomM scan lists as a game.
        13: {"id": 13, "platform_id": 1, "name": "systeminfo", "fs_name": "systeminfo.txt"},
        # .md is a Mega Drive ROM, not a readme.
        14: {"id": 14, "platform_id": 1, "name": "Mega Test", "fs_name": "Mega Test (USA).md"},
        20: {"id": 20, "platform_id": 2, "name": "Okami", "fs_name": "Okami.iso"},
        21: {"id": 21, "platform_id": 2, "name": "Other", "fs_name": "Other.iso"},
        22: {"id": 22, "platform_id": 2, "name": "Downhill Domination", "fs_name": "Downhill Domination (USA)",
             "files": [{"id": 23, "file_name": "Downhill Domination (USA).iso",
                        "content": b"ROM:Downhill Domination (USA).iso"}]},
        25: {"id": 25, "platform_id": 2, "name": "War of the Monsters", "fs_name": "War of the Monsters (USA)",
             "files": [{"id": 26, "file_name": "War of the Monsters (USA).cue",
                        "content": b'FILE "War of the Monsters (USA).bin" BINARY\n'},
                       {"id": 27, "file_name": "War of the Monsters (USA).bin",
                        "content": b"ROM:War of the Monsters (USA).bin"}]},
        30: {"id": 30, "platform_id": 3, "name": "Crisis Core", "fs_name": "Crisis Core (USA).iso"},
        40: {"id": 40, "platform_id": 4, "name": "Wind Waker", "fs_name": "Wind Waker (USA).iso"},
        50: {"id": 50, "platform_id": 5, "name": "Test Quest", "fs_name": "Test Quest (USA).bin"},
        60: {"id": 60, "platform_id": 6, "name": "Test Racer", "fs_name": "Test Racer (U).z64"},
        61: {"id": 61, "platform_id": 6, "name": "Other Racer", "fs_name": "Other Racer (U).z64"},
    },
    # The user's collections: one across platforms, one empty (hidden by
    # RommPS); and another user's public one, which RomM lists too.
    "collections": [
        {"id": 7, "name": "Favourites", "description": "The best ones", "rom_ids": [11, 20, 12],
         "user_id": 1, "owner_username": "tester", "is_public": False,
         "path_cover_small": "", "path_covers_small": ["/assets/romm/resources/roms/1/11/cover/small.png"]},
        {"id": 8, "name": "Empty", "description": None, "rom_ids": [],
         "user_id": 1, "owner_username": "tester", "is_public": False},
        {"id": 9, "name": "Arcade Nights", "description": "", "rom_ids": [11],
         "user_id": 2, "owner_username": "anna", "is_public": True},
    ],
    # A smart one (a saved filter): no description, its filter says what it holds.
    "smart_collections": [
        {"id": 3, "name": "SNES picks", "description": "", "filter_summary": "Platform: SNES", "rom_ids": [11, 12],
         "user_id": 1, "owner_username": "tester", "is_public": False},
    ],
    # Virtual ones, which RomM makes from metadata: string ids, grouped by type.
    "virtual_collections": [
        {"id": "genre-Action", "name": "Action", "type": "genre", "description": "", "rom_ids": [10, 14, 30],
         "is_virtual": True},
        {"id": "franchise-Metroid", "name": "Metroid", "type": "franchise", "description": "", "rom_ids": [11],
         "is_virtual": True},
    ],
    "firmware": [{"id": 1, "platform_id": 1, "file_name": "bsx.bin", "content": b"BSXBIOS"}],
    "saves": {},    # id -> save dict (+ "content")
    "states": {},
    "cards": {},    # id -> {"id", "name", "emulator", "versions": [bytes]}
    "device_syncs": {},  # (device_id, save_id) -> last_synced_at
    "sessions": {},
    "pending": {},  # device_code -> {"polls": n, "user_code":..}
    "play_sessions": [{"id": 1, "rom_id": 11, "duration_ms": 3600000}, {"id": 2, "rom_id": 11, "duration_ms": 1800000}],
    "cover_ts": {},   # rom id -> its cover's change stamp
    "asset_hits": 0,  # cover requests served
    "fail_collection": "",  # a collection whose games RomM answers with a 500 (Oct 29, franchises)
    "collection_fails": 0,  # those asked for
    "device_name": None,  # what the client last renamed its device to
    "max_upload": 0,  # bytes a save or state upload may be, 0 for no limit (RomM's is 512 MB)
    "refused_uploads": 0,  # uploads turned away for it
    "next_id": 100,
}
TOKEN = os.environ.get("MOCK_TOKEN", "rmm_" + "a" * 64)  # another token: another server
DEVICE_ID = "3f0e8c1a-0000-4000-8000-000000000001"
PER_USER = ("saves", "states", "cards", "sessions", "username", "user_id", "device_user_id", "device_name")
USERS = {1: {"token": TOKEN, "device": DEVICE_ID, "username": "tester", "user_id": 1},
         2: {"token": "rmm_" + "b" * 64, "device": "22222222-2222-4222-8222-222222222222", "saves": {}, "states": {}, "cards": {},
             "sessions": {}, "username": "ben", "user_id": 2, "device_user_id": 2, "device_name": None}}


def next_id():
    DB["next_id"] += 1
    return DB["next_id"]


def fault(mode, rom_ids=None):
    """The fault /_admin/fault set for mode, used up once; None when none is left. One set for
    some games ("ids") goes wrong only for a request about one of them, among rom_ids."""
    f = DB.get("faults", {}).get(mode)
    if not f or f["n"] <= 0 or (f["ids"] is not None and not set(f["ids"]) & set(rom_ids or [])):
        return None
    f["n"] -= 1
    return f


def rom_public(r):
    p = next(p for p in DB["platforms"] if p["id"] == r["platform_id"])
    stem = r["fs_name"].rsplit(".", 1)[0] if "." in r["fs_name"] else r["fs_name"]
    cover = "/assets/romm/resources/roms/%d/%d/cover/small.png?ts=%s" % (
        r["platform_id"], r["id"], DB["cover_ts"].get(r["id"], "2026-01-01 00:00:00"))
    large = cover.replace("/small.png", "/big.png")
    fs_path = r.get("fs_path", p["fs_slug"])
    if r.get("files"):
        # file_path is the file's folder: the game's own, or one inside it ("sub").
        files = [{"id": f["id"], "file_name": f["file_name"], "file_size_bytes": len(f["content"]),
                  "file_path": "/".join(x for x in (fs_path, r["fs_name"], f.get("sub", "")) if x),
                  "category": f.get("category", "content")} for f in r["files"]]
        return {**{k: v for k, v in r.items() if k != "files"}, "fs_name_no_ext": stem, "fs_path": fs_path,
                "fs_size_bytes": sum(f["file_size_bytes"] for f in files),
                "platform_slug": p["slug"], "platform_fs_slug": p["fs_slug"], "platform_display_name": p["name"],
                "has_multiple_files": len(files) > 1, "files": files,
                "md5_hash": hashlib.md5(b"".join(f["content"] for f in r["files"])).hexdigest(),
                "path_cover_small": cover, "path_cover_large": large}
    content = ("ROM:" + r["fs_name"]).encode()
    return {**r, "fs_name_no_ext": stem, "fs_path": fs_path, "fs_size_bytes": len(content), "platform_slug": p["slug"],
            "platform_fs_slug": p["fs_slug"], "platform_display_name": p["name"], "has_multiple_files": False, "files": [],
            "md5_hash": hashlib.md5(content).hexdigest(),
            # Like RomM's: the cover's path carries a stamp that changes with it.
            "path_cover_small": cover, "path_cover_large": large}


def save_public(s):
    return {k: (v.isoformat() if isinstance(v, datetime) else v) for k, v in s.items() if k != "content"}


def compare(client_hash, client_ts, server_hash, server_ts, synced):
    if client_hash and server_hash and client_hash == server_hash:
        return "no_op", "Content is identical"
    if synced:
        cc, sc = client_ts > synced, server_ts > synced
        if cc and sc:
            return "conflict", "Both sides changed since last sync"
        if cc:
            return "upload", "Client save is newer than last sync"
        if sc:
            return "download", "Server save is newer than last sync"
        return "no_op", "No changes since last sync"
    if client_ts > server_ts:
        return "upload", "Client save is newer (no sync history)"
    if server_ts > client_ts:
        return "download", "Server save is newer (no sync history)"
    return ("conflict", "Same timestamp but different content") if client_hash != server_hash else ("no_op", "")


def parse_ts(s):
    return datetime.fromisoformat(s.replace("Z", "+00:00")).astimezone(timezone.utc)


def content_hash(content):
    import io, zipfile
    buf = io.BytesIO(content)
    if zipfile.is_zipfile(buf):
        with zipfile.ZipFile(buf) as zf:
            lines = sorted(f"{i.filename}:{hashlib.md5(zf.read(i)).hexdigest()}" for i in zf.infolist() if not i.is_dir())
        return hashlib.md5("\n".join(lines).encode()).hexdigest()
    return hashlib.md5(content).hexdigest()


def new_save(rom_id, slot, emulator, file_name, content, device_id=None):
    sid = next_id()
    now = NOW()
    tagged = file_name
    if slot:
        stem, _, ext = file_name.rpartition(".")
        tagged = f"{stem} [{now.strftime('%Y-%m-%d_%H-%M-%S-%f')}].{ext}"
    s = {"id": sid, "rom_id": rom_id, "slot": slot, "emulator": emulator, "file_name": tagged,
         "file_size_bytes": len(content), "content_hash": content_hash(content),
         "created_at": now, "updated_at": now, "content": content}
    DB["saves"][sid] = s
    if device_id:
        DB["device_syncs"][(device_id, sid)] = now
    return s



def firmware_public(f):
    import hashlib
    return {"id": f["id"], "platform_id": f["platform_id"], "file_name": f["file_name"],
            "file_size_bytes": len(f["content"]), "md5_hash": hashlib.md5(f["content"]).hexdigest(),
            "is_verified": f.get("is_verified", False), "missing_from_fs": f.get("missing", False)}


def card_latest(c):
    """The one file in a card's newest version, as text (for the tests)."""
    import io, zipfile
    if not c["versions"]:
        return None
    z = zipfile.ZipFile(io.BytesIO(c["versions"][-1]["content"]))
    return z.read(z.namelist()[0]).decode("latin1") if z.namelist() else None


def card_latest_md5(c):
    import hashlib
    t = card_latest(c)
    return hashlib.md5(t.encode("latin1")).hexdigest() if t is not None else None


def platform_public(x):
    fw = [firmware_public(f) for f in DB["firmware"] if f["platform_id"] == x["id"]]
    out = {k: v for k, v in x.items() if k != "embed_firmware"} | {"firmware_count": len(fw)}
    if x.get("embed_firmware"):
        out["firmware"] = fw
    return out


BUSY_LOCK = threading.Lock()


class H(BaseHTTPRequestHandler):
    def log_message(self, fmt, *a):
        sys.stderr.write("[mock] " + (fmt % a) + "\n")

    def reply(self, code, obj=None, raw=None, ctype="application/json"):
        body = raw if raw is not None else json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def send_rom(self, data, ctype):
        """A game's file, honouring Range as RomM does; after _admin/cut, the
        next one stops halfway with the connection dropped."""
        rng, start, end = self.headers.get("Range", ""), 0, len(data) - 1
        if rng.startswith("bytes="):
            a, b = rng[6:].split("-")
            start, end = int(a or 0), min(int(b), end) if b else end
        with BUSY_LOCK:  # after _admin/busy, pieces of a download are turned away
            busy = rng.startswith("bytes=") and bool(b) and DB.get("busy", 0) > 0
            if busy:
                DB["busy"] -= 1
        if busy:
            return self.reply(429, {"detail": "Too many requests"})
        body = data[start:end + 1]
        self.send_response(206 if rng else 200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        if rng:
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, len(data)))
        self.end_headers()
        cut = DB.pop("cut_next", None)
        if cut is not None and DB.get("cut_after"):  # this one goes whole, a later one is cut
            DB["cut_after"] -= 1
            DB["cut_next"], cut = cut, None
        if cut is not None and cut < len(body):
            import socket
            self.wfile.write(body[:cut])
            self.wfile.flush()
            self.close_connection = True
            self.connection.shutdown(socket.SHUT_RDWR)
            return
        self.wfile.write(body)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def json_body(self):
        b = self.body()
        return json.loads(b) if b else {}

    def multipart_file(self, field):
        raw = self.body()
        msg = email.parser.BytesParser(policy=email.policy.default).parsebytes(
            b"Content-Type: " + self.headers["Content-Type"].encode() + b"\r\n\r\n" + raw)
        for part in msg.iter_parts():
            if part.get_param("name", header="content-disposition") == field:
                return part.get_filename(), part.get_payload(decode=True)
        return None, None

    def as_user(self, p, qs):
        # Two people on this RomM (tests/users_e2e.sh): each token is one's, with
        # saves of their own. /_admin calls say whose with ?user=2, and
        # _admin/next_user says who approves the pairings from there on.
        global TOKEN, DEVICE_ID
        who = 2 if self.headers.get("Authorization") == "Bearer " + USERS[2]["token"] else 1
        if p.startswith("/_admin/"):
            who = int(qs("user", 1))
        elif p == "/api/auth/device/token":
            who = DB.get("next_user", 1)
        was = USERS[DB.get("user_now", 1)]
        if DB.get("user_now", 1) != who:
            for k in PER_USER:
                was[k] = DB.get(k, was.get(k))  # never set: still what they started with
                DB[k] = USERS[who][k]
            DB["user_now"] = who
        TOKEN, DEVICE_ID = USERS[who]["token"], USERS[who]["device"]

    def authed(self):
        # After _admin/sign_out the token is one RomM no longer knows (deleted,
        # expired, its device removed) until the next pairing hands out another.
        if DB.get("signed_out") or self.headers.get("Authorization") != "Bearer " + TOKEN:
            self.reply(401, {"detail": "Not authenticated"})
            return False
        return True

    def route(self, method):
        u = urlparse(self.path)
        q = {k: v for k, v in parse_qs(u.query).items()}
        qs = lambda k, d=None: q.get(k, [d])[0]
        p = u.path
        parts = [unquote(x) for x in p.strip("/").split("/")]
        if SLOW["path"] and p.startswith(SLOW["path"]):
            time.sleep(SLOW["seconds"])
        with LOCK:
            self.as_user(p, qs)
            if p == "/_admin/next_user" and method == "POST":
                b = self.json_body()
                DB["next_user"], DB["hold_pairing"] = b["user"], b.get("hold", False)
                return self.reply(200, {"ok": True})
            if p == "/_admin/sign_out" and method == "POST":
                DB["signed_out"] = bool(self.json_body().get("on", True))
                return self.reply(200, {"ok": True})
            if p == "/_admin/stranger" and method == "POST":
                # Something else answers at the address from now on, as a router's own page does.
                DB["stranger"] = bool(self.json_body().get("on", True))
                return self.reply(200, {"ok": True})
            if DB.get("stranger") and not p.startswith("/_admin/"):
                self.body()
                return self.reply(401, {"error": {"code": 401, "message": "Unauthorized"}})
            # no auth needed
            n = int(self.headers.get("Content-Length") or 0)
            if DB["max_upload"] and p in ("/api/saves", "/api/states") and method == "POST" and n > DB["max_upload"]:
                # RomM's upload size middleware turns it away by Content-Length. The
                # body is read first only so the client hears the answer.
                self.rfile.read(n)
                DB["refused_uploads"] += 1
                return self.reply(413, {"detail": f"Request body exceeds the maximum allowed size of {DB['max_upload']} bytes"})
            if p.startswith("/assets/busy/"):  # RomM too busy to answer
                return self.reply(503, {"detail": "busy"})
            if p.startswith("/assets/"):
                DB["asset_hits"] += 1
                return self.reply(200, raw=b"\x89PNG-test-" + p.encode(), ctype="image/png")
            if p == "/_admin/cover_ts" and method == "POST":
                DB["cover_ts"][int(self.json_body()["rom_id"])] = "2026-02-02 00:00:00"
                return self.reply(200, {"ok": True})
            if p == "/api/heartbeat":
                return self.reply(200, {"SYSTEM": {"VERSION": "5.3.1"}})
            if p == "/api/auth/device/init" and method == "POST":
                b = self.json_body()
                code = "dc-" + str(next_id())
                DB["pending"][code] = {"polls": 0, "user_code": "ABCD2345", "client": b.get("client")}
                return self.reply(201, {"device_code": code, "user_code": "ABCD2345", "verification_path": "/pair/device",
                                        "verification_path_complete": "/pair/device?user_code=ABCD2345",
                                        "expires_in": 600, "interval": 1})
            if p == "/api/auth/device/token" and method == "POST":
                b = self.json_body()
                pend = DB["pending"].get(b.get("device_code"))
                if not pend:
                    return self.reply(400, {"detail": "expired_token"})
                pend["polls"] += 1
                if pend["polls"] < 2 or DB.get("hold_pairing"):
                    return self.reply(400, {"detail": "authorization_pending"})
                DB["signed_out"] = False
                return self.reply(200, {"access_token": TOKEN, "device_id": DEVICE_ID, "scopes": [], "expires_at": None})
            if parts[0] == "_github":
                d = os.environ.get("MOCK_RELEASE_DIR", "")
                name = "release.json" if p == "/_github/release" else parts[-1] if parts[1:2] == ["assets"] else ""
                f = os.path.join(d, os.path.basename(name)) if d and name else ""
                if not f or not os.path.isfile(f):
                    return self.reply(404, {"message": "Not Found"})
                return self.reply(200, raw=open(f, "rb").read(), ctype="application/octet-stream")
            if p == "/_admin/identity" and method == "POST":  # who the token is, and whether its device is known (and whose: 0 leaves that out)
                b = self.json_body()
                DB["username"] = b.get("username", "tester")
                DB["user_id"] = b.get("user_id", 1)
                DB["device_user_id"] = b.get("device_user_id", 1)
                DB["device_gone"] = bool(b.get("device_gone"))
                return self.reply(200, {})
            if p == "/_admin/slow" and method == "POST":  # answers to paths starting with "path" wait "seconds" first
                SLOW.update(self.json_body())
                return self.reply(200, {})
            if p == "/_admin/save" and method == "POST":
                b = self.json_body()
                import base64
                raw = base64.b64decode(b["content_b64"]) if "content_b64" in b else b["content"].encode()
                s = new_save(b["rom_id"], b.get("slot"), b.get("emulator", "other-emu"), b.get("file_name", "x.srm"), raw)
                return self.reply(200, save_public(s))
            if p == "/_admin/rom" and method == "POST":  # e.g. a game RomM keeps as a folder holding one file
                b = self.json_body()
                for f in b.get("files", []):
                    import base64
                    f["content"] = base64.b64decode(f["content_b64"]) if "content_b64" in f else f["content"].encode()
                    f.pop("content_b64", None)
                DB["roms"][b["id"]] = b
                return self.reply(200, rom_public(b))
            if p == "/_admin/virtual" and method == "POST":  # one RomM makes from metadata
                b = self.json_body()
                DB["virtual_collections"].append(b | {"description": "", "is_virtual": True})
                return self.reply(200, {})
            if p == "/_admin/renumber" and method == "POST":  # a rescan gives a game a new id
                b = self.json_body()
                rom = DB["roms"].pop(b["from"])
                rom["id"] = b["to"]
                DB["roms"][b["to"]] = rom
                return self.reply(200, rom_public(rom))
            if p == "/_admin/delete_rom" and method == "POST":  # deleted in RomM: its saves go with it
                ids = self.json_body()["ids"]
                for i in ids:
                    DB["roms"].pop(i, None)
                DB["saves"] = {k: s for k, s in DB["saves"].items() if s["rom_id"] not in ids}
                return self.reply(200, {"ok": True})
            if p == "/_admin/fault" and method == "POST":
                # What goes wrong, the next "n" times: "list_error" (a 500 for a list of every game's
                # id), "list_short" (that list cut short of its total), "hidden" (the games "ids" left
                # out of it, as games the user hid are), "get_error" (a 500 for one of "ids"),
                # "upload_413" (a proxy turning a save upload away before RomM sees it), "platforms_error"
                # (a 500 for the platform list, which every sync starts with). "n": 0 clears one.
                b = self.json_body()
                DB.setdefault("faults", {})[b["mode"]] = {"n": int(b.get("n", 1)), "ids": b.get("ids")}
                return self.reply(200, {"ok": True})
            if p == "/_admin/platform" and method == "POST":
                b = self.json_body()
                DB["platforms"].append({"id": b["id"], "slug": b["slug"], "fs_slug": b["slug"], "name": b["name"],
                                        "display_name": b["name"], "rom_count": 1, "firmware_count": 0, "url_logo": ""})
                return self.reply(200, {})
            if p == "/_admin/state" and method == "POST":
                b = self.json_body()
                sid = next_id()
                DB["states"][sid] = {"id": sid, "rom_id": b["rom_id"], "file_name": b["file_name"], "emulator": b.get("emulator"),
                                     "file_size_bytes": len(b["content"]), "updated_at": NOW(), "content": b["content"].encode()}
                return self.reply(200, save_public(DB["states"][sid]))
            if p == "/_admin/card_version" and method == "POST":  # another console uploads a card
                b = self.json_body()
                import io, zipfile
                buf = io.BytesIO()
                # "path": a card image on disk; "written": when that console last wrote it (epoch).
                import time as _t
                data = open(b["path"], "rb").read() if "path" in b else b["content"].encode()
                info = zipfile.ZipInfo(b["file_name"], _t.localtime(b.get("written", _t.time()))[:6])
                with zipfile.ZipFile(buf, "w") as z:
                    z.writestr(info, data)
                card = [c for c in DB["cards"].values() if c["emulator"] == b["emulator"] and c["name"] == b["name"]]
                if not card:
                    cid = next_id()
                    DB["cards"][cid] = {"id": cid, "name": b["name"], "emulator": b["emulator"], "slot": 1, "versions": []}
                    card = [DB["cards"][cid]]
                card[0]["versions"].append({"id": next_id(), "memory_card_id": card[0]["id"], "file_name": "x.zip",
                                            "file_size_bytes": len(buf.getvalue()), "created_at": NOW().isoformat(),
                                            "missing_from_fs": False, "content": buf.getvalue()})
                return self.reply(200, {"ok": True})
            if p == "/_admin/max_upload" and method == "POST":
                DB["max_upload"] = int(self.json_body()["bytes"])
                return self.reply(200, {"ok": True})
            if p == "/_admin/cut" and method == "POST":
                b = self.json_body()
                DB["cut_next"], DB["cut_after"] = int(b["bytes"]), int(b.get("after", 0))
                return self.reply(200, {"ok": True})
            if p == "/_admin/busy" and method == "POST":
                # The next n requests for a piece of a file (Range with an end) get a 429.
                DB["busy"] = int(self.json_body()["n"])
                return self.reply(200, {"ok": True})
            if p == "/_admin/fail_collection" and method == "POST":
                # Its games' list fails with a 500 until set back to "".
                DB["fail_collection"], DB["collection_fails"] = self.json_body().get("id", ""), 0
                return self.reply(200, {"ok": True})
            if p == "/_admin/favorites" and method == "POST":  # none made yet, or a pairing from before they could be changed
                b = self.json_body()
                if b.get("none"):
                    DB["collections"] = [c for c in DB["collections"] if c["id"] != 7]
                DB["collections_read_only"] = bool(b.get("read_only"))
                return self.reply(200, {})
            if p == "/_admin/collections_scope" and method == "POST":
                # A token from a pairing that didn't ask for collections.read.
                DB["no_collections"] = not self.json_body().get("granted", True)
                return self.reply(200, {"ok": True})
            if p == "/_admin/slow_platforms" and method == "POST":
                # The platform list takes this long from now on: a scan that lasts.
                DB["slow_platforms"] = float(self.json_body().get("seconds", 0))
                return self.reply(200, {"ok": True})
            if p == "/_admin/offline" and method == "POST":
                # RomM stopped for a while: connections are refused, then it's back as it was.
                OFFLINE["for"] = float(self.json_body().get("seconds", 5))
                threading.Thread(target=SERVER["srv"].shutdown, daemon=True).start()
                return self.reply(200, {"ok": True})
            if p == "/_admin/firmware" and method == "POST":
                # A BIOS file; "embed" makes its platform carry its firmware list, as RomM 5 does.
                b = self.json_body()
                import base64
                raw = base64.b64decode(b["content_b64"]) if "content_b64" in b else b["content"].encode()
                raw += b"\0" * max(0, b.get("pad", 0) - len(raw))  # a real BIOS's size, zeros after the content
                DB["firmware"].append({"id": next_id(), "platform_id": b["platform_id"], "file_name": b["file_name"],
                                       "content": raw, "is_verified": b.get("is_verified", False),
                                       "missing": b.get("missing", False), "fail": b.get("fail", False)})
                if b.get("embed"):
                    next(x for x in DB["platforms"] if x["id"] == b["platform_id"])["embed_firmware"] = True
                return self.reply(200, {})
            if p == "/_admin/firmware_drop" and method == "POST":
                # A platform's BIOS files gone, as when a newer set replaces them.
                pid = self.json_body()["platform_id"]
                DB["firmware"] = [f for f in DB["firmware"] if f["platform_id"] != pid]
                return self.reply(200, {})
            if p == "/_admin/save_content":
                sv = DB["saves"][int(qs("id"))]
                return self.reply(200, raw=sv["content"], ctype="application/octet-stream")
            if p == "/_admin/dump":
                return self.reply(200, {"firmware_hits": DB.get("firmware_hits", 0),"saves": [save_public(s) | {"content": s["content"].decode("latin1")} for s in DB["saves"].values()],
                                        "states": [save_public(s) for s in DB["states"].values()],
                                        "sessions": DB["sessions"],
                                        "asset_hits": DB["asset_hits"], "device_name": DB["device_name"], "pairings": len(DB["pending"]),
                                        "refused_uploads": DB["refused_uploads"],
                                        "collection_fails": DB["collection_fails"],
                                        "cards": [{"name": c["name"], "emulator": c["emulator"], "versions": len(c["versions"]),
                                                   "latest": card_latest(c), "latest_md5": card_latest_md5(c)}
                                                  for c in DB["cards"].values()]})
            if not self.authed():
                return
            dev = qs("device_id")
            # everything below needs the token
            if parts[:2] == ["api", "devices"] and len(parts) == 3 and method == "PUT":
                if parts[2] != DEVICE_ID:
                    return self.reply(404, {"detail": "Device not found"})
                DB["device_name"] = self.json_body().get("name")
                return self.reply(200, {"id": DEVICE_ID, "name": DB["device_name"]})
            if parts[:2] == ["api", "devices"] and len(parts) == 3 and method == "GET":
                if parts[2] != DEVICE_ID or DB.get("device_gone"):
                    return self.reply(404, {"detail": "Device not found"})
                return self.reply(200, {"id": DEVICE_ID, "name": DB.get("device_name")} |
                                  ({"user_id": DB.get("device_user_id", 1)} if DB.get("device_user_id", 1) else {}))
            if p == "/api/users/me":
                return self.reply(200, {"id": DB.get("user_id", 1), "username": DB.get("username", "tester")})
            if p == "/api/platforms":
                time.sleep(DB.get("slow_platforms", 0))
                if fault("platforms_error"):  # RomM having a moment (a 500 right after a console changed users, Dec 25)
                    return self.reply(500, {"detail": "Internal Server Error"})
                return self.reply(200, [platform_public(x) for x in DB["platforms"]])
            if p == "/api/play-sessions" and method == "GET":
                rid = int(qs("rom_id", 0) or 0)
                return self.reply(200, [x for x in DB["play_sessions"] if not rid or x["rom_id"] == rid])
            if len(parts) == 3 and parts[:2] == ["api", "platforms"]:
                return self.reply(200, platform_public(next(x for x in DB["platforms"] if x["id"] == int(parts[2]))))
            if p.startswith("/api/collections") and DB.get("no_collections"):
                return self.reply(403, {"detail": "Forbidden"})
            if p == "/api/collections" and method == "POST":  # a form, as RomM takes it
                f = {k: v[0] for k, v in parse_qs(self.body().decode()).items()}
                if any(c["name"] == f.get("name") for c in DB["collections"]):
                    return self.reply(500, {"detail": "Collection already exists"})
                c = {"id": max([0] + [c["id"] for c in DB["collections"]]) + 1, "name": f.get("name", ""), "description": "", "rom_ids": [],
                     "user_id": 1, "owner_username": "tester", "is_public": False, "is_favorite": qs("is_favorite") == "true"}
                DB["collections"].append(c)
                return self.reply(200, c | {"rom_count": 0})
            if p.startswith("/api/collections/") and p.endswith("/roms") and method in ("POST", "DELETE"):
                if DB.get("collections_read_only"):
                    return self.reply(403, {"detail": "Forbidden"})
                c = next(c for c in DB["collections"] if c["id"] == int(parts[2]))
                ids = self.json_body()["rom_ids"]
                c["rom_ids"] = [i for i in c["rom_ids"] if i not in ids] + (ids if method == "POST" else [])
                return self.reply(200, c)
            if p == "/api/collections":
                return self.reply(200, [c | {"rom_count": len(c["rom_ids"])} for c in DB["collections"]])
            if p == "/api/collections/smart":
                return self.reply(200, [c | {"rom_count": len(c["rom_ids"])} for c in DB["smart_collections"]])
            if p == "/api/collections/virtual":
                return self.reply(200, [c | {"rom_count": len(c["rom_ids"])} for c in DB["virtual_collections"]
                                        if qs("type") in ("all", c["type"])])
            if p == "/api/roms":
                ids = [int(x) for x in q.get("platform_ids", [])]
                term = (qs("search_term") or "").lower()
                coll, smart, virtual = qs("collection_id"), qs("smart_collection_id"), qs("virtual_collection_id")
                if DB["fail_collection"] and DB["fail_collection"] in (coll, smart, virtual):
                    DB["collection_fails"] += 1
                    return self.reply(500, {"detail": "Internal Server Error"})
                in_coll = next((c["rom_ids"] for c in DB["collections"] if str(c["id"]) == coll), []) if coll else None
                if smart:
                    in_coll = next((c["rom_ids"] for c in DB["smart_collections"] if str(c["id"]) == smart), [])
                if virtual:
                    in_coll = next((c["rom_ids"] for c in DB["virtual_collections"] if c["id"] == virtual), [])
                # group_by_meta_id: a game's versions as one, fronted by one of
                # them; the others ("grouped_away") drop out, as on RomM.
                grouped = qs("group_by_meta_id") == "true"
                items = sorted((rom_public(r) for r in DB["roms"].values()
                                if (not ids or r["platform_id"] in ids) and (in_coll is None or r["id"] in in_coll)
                                and term in r["name"].lower() + r["fs_name"].lower()
                                and not (grouped and r.get("grouped_away"))),
                               key=lambda r: r["name"].lower())
                char_index = {}
                for i, r in enumerate(items):
                    c = r["name"][:1].lower()
                    char_index.setdefault(c if c.isalpha() else "0", i)
                off, lim = int(qs("offset", 0)), int(qs("limit", 50))
                page = {"items": items[off:off + lim], "total": len(items), "limit": lim, "offset": off,
                        "char_index": char_index}
                # RomM sends every matching game's id unless asked not to.
                if qs("with_rom_id_index") != "false":
                    if fault("list_error"):
                        return self.reply(500, {"detail": "Internal Server Error"})
                    page["rom_id_index"] = [r["id"] for r in items]
                    if fault("list_short"):
                        page["rom_id_index"] = page["rom_id_index"][:-1]
                    hide = fault("hidden", page["rom_id_index"])
                    for i in hide["ids"] if hide else []:
                        if i in page["rom_id_index"]:
                            page["rom_id_index"].remove(i)
                            page["total"] -= 1
                return self.reply(200, page)
            if len(parts) == 3 and parts[:2] == ["api", "roms"]:
                if fault("get_error", [int(parts[2])]):
                    return self.reply(500, {"detail": "Internal Server Error"})
                if int(parts[2]) not in DB["roms"]:  # as RomM says it
                    return self.reply(404, {"detail": "Rom with id '%s' not found" % parts[2]})
                return self.reply(200, rom_public(DB["roms"][int(parts[2])]))
            if len(parts) == 5 and parts[:2] == ["api", "roms"] and parts[3] == "content":
                r = DB["roms"][int(parts[2])]
                if r.get("files"):
                    if len(r["files"]) == 1:
                        return self.send_rom(r["files"][0]["content"], "application/octet-stream")
                    import io, zipfile
                    buf = io.BytesIO()
                    with zipfile.ZipFile(buf, "w") as zf:
                        for f in r["files"]:
                            zf.writestr(f["file_name"], f["content"])
                        zf.writestr(r["fs_name"] + ".m3u",
                                    "\n".join(f["file_name"] for f in r["files"]).encode())
                    return self.reply(200, raw=buf.getvalue(), ctype="application/zip")
                return self.send_rom(("ROM:" + r["fs_name"]).encode(), "application/octet-stream")
            if len(parts) == 6 and parts[:2] == ["api", "roms"] and parts[3:5] == ["files", "content"]:
                # One file of a folder rom, by its file id.
                for r in DB["roms"].values():
                    for f in r.get("files") or []:
                        if f["id"] == int(parts[2]):
                            if f.get("gone"):  # listed, but no longer on RomM's disk: nginx's own 404
                                return self.reply(404, raw=b"<html>404 Not Found</html>", ctype="text/html")
                            return self.reply(200, raw=f["content"], ctype="application/octet-stream")
                return self.reply(404, {"detail": "file not found"})
            if p == "/api/firmware":
                pid = int(qs("platform_id", 0))
                return self.reply(200, [firmware_public(f) for f in DB["firmware"] if f["platform_id"] == pid])
            if len(parts) == 5 and parts[:2] == ["api", "firmware"]:
                f = next(f for f in DB["firmware"] if f["id"] == int(parts[2]))
                DB["firmware_hits"] = DB.get("firmware_hits", 0) + 1
                if f.get("missing"):
                    return self.reply(404, {"detail": "file not found"})
                if f.get("fail"):  # listed as fine, but its download breaks off
                    return self.reply(500, {"detail": "storage error"})
                return self.reply(200, raw=f["content"], ctype="application/octet-stream")
            if p == "/api/memory-cards" and method == "GET":
                emu = qs("emulator")
                return self.reply(200, [{k: v for k, v in c.items() if k != "versions"} for c in DB["cards"].values()
                                        if not emu or c["emulator"] == emu])
            if p == "/api/memory-cards" and method == "POST":
                b = self.json_body()
                cid = next_id()
                DB["cards"][cid] = {"id": cid, "name": b["name"], "emulator": b["emulator"], "slot": 1, "versions": []}
                return self.reply(201, {k: v for k, v in DB["cards"][cid].items() if k != "versions"})
            if len(parts) == 4 and parts[:2] == ["api", "memory-cards"] and parts[3] == "versions" and method == "POST":
                card = DB["cards"].get(int(parts[2]))
                if not card:
                    return self.reply(404, {"detail": "not found"})
                name, content = self.multipart_file("cardFile")
                import io, zipfile
                if not zipfile.is_zipfile(io.BytesIO(content)):
                    return self.reply(400, {"detail": "Memory card archive rejected, not a readable zip archive"})
                ver = {"id": next_id(), "memory_card_id": card["id"], "file_name": name, "file_size_bytes": len(content),
                       "created_at": NOW().isoformat(), "missing_from_fs": False, "content": content}
                card["versions"].append(ver)
                return self.reply(200, {k: v for k, v in ver.items() if k != "content"})
            if len(parts) == 4 and parts[:2] == ["api", "memory-cards"] and parts[3] == "versions" and method == "GET":
                card = DB["cards"].get(int(parts[2]))
                if not card:
                    return self.reply(404, {"detail": "not found"})
                return self.reply(200, [{k: v for k, v in x.items() if k != "content"} for x in reversed(card["versions"])])
            if len(parts) == 5 and parts[:3] == ["api", "memory-cards", "versions"] and parts[4] == "content":
                for c in DB["cards"].values():
                    for x in c["versions"]:
                        if x["id"] == int(parts[3]):
                            return self.reply(200, raw=x["content"], ctype="application/zip")
                return self.reply(404, {"detail": "not found"})
            if len(parts) == 4 and parts[:2] == ["api", "memory-cards"] and parts[3] == "content":
                card = DB["cards"].get(int(parts[2]))
                if not card or not card["versions"]:
                    return self.reply(404, {"detail": "Memory card has no stored data yet"})
                return self.reply(200, raw=card["versions"][-1]["content"], ctype="application/zip")
            if p == "/api/sync/negotiate":
                return self.negotiate(self.json_body())
            if len(parts) == 5 and parts[:3] == ["api", "sync", "sessions"] and parts[4] == "complete":
                DB["sessions"][parts[3]]["complete"] = self.json_body()
                return self.reply(200, {"session": DB["sessions"][parts[3]]})
            if p == "/api/saves" and method == "POST":
                name, content = self.multipart_file("saveFile")
                if fault("upload_413"):  # a proxy's limit: RomM never sees the request
                    return self.reply(413, raw=b"<html>413 Request Entity Too Large</html>", ctype="text/html")
                rom_id, slot = int(qs("rom_id")), qs("slot")
                if dev and slot and qs("overwrite", "false") != "true":
                    cur = self.latest(rom_id, slot)
                    synced = DB["device_syncs"].get((dev, cur["id"])) if cur else None
                    if cur and (not synced or cur["updated_at"] > synced):
                        return self.reply(409, {"detail": "Slot has a newer save since your last sync"})
                s = new_save(rom_id, slot, qs("emulator"), name, content, dev)
                if slot and qs("autocleanup") == "true":
                    keep = int(qs("autocleanup_limit", 10))
                    rows = sorted((x for x in DB["saves"].values() if x["rom_id"] == rom_id and x["slot"] == slot),
                                  key=lambda x: x["updated_at"], reverse=True)
                    for old in rows[keep:]:
                        del DB["saves"][old["id"]]
                return self.reply(201, save_public(s))
            if p == "/api/saves" and method == "GET":
                rid = qs("rom_id")
                return self.reply(200, [save_public(x) for x in DB["saves"].values() if not rid or x["rom_id"] == int(rid)])
            if len(parts) == 3 and parts[:2] == ["api", "saves"] and method == "GET":
                return self.reply(200, save_public(DB["saves"][int(parts[2])]))
            if p == "/api/states" and method == "GET":
                rid = qs("rom_id")
                return self.reply(200, [save_public(x) for x in DB["states"].values() if not rid or x["rom_id"] == int(rid)])
            if len(parts) == 3 and parts[:2] == ["api", "states"] and method == "GET":
                return self.reply(200, save_public(DB["states"][int(parts[2])]))
            if len(parts) == 4 and parts[:2] == ["api", "states"] and parts[3] == "content":
                return self.reply(200, raw=DB["states"][int(parts[2])]["content"], ctype="application/octet-stream")
            if len(parts) == 4 and parts[:2] == ["api", "saves"] and parts[3] == "content":
                s = DB["saves"][int(parts[2])]
                if dev:
                    DB["device_syncs"][(dev, s["id"])] = NOW()
                return self.reply(200, raw=s["content"], ctype="application/octet-stream")
            if len(parts) == 4 and parts[:2] == ["api", "saves"] and parts[3] == "downloaded":
                # The confirmation optimistic=false waits for: the device has that save now.
                b = self.json_body()
                if b.get("device_id") and int(parts[2]) in DB["saves"]:
                    DB["device_syncs"][(b["device_id"], int(parts[2]))] = NOW()
                return self.reply(200, {"ok": True})
            if p == "/api/states" and method == "POST":
                name, content = self.multipart_file("stateFile")
                same = [x for x in DB["states"].values() if x["rom_id"] == int(qs("rom_id")) and x["file_name"] == name]
                if same:
                    same[0].update(content=content, file_size_bytes=len(content), updated_at=NOW())
                    return self.reply(201, save_public(same[0]))
                sid = next_id()
                DB["states"][sid] = {"id": sid, "rom_id": int(qs("rom_id")), "file_name": name,
                                     "emulator": qs("emulator"), "file_size_bytes": len(content), "updated_at": NOW(), "content": content}
                return self.reply(201, save_public(DB["states"][sid]))
            if len(parts) == 3 and parts[:2] == ["api", "states"] and method == "PUT":
                sid = int(parts[2])
                if sid not in DB["states"]:
                    return self.reply(404, {"detail": "not found"})
                name, content = self.multipart_file("stateFile")
                DB["states"][sid].update(content=content, file_size_bytes=len(content), updated_at=NOW())
                return self.reply(200, save_public(DB["states"][sid]))
        self.reply(404, {"detail": "Not found: " + p})

    def latest(self, rom_id, slot):
        c = [s for s in DB["saves"].values() if s["rom_id"] == rom_id and s["slot"] == slot]
        return max(c, key=lambda s: s["updated_at"]) if c else None

    def negotiate(self, b):
        dev = b.get("device_id")
        sess = str(next_id())
        server_map = {}
        for s in DB["saves"].values():
            if s["slot"] is None:
                continue
            k = (s["rom_id"], s["slot"])
            if k not in server_map or s["updated_at"] > server_map[k]["updated_at"]:
                server_map[k] = s
        ops, matched = [], set()
        for cs in b["saves"]:
            ss = server_map.get((cs["rom_id"], cs.get("slot")))
            if ss is None:
                ops.append({"action": "upload", "rom_id": cs["rom_id"], "save_id": None, "file_name": cs["file_name"],
                            "slot": cs.get("slot"), "emulator": cs.get("emulator"), "reason": "not on server"})
                continue
            matched.add(ss["id"])
            action, reason = compare(cs.get("content_hash"), parse_ts(cs["updated_at"]), ss["content_hash"],
                                     ss["updated_at"], DB["device_syncs"].get((dev, ss["id"])))
            ops.append({"action": action, "rom_id": ss["rom_id"], "save_id": ss["id"], "file_name": ss["file_name"],
                        "slot": ss["slot"], "emulator": ss["emulator"], "reason": reason,
                        "server_updated_at": ss["updated_at"].isoformat(), "server_content_hash": ss["content_hash"]})
        for ss in server_map.values():
            if ss["id"] in matched:
                continue
            synced = DB["device_syncs"].get((dev, ss["id"]))
            if synced and ss["updated_at"] <= synced:
                continue
            ops.append({"action": "download", "rom_id": ss["rom_id"], "save_id": ss["id"], "file_name": ss["file_name"],
                        "slot": ss["slot"], "emulator": ss["emulator"], "reason": "server only",
                        "server_updated_at": ss["updated_at"].isoformat(), "server_content_hash": ss["content_hash"]})
        DB["sessions"][sess] = {"ops": [o["action"] for o in ops]}
        self.reply(200, {"session_id": int(sess), "operations": ops,
                         **{f"total_{a}": sum(o["action"] == a for o in ops) for a in ("upload", "download", "conflict", "no_op")}})

    def do_GET(self):
        self.route("GET")

    def do_POST(self):
        self.route("POST")

    def do_PUT(self):
        self.route("PUT")

    def do_DELETE(self):
        self.route("DELETE")


SERVER = {}
OFFLINE = {"for": 0}
SLOW = {"path": "", "seconds": 0}

if __name__ == "__main__":
    import time
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8899
    while True:
        srv = ThreadingHTTPServer((os.environ.get("MOCK_HOST", "127.0.0.1"), port), H)
        if len(sys.argv) > 2:
            import ssl
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(sys.argv[2])
            # mTLS: only clients with a certificate from this CA get in.
            if os.environ.get("MOCK_CLIENT_CA"):
                ctx.verify_mode = ssl.CERT_REQUIRED
                ctx.load_verify_locations(os.environ["MOCK_CLIENT_CA"])
            srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
        SERVER["srv"] = srv
        srv.serve_forever()
        srv.server_close()
        time.sleep(OFFLINE["for"])
