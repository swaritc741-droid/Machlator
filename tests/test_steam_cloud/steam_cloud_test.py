"""The sessions of run_steam_cloud_test.py, on Linux or in WSL: python3 steam_cloud_test.py <repository> (g++ or clang++)."""
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(sys.argv[1])
HERE = ROOT / "tests" / "test_steam_cloud"
W = pathlib.Path(tempfile.mkdtemp(prefix="mlr_steam_cloud_"))
ID = 76561197960265729  # account 1
RULES = r'''"ufs" { "quota" "1000000"
 "savefiles" {
  "0" { "root" "WinAppDataLocalLow" "path" "Team\\Game" "pattern" "*" "recursive" "1" }
  "1" { "root" "MacAppSupport" "path" "Own/{Steam3AccountID}" "pattern" "*.sav" "platforms" { "1" "MacOS" } } }
 "rootoverrides" { "0" { "root" "WinAppDataLocalLow" "os" "MacOS" "oscompare" "=" "useinstead" "MacAppSupport" } } }
'''
failed = passed = 0


def check(what, ok, out=""):
    global failed, passed
    if ok:
        passed += 1
    else:
        failed += 1
        print("FAIL ", what)
        if out:
            print("      " + out.replace("\n", "\n      "))


class Phone:
    """A phone and the game's cloud."""

    def __init__(self, name):
        self.dir = W / name
        self.data, self.home, self.cloud = self.dir / "data", self.dir / "home", self.dir / "cloud"
        for d in (self.data, self.home, self.cloud / "auto"):
            d.mkdir(parents=True)
        (self.data / "steam_cloud_rules.vdf").write_text(RULES)
        self.saves = self.home / "Library/Application Support/Team/Game"
        self.own = self.home / "Library/Application Support/Own/1"
        self.up = self.cloud / "auto/%WinAppDataLocalLow%Team/Game"
        self.out = ""
        self.clock = int(time.time()) - 100000

    def put(self, folder, name, text, age=None):
        """A file written now in the test's clock, which goes on a minute with each, or `age` minutes earlier."""
        p = folder / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(text)
        self.clock += 60
        t = self.clock - (age or 0) * 60
        os.utime(p, (t, t))

    def run(self, before="ok", after="ok", game=None, choice=-1, **env):
        """A session: `game` is done by a shell between the two halves ({name: text} written into the saves' folder)."""
        script = "true"
        if isinstance(game, dict):
            parts = []
            for name, text in game.items():
                p = self.saves / name
                self.clock += 60
                parts.append(f"mkdir -p '{p.parent}' && printf %s '{text}' > '{p}' && touch -d @{self.clock} '{p}'")
            script = " && ".join(parts)
        elif game:
            script = game
        e = dict(os.environ, SteamAppId="1", MACHLATOR_CLOUD_SAVES="sync", FAKE_CLOUD_DIR=str(self.cloud),
                 FAKE_STEAMCLIENT=str(W / "steamclient.so"), FAKE_RULES=str(ROOT / "linux/tests/cloud_rules.txt"),
                 CLOUD_AT_ONCE="1")  # most sessions here are about the order of things
        e.update({k: v for k, v in env.items() if v is not None})
        (self.cloud / "calls").unlink(missing_ok=True)
        r = subprocess.run([str(W / "driver"), str(self.data), str(self.home), before, after, script, str(choice)],
                           env=e, capture_output=True, text=True, timeout=100)
        self.out, self.rc = r.stdout + r.stderr, r.returncode
        self.start, _, self.end = self.out.partition("GAME\n")
        return self

    def calls(self):
        p = self.cloud / "calls"
        return p.read_text() if p.exists() else ""

    def tree(self, d):
        return {str(p.relative_to(d)): p.read_text() for p in sorted(d.rglob("*")) if p.is_file()} if d.is_dir() else {}

    def backups(self):
        return self.tree(self.data / "steam-cloud-backup")


def build():
    cxx = shutil.which("g++") or "clang++"
    jobs = [
        [cxx, "-std=c++20", "-O1", "-shared", "-fPIC", "-o", W / "steamclient.so", ROOT / "linux/tests/fake_steamclient.cpp"],
        [cxx, "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-fsanitize=address,undefined", "-DMLR_STEAM_CLOUD_TEST",
         f"-I{ROOT / 'runtime'}", "-o", W / "driver", HERE / "steam_cloud_driver.cpp",
         ROOT / "runtime/frameworks/steam_cloud.cpp", "-ldl", "-lpthread"]]
    ps = [subprocess.Popen([str(a) for a in j]) for j in jobs]
    return all(p.wait() == 0 for p in ps)


def ordinary():
    p = Phone("ordinary").run(game={"a.sav": "one", "sub/b.sav": "two"})
    check("a new game's saves go up as it ends", p.tree(p.up) == {"a.sav": "one", "sub/b.sav": "two"}, p.out)
    check("... for every system", "a.sav platforms 4294967295 " in p.calls(), p.calls())
    check("... in a batch per folder, closed as done", p.calls().count("begin") == 2 and p.calls().count("complete 1") == 2, p.calls())
    check("... told to the screen file by file", "UPLOAD 1\t0\t0" in p.end and "UPLOAD 1\t2\t2" in p.end, p.end)
    check("... no batch is left on record", not (p.data / "steam_cloud.batch").exists())
    p.run()
    check("a session without changes sends nothing", p.calls() == "", p.calls())
    check("... and does not ask Steam after the game", "listed" not in p.end and "UPLOAD" not in p.end and "changed none" in p.end, p.end)
    check("... nor the player", "ASKED" not in p.out, p.out)
    p.run(game={"a.sav": "one more"})
    check("a changed save replaces the cloud's", p.tree(p.up).get("a.sav") == "one more", p.out)
    check("... only that one is sent", p.calls().count("commit") == 1, p.calls())
    check("... the cloud's older copy is on the phone first",
          [k.split("/")[0] for k in p.backups()] == ["cloud"] and list(p.backups().values()) == ["one"], str(p.backups()))
    p.run(game=f"rm '{p.saves}/sub/b.sav'")
    check("a save deleted by the game stays in the cloud", p.tree(p.up).get("sub/b.sav") == "two", p.out)
    p = Phone("own").run(game=f"mkdir -p '{W}/own/home/Library/Application Support/Own/1' && "
                              f"echo x > '{W}/own/home/Library/Application Support/Own/1/m.sav'")
    check("a rule for the Mac alone: its files are marked so", "%MacAppSupport%Own/1/m.sav platforms 2 " in p.calls(), p.calls())


def between_devices():
    p = Phone("pc").run(game={"a.sav": "phone 1"})
    p.put(p.up, "a.sav", "pc 2")
    p.run()
    check("a newer save from a PC comes down without a question",
          p.tree(p.saves) == {"a.sav": "pc 2"} and "ASKED" not in p.out, p.out)
    check("... the phone's older copy is kept", "phone 1" in p.backups().values(), str(p.backups()))
    check("... and nothing goes up", p.calls() == "", p.calls())

    p = Phone("lost").run(game={"a.sav": "phone 1"})
    p.run(game={"a.sav": "phone 2"})
    p.put(p.up, "a.sav", "phone 1", age=30)
    p.run(choice=-1)
    check("an upload that did not stay in the cloud: the player is asked", "ASKED 1\t0" in p.start, p.start)
    check("... without an answer neither side changes",
          p.tree(p.saves) == {"a.sav": "phone 2"} and p.tree(p.up) == {"a.sav": "phone 1"}, p.out)
    p.run(choice=1)
    check("... asked again, the phone's chosen: it goes up", "ASKED" in p.start and p.tree(p.up) == {"a.sav": "phone 2"}, p.out)
    p.run()
    check("... and the matter is closed", "ASKED" not in p.out and p.calls() == "", p.out)

    p = Phone("both")
    p.put(p.saves, "a.sav", "phone own")
    p.put(p.up, "a.sav", "cloud own")
    p.run(choice=-1, game={"a.sav": "phone own 2"})
    check("saves on both sides at the first start: asked", "ASKED 1\t1" in p.start, p.start)
    check("... no answer: the cloud's stays, also after the game", p.tree(p.up) == {"a.sav": "cloud own"}, p.out)
    p.run(choice=1)
    check("... the phone's chosen: it goes up at once", p.tree(p.up) == {"a.sav": "phone own 2"}, p.out)
    kept = {k: v for k, v in p.backups().items() if k.split("/")[0].endswith("-cloud")}
    check("... the cloud's copy is put aside for good", list(kept.values()) == ["cloud own"], str(p.backups()))
    check("... once", list(p.backups().values()).count("cloud own") == 1, str(p.backups()))

    p = Phone("both_cloud")
    p.put(p.saves, "a.sav", "phone own")
    p.put(p.up, "a.sav", "cloud own")
    p.run(choice=0)
    check("the cloud's chosen: it comes down, the phone's is kept, nothing goes up",
          p.tree(p.saves) == {"a.sav": "cloud own"} and "phone own" in p.backups().values() and p.calls() == "", p.out)

    for mode in ("get_fail", "corrupt"):
        p = Phone("aside_" + mode)
        p.put(p.saves, "a.sav", "phone own")
        p.put(p.up, "a.sav", "cloud own")
        p.run(before=mode, choice=1)
        check(f"the phone's chosen but the cloud's cannot be put aside ({mode}): the cloud is left as it is",
              p.tree(p.up) == {"a.sav": "cloud own"} and p.calls() == "", p.out)
        p.run(choice=1)
        check("... and the question comes again", "ASKED" in p.start and p.tree(p.up) == {"a.sav": "phone own"}, p.out)

    p = Phone("folder").run(game={"w/world.db": "db 1", "w/world.fwl": "fwl 1", "c/char": "char 1"})
    p.run(game=f"printf %s 'db pc' > '{p.up}/w/world.db' && touch -d @{p.clock + 9999} '{p.up}/w/world.db' && "
               f"for f in w/world.db w/world.fwl c/char; do printf %s 'phone 2' > '{p.saves}'/$f; touch -d @{p.clock + 5000} '{p.saves}'/$f; done")
    check("a file changed on both sides holds its folder back, not the others",
          p.tree(p.up) == {"w/world.db": "db pc", "w/world.fwl": "fwl 1", "c/char": "phone 2"}, p.out)


def names():
    p = Phone("case")
    p.put(p.cloud / "auto/%WinAppDataLocalLow%team/GAME", "Slot1.SAV", "one")
    p.run(game=f"f=$(find '{p.home}' -iname slot1.sav); printf %s 'one more' > \"$f\"")
    left = p.tree(p.cloud / "auto")
    check("a changed save goes up under the cloud's own spelling",
          left == {"%WinAppDataLocalLow%team/GAME/Slot1.SAV": "one more"}, str(left) + p.out)
    p = Phone("folder_case")
    p.put(p.home / "Library/Application Support/team/game", "a.sav", "one")
    p.run()
    check("the game's folder is found whatever its case", [v for v in p.tree(p.cloud / "auto").values()] == ["one"], p.out)
    p = Phone("twins").run(game={"a.sav": "x", "A.sav": "y", "b.sav": "z"})
    check("two files that differ in case only stay here", p.tree(p.up) == {"b.sav": "z"}, p.out)
    p = Phone("part").run(game={"a.sav": "x", "b.sav.mlrcloud-part": "half"})
    check("a half-written download does not go up", p.tree(p.up) == {"a.sav": "x"}, p.out)
    p = Phone("link").run(game=f"mkdir -p '{W}/link/home/Library/Application Support/Team/Game' && echo s > '{W}/link/secret' && "
                               f"ln -s '{W}/link/secret' '{W}/link/home/Library/Application Support/Team/Game/l.sav'")
    check("a link does not go up", p.tree(p.up) == {} and p.calls() == "", p.out)


def careful():
    p = Phone("short").run(game={"a.sav": "one"})
    p.put(p.up, "z.sav", "pc's")
    p.run(before="short_page", after="short_page", game={"a.sav": "two", "new.sav": "n"})
    check("an incomplete listing: nothing goes up", p.calls() == "" and p.tree(p.up).get("a.sav") == "one", p.out)
    p.run()
    check("... it goes up at the next start", p.tree(p.up).get("a.sav") == "two" and p.tree(p.up).get("new.sav") == "n", p.out)

    p = Phone("windows").run(game={"a.sav": "one"})
    p.run(before="windows_only", after="windows_only", game={"a.sav": "two"})
    check("a file the cloud keeps for Windows is not written over", p.tree(p.up).get("a.sav") == "one" and p.calls() == "", p.out)

    for mode in ("get_fail", "corrupt"):
        p = Phone("keep_" + mode).run(game={"a.sav": "one"})
        p.run(after=mode, game={"a.sav": "two", "new.sav": "n"})
        check(f"no copy of the cloud's file ({mode}): nothing goes up, new files neither",
              p.tree(p.up) == {"a.sav": "one"} and "begin" not in p.calls(), p.out)
        p.run()
        check("... it goes up at the next start", p.tree(p.up) == {"a.sav": "two", "new.sav": "n"}, p.out)

    p = Phone("quota").run(game={"a.sav": "x" * 100, "sub/b.sav": "yy"}, FAKE_FREE="50")
    check("a folder that does not fit is left, one that does goes up", p.tree(p.up) == {"sub/b.sav": "yy"}, p.out)
    p = Phone("quota2").run(game={"a/1": "x" * 40, "b/2": "y" * 40}, FAKE_FREE="50")
    check("the free space is counted down from folder to folder", len(p.tree(p.up)) == 1, p.out)

    p = Phone("generations")
    p.put(p.saves, "a.sav", "0")
    (p.data / "steam-cloud-backup/cloud/not ours").mkdir(parents=True)
    for i in range(14):
        (p.data / f"steam-cloud-backup/cloud/202501{i + 10}-101010").mkdir()
    p.run()
    p.run(game={"a.sav": "1"})
    kept = sorted(x.name for x in (p.data / "steam-cloud-backup/cloud").iterdir())
    check("the last ten syncs' copies are kept, other folders left alone",
          len(kept) == 11 and "not ours" in kept and "20250110-101010" not in kept, str(kept))


def broken():
    p = Phone("killed").run(after="kill_after_commit", game={"a.sav": "one", "b.sav": "two"})
    check("a process killed in an upload leaves its batch on record", p.rc == 9 and (p.data / "steam_cloud.batch").exists(), p.out)
    p.run()
    check("... the next start closes it and goes on", "cut short here was closed" in p.start and
          p.tree(p.up) == {"a.sav": "one", "b.sav": "two"} and not (p.cloud / "batch").exists(), p.out)

    p = Phone("unclosed").run(after="complete_lost", game={"a/1": "one", "b/2": "two"})
    check("a batch that cannot be closed: no other is begun over its record",
          p.calls().count("begin") == 1 and (p.data / "steam_cloud.batch").exists(), p.out)
    p.run()
    check("... both go up once it is", p.tree(p.up) == {"a/1": "one", "b/2": "two"}, p.out)

    p = Phone("busy").run(after="busy", game={"a/1": "one", "b/2": "two"})
    check("another device's upload is open: left at once", p.calls().count("begin") == 1 and p.tree(p.up) == {}, p.out)
    p = Phone("refused").run(after="refuse_first", game={"a.sav": "one", "b.sav": "two"})
    check("a file Steam refuses: the others still go, the batch is closed as failed",
          p.tree(p.up) == {"b.sav": "two"} and "complete 2" in p.calls(), p.out)
    p.run()
    check("... it goes up at the next start", p.tree(p.up) == {"a.sav": "one", "b.sav": "two"}, p.out)

    p = Phone("stopped").run(after="stop_in_wait", game={"a.sav": "one", "b.sav": "two"})
    check("the player does not wait: the file under way is dropped, the batch closed",
          p.tree(p.up) == {} and "complete 2" in p.calls() and "commit" not in p.calls() and "stopped by the player" in p.end, p.out)
    p.run()
    check("... all goes up at the next start", p.tree(p.up) == {"a.sav": "one", "b.sav": "two"}, p.out)
    p = Phone("stopped2").run(game={"a.sav": "one", "b.sav": "two"}, STOP_AT="2")
    check("... between two files: what is up is done", p.tree(p.up) == {"a.sav": "one"} and "complete 2" in p.calls(), p.out)

    p = Phone("offline").run(before="ok", after="offline", game={"a.sav": "one"})
    check("offline after the game: nothing hangs, nothing is lost", p.tree(p.up) == {} and "END 0" in p.end, p.out)
    p.run(before="enum_fail", after="ok", game={"b.sav": "two"})
    check("the start's listing failed: the end uploads by itself", p.tree(p.up) == {"a.sav": "one", "b.sav": "two"}, p.out)


def at_once():
    """Several transfers at once, as on a phone: through Steam's client alone, then through the phone's own HTTP stack."""
    files = {f"s/{i}.sav": f"file {i} " + "x" * (i * 50) for i in range(8)}
    newer = {k: v + " more" for k, v in files.items()}
    up = {k: v for k, v in files.items()}
    for name, env in (("steam", {}), ("phone", {"PHONE_HTTP": "ok", "FAKE_TLS": "1"}), ("fallback", {"PHONE_HTTP": "fail", "FAKE_TLS": "1"})):
        env = dict(env, CLOUD_AT_ONCE="4")
        p = Phone("at_once_" + name).run(game=files, FAKE_SLOW="200", PHONE_SLOW="100", **env)
        check(f"four at once ({name}): all is up, whole", p.tree(p.up) == up, p.out)
        check("... one call at a time in Steam's pipe", "two threads" not in p.calls(), p.calls())
        order = [x.split("\t")[1] for x in p.end.splitlines() if x.startswith("UPLOAD 1\t")]
        check("... told to the screen file by file, in order", order[:10] == ["0", "0"] + [str(i) for i in range(1, 9)], p.end)
        took = re.search(r"done in ([0-9.]+) s", p.end)
        # 18 answers of 200 ms: one after another 3.6 s, by fours about 1.2 s and what the files take.
        check("... while others wait for their answers", took is not None and float(took[1]) < 2.8, p.end)
        p.run(game=newer, **env)
        check("... the changed ones again, the cloud's copies kept first", p.tree(p.up) == newer and
              sorted(p.backups().values()) == sorted(files.values()), p.out)
        check("... still one call at a time", "two threads" not in p.calls(), p.calls())
        if name == "phone":
            most = re.search(r"REQUESTS AT ONCE (\d+)", p.out)
            check("... two to four requests of the phone's at once", most is not None and 2 <= int(most[1]) <= 4, p.out)
        if name == "fallback":
            check("... the phone's stack failed, Steam's client did it", "trying Steam's HTTP client" in p.end, p.end)

    p = Phone("at_once_hang").run(game=files, PHONE_HTTP="hang", FAKE_TLS="1", PHONE_SLOW="300", CLOUD_AT_ONCE="4")
    took = re.search(r"stopped by the player in ([0-9.]+) s", p.end)
    check("the phone's request does not come back: the player's stop ends the wait", took is not None and float(took[1]) < 5, p.end)
    check("... no more files are begun, the batch is closed", p.calls().count("file ") <= 4 and "complete 2" in p.calls() and
          p.tree(p.up) == {} and not (p.data / "steam_cloud.batch").exists(), p.calls())
    p.run()
    check("... all goes up at the next start", p.tree(p.up) == up, p.out)

    p = Phone("at_once_refused").run(after="refuse_first", game=files, CLOUD_AT_ONCE="4")
    check("one file refused: the seven others are up", len(p.tree(p.up)) == 7 and "complete 2" in p.calls(), p.out)
    p = Phone("at_once_no_copy").run(game=files)
    p.run(after="corrupt_second", game=newer, CLOUD_AT_ONCE="4", PHONE_HTTP="ok", FAKE_TLS="1")
    check("one of the cloud's copies cannot be kept first: nothing goes up", p.tree(p.up) == up and "begin" not in p.calls(), p.out)


def switches():
    p = Phone("download").run(game={"a.sav": "one"}, MACHLATOR_CLOUD_SAVES="download")
    check("'download' sends nothing", p.calls() == "" and "UPLOAD" not in p.out, p.out)
    p = Phone("no_upload").run(game={"a.sav": "one"}, MACHLATOR_CLOUD_UPLOAD="0")
    check("MACHLATOR_CLOUD_UPLOAD=0 sends nothing", p.calls() == "", p.out)
    p.put(p.up, "b.sav", "pc's")
    p.run(MACHLATOR_CLOUD_UPLOAD="0")
    check("... and still downloads", p.tree(p.saves).get("b.sav") == "pc's", p.out)
    p = Phone("off").run(game={"a.sav": "one"}, MACHLATOR_CLOUD_SAVES="off")
    check("'off' does nothing", p.calls() == "", p.out)
    p = Phone("account_off").run(before="cloud_off", after="cloud_off", game={"a.sav": "one"})
    check("Steam Cloud off for the account: nothing, and no wait after the game", p.calls() == "" and "UPLOAD" not in p.out, p.out)
    p = Phone("two").run(game={"a.sav": "one"}, SECOND_CALLER="1")
    check("two callers at the game's end: one upload", p.calls().count("begin") == 1 and "END 0" in p.end, p.out)
    p = Phone("other").run(game={"a.sav": "one"})
    p.put(p.up, "a.sav", "the other's")
    p.run(FAKE_ACCOUNT="2", choice=-1)
    check("another account's files are not written over unasked", p.tree(p.up).get("a.sav") == "the other's", p.out)


def old_state():
    p = Phone("old")
    p.put(p.saves, "a.sav", "phone 2")
    p.put(p.up, "a.sav", "one")
    sha = hashlib.sha1(b"one").hexdigest()
    (p.data / "steam_cloud.state").write_text(f"machlator-cloud 1\nowner {ID}\n{sha} %winappdatalocallow%team/game/a.sav\n")
    p.run()
    check("a state file of 0.4.80 - 0.5.73 is understood: the phone's change goes up, the cloud's copy is kept",
          p.tree(p.up) == {"a.sav": "phone 2"} and "ASKED" not in p.out and "one" in p.backups().values(), p.out)
    text = (p.data / "steam_cloud.state").read_text().splitlines()
    check("... and what those versions read of it stays right",
          [x for x in text if len(x) > 41 and x[40] == " "] ==
          [hashlib.sha1(b"phone 2").hexdigest() + " %winappdatalocallow%team/game/a.sav"], str(text))


class Remote(Phone):
    """A game without Auto-Cloud rules: its cloud holds what it wrote through ISteamRemoteStorage. `valve`: the Steam client's
    own copy of that."""

    def __init__(self, name, valve=True):
        super().__init__(name)
        (self.data / "steam_cloud_rules.vdf").write_text('"ufs" { "quota" "1000000" "maxnumfiles" "100" }')
        self.steam = self.dir / "steam"
        self.up, self.valve = self.cloud / "auto", self.steam / "Steam/userdata/1/1/remote"
        if valve:
            self.valve.mkdir(parents=True)

    def run(self, *a, **k):
        return super().run(*a, MACHLATOR_STEAM_HOME=str(self.steam), FAKE_REMOTE_DIR=str(self.valve), **k)


def remote_storage():
    p = Remote("rs")
    p.put(p.up, "s/a.sav", "pc 1")
    p.run(game={"s/a.sav": "new game", "Player.log": "log"})
    check("Remote Storage, a new phone: nothing goes up over the cloud's", p.tree(p.up) == {"s/a.sav": "pc 1"} and p.calls() == "", p.out)
    check("... and the Steam client gets them for the game to read", p.tree(p.valve) == {"s/a.sav": "pc 1"} and "HOST ANEW" not in p.out, p.out)
    p.run(choice=0)
    check("... the next start asks, the cloud's comes down", "ASKED 1\t1" in p.start and p.tree(p.saves).get("s/a.sav") == "pc 1", p.out)
    check("... Valve's copy had it already", p.tree(p.valve) == {"s/a.sav": "pc 1"} and "HOST ANEW" not in p.out, p.out)
    p.run()
    check("... after that nothing is asked or started anew", "ASKED" not in p.out and "HOST ANEW" not in p.out and p.calls() == "", p.out)

    p.clock += 60
    valve = f"mkdir -p '{p.valve}/s' && printf new > '{p.valve}/s/b.sav' && "
    files = " && ".join(f"mkdir -p \"$(dirname '{p.saves}/{n}')\" && printf %s '{t}' > '{p.saves}/{n}' && touch -d @{p.clock} '{p.saves}/{n}'" for n, t in
                        {"s/a.sav": "phone 2", "s/b.sav": "new", "s/a.sav.backup": "x", "Player.log": "log 2", "shots/1.png": "png",
                         "crash/r.dmp": "dmp"}.items())
    p.run(game=valve + files)
    check("only the game's own files go up: the cloud's, and the new ones in Valve's copy",
          p.tree(p.up) == {"s/a.sav": "phone 2", "s/b.sav": "new"}, str(p.tree(p.up)) + p.out)
    check("... the cloud's older copy is on the phone first", "pc 1" in p.backups().values(), str(p.backups()))

    p.put(p.up, "s/a.sav", "pc 3")
    p.put(p.valve, "s/a.sav", "never synced")
    p.run()
    check("a newer one from a PC comes down to both, and the host is started anew once", p.tree(p.saves)["s/a.sav"] == "pc 3" and
          p.tree(p.valve)["s/a.sav"] == "pc 3" and p.out.count("HOST ANEW") == 1, p.out)
    kept = {k: v for k, v in p.backups().items() if k.split("/")[0].endswith("-steam")}
    check("... what Valve's copy had and no sync had seen is put aside", list(kept.values()) == ["never synced"], str(p.backups()))

    p.put(p.up, "s/a.sav", "pc 4")
    p.run(game={"s/a.sav": "older, played on"}, HOST_LOST="1")
    check("the host does not come back: nothing goes up after the game", p.tree(p.up)["s/a.sav"] == "pc 4" and p.calls() == "", p.out)

    p = Remote("rs_other", valve=False)
    p.put(p.up, "settings.json", "pc")
    p.put(p.saves, "settings.json", "phone")
    p.put(p.steam / "Steam/userdata/1/2/remote", "settings.json", "another game's")
    p.run(choice=0)
    check("another game's Remote Storage is not touched",
          p.tree(p.steam) == {"Steam/userdata/1/2/remote/settings.json": "another game's"} and "HOST ANEW" not in p.out, p.out)
    check("... the home is synced without Valve's copy", p.tree(p.saves) == {"settings.json": "pc"}, p.out)

    p = Remote("rs_fail")
    p.put(p.up, "a.sav", "one")
    p.put(p.saves, "a.sav", "one")
    p.run()
    p.run(before="enum_fail", game={"a.sav": "two"})
    check("the start's listing failed: the end uploads by itself, here too", p.tree(p.up) == {"a.sav": "two"}, p.out)

    p = Remote("rs_two")
    p.put(p.up, "a.sav", "pc")
    p.put(p.saves, "a.sav", "phone")
    p.put(p.saves / "old", "a.sav", "phone, older")
    p.run(choice=0)
    check("two folders alike: neither is written to", p.tree(p.saves) == {"a.sav": "phone", "old/a.sav": "phone, older"} and
          "none is taken" in p.out, p.out)
    p.put(p.saves / str(ID), "a.sav", "the account's")
    p.run(choice=0)
    check("... the one named after the account is taken", p.tree(p.saves) ==
          {"a.sav": "phone", "old/a.sav": "phone, older", f"{ID}/a.sav": "pc"}, p.out)


def client_storage():
    """A game whose cloud names are no paths of its saves: it reads them through ISteamRemoteStorage alone."""
    p = Remote("rs_only")
    p.put(p.steam / "Steam/userdata/1/config", "localconfig.vdf", "")
    p.put(p.up, "_SAVE_me/q1/q1.lsv", "pc 1")
    p.put(p.up, "_PROFILE_me/profile.lsb", "pc profile")
    p.run()
    check("saves by Remote Storage alone come down into the Steam client",
          p.tree(p.valve) == {"_SAVE_me/q1/q1.lsv": "pc 1", "_PROFILE_me/profile.lsb": "pc profile"} and "ASKED" not in p.out and
          "lists 2 file(s)" in p.start, p.out)
    check("... before the game, without a new start of the client, and nothing goes up", "HOST ANEW" not in p.out and p.calls() == "", p.out)
    p.run()
    check("... the next start has nothing to do", "2 already the same" in p.start and p.calls() == "", p.out)
    p.run(game=f"printf 'phone 2' > '{p.valve}/_SAVE_me/q1/q1.lsv' && mkdir -p '{p.valve}/_SAVE_me/q2' && "
               f"printf new > '{p.valve}/_SAVE_me/q2/q2.lsv' && printf x > '{p.valve}/_SAVE_me/q2/q2.tmp'")
    check("what the game writes there goes up", p.tree(p.up) ==
          {"_SAVE_me/q1/q1.lsv": "phone 2", "_SAVE_me/q2/q2.lsv": "new", "_PROFILE_me/profile.lsb": "pc profile"}, str(p.tree(p.up)) + p.out)
    check("... the cloud's older copy is on the phone first", "pc 1" in p.backups().values(), str(p.backups()))
    p.put(p.up, "_SAVE_me/q1/q1.lsv", "pc 3", age=-9999)
    p.run()
    check("a newer one from a PC comes down unasked", p.tree(p.valve)["_SAVE_me/q1/q1.lsv"] == "pc 3" and "ASKED" not in p.out, p.out)
    check("... the phone's older copy is kept", "phone 2" in p.backups().values(), str(p.backups()))
    p.put(p.up, "_SAVE_me/q1/q1.lsv", "pc 4", age=-9999)
    p.run(before="write_fail")
    check("the client does not take it: it is put in its folder and the host is started anew",
          p.tree(p.valve)["_SAVE_me/q1/q1.lsv"] == "pc 4" and p.out.count("HOST ANEW") == 1, p.out)

    p = Remote("rs_elsewhere")
    p.put(p.up, "_SAVE_me/q1.lsv", "pc 1")
    p.run(before="elsewhere", game=f"mkdir -p '{p.valve}' && printf new > '{p.valve}/n.lsv'")
    check("a client that keeps the files elsewhere: neither side is touched",
          p.tree(p.valve) == {"n.lsv": "new"} and p.tree(p.up) == {"_SAVE_me/q1.lsv": "pc 1"}, p.out)

    p = Remote("rs_none", valve=False)
    p.put(p.up, "_SAVE_me/q1.lsv", "pc 1")
    p.run()
    check("no folder of the account: saves not synced", "no folder is known" in p.out and p.tree(p.steam) == {}, p.out)


try:
    if not build():
        print("FAIL build")
        sys.exit(1)
    for part in (ordinary, between_devices, names, careful, broken, at_once, switches, old_state, remote_storage, client_storage):
        part()
finally:
    shutil.rmtree(W, ignore_errors=True)
print(f"Steam Cloud test: {passed} passed, {failed} failed")
sys.exit(1 if failed else 0)
