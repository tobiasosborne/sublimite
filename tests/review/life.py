"""Random lives of the shipped binary over its command stream: typing, undo, saves, switches, closes, quits,
kills at any moment, other programs' writes, renames, links and modes, and a journal whose disk is full for a
while. The oracle keeps the text of every tab by what the stream answered:
 - after a kill or a quit every unsaved text is in the session again, or whole in its file, or a draft where
   its file is over 64 KiB and was changed (the signed limit);
 - SAVED means that the file named by LIST has exactly the text;
 - a version of the file that this text was not told of is never replaced without a refusal before.
    python3 -B life.py FIRST COUNT [STEPS]"""
import os, random, signal, socket, subprocess, sys, tempfile, shutil, time
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
EXE = os.environ.get("REVIEW_EXE", str(ROOT / "build/sublimite-v2"))
FINAL = {"OPENED", "APPLY", "SAVED", "REFUSED", "SAVE_FAILED", "SELECTED", "CLOSED", "STATE", "BYTES", "CLOSED_SESSION", "SOURCE", "END"}
class Bad(Exception): pass
def net(b): return b"%d:%s," % (len(b), b)

class Life:
    def __init__(self, seed, steps):
        self.r, self.steps, self.log = random.Random(seed), steps, []
        self.root = Path(tempfile.mkdtemp(prefix=f"life-{seed}-", dir="/dev/shm"))
        for d in ("data", "config", "run", "work", "home"): (self.root / d).mkdir(mode=0o700)
        self.full = self.root / "full"
        self.env = {"PATH": "/usr/bin:/bin", "HOME": str(self.root / "home"), "XDG_DATA_HOME": str(self.root / "data"),
                    "XDG_CONFIG_HOME": str(self.root / "config"), "XDG_RUNTIME_DIR": str(self.root / "run"),
                    "PREVIEW_RUN_FULL_DISK": str(self.full), "LD_PRELOAD": str(ROOT / "build/preview_run_fault.so")}
        if os.environ.get("REVIEW_FAULT") == "nosync": self.env["PREVIEW_RUN_FAIL_SYNC"] = self.env.pop("PREVIEW_RUN_FULL_DISK")
        self.mapped = bool(os.environ.get("REVIEW_MAPPED"))
        if self.mapped: self.env["PREVIEW_RUN_SMALL_MEMORY"] = "1"      # what is over 1 MiB is mapped
        self.texts = {}     # owner: dict(text, base (all versions possible), dirty, path, known, foreign)
        self.active, self.serial, self.bytes, self.drafts, self.races, self.sudden = 0, 0, 0, 0, 0, False
        self.journal = self.root / "data/sublimite-v2/session.journal"
        self.files = [self.root / "work" / f"f{i}" for i in range(4)]
        for i, f in enumerate(self.files): self.put(f, self.stuff(130 if i < 3 else 1100000 if self.mapped else 90000))

    def stuff(self, n): return (f"[{self.r.randrange(10**9)}]\n".encode() * (n // 8 + 1))[:n]
    def put(self, f, b): f.write_bytes(b); self.bytes += len(b)
    def say(self, *what): self.log.append(" ".join(str(w)[:90] for w in what))

    # -- the wire
    def start(self):
        a, b = socket.socketpair()
        self.p = subprocess.Popen([EXE, "--headless-fd", str(b.fileno())], env=self.env, pass_fds=(b.fileno(),), stderr=subprocess.PIPE)
        b.close(); self.s, self.buf, self.id, self.pending = a, b"", 0, {}
        self.s.settimeout(20)
    def frame(self):
        while True:
            i = self.buf.find(b":")
            if i > 0 and len(self.buf) >= i + 2 + int(self.buf[:i]):
                n = int(self.buf[:i]); body, self.buf = self.buf[i + 1:i + 1 + n], self.buf[i + 2 + n:]
                out = []
                while body:
                    j = body.index(b":"); k = int(body[:j]); out.append(body[j + 1:j + 1 + k]); body = body[j + 2 + k:]
                return int(out[0]), out[1].decode(), out[2:]
            try: got = self.s.recv(1 << 20)
            except socket.timeout: raise Bad(f"no answer for 20 s to {self.last!r:.80}, full {self.full.exists()}")
            if not got: raise Bad(f"the program ended: {self.p.wait()} {self.p.stderr.read()[-300:]}")
            self.buf += got
    def ask(self, verb, *f, wait=True):
        self.id += 1; me = self.id; self.last = (verb, *f)
        self.s.sendall(net(b"".join(net(x if isinstance(x, bytes) else str(x).encode()) for x in (me, verb, *f))))
        out = []
        while wait:
            i, kind, rest = self.frame()
            if i == 0: self.say("evidence", kind, rest); continue
            if i != me:
                if kind in FINAL and i in self.pending: self.settle(i, kind, rest)
                continue
            if kind == "SUSPENDED": return kind, rest
            if kind == "ENTRY": out.append(rest); continue
            if kind in FINAL: return (kind, out, rest) if verb == "LIST" else (kind, rest)
    def settle(self, i, kind, rest):
        t, after = self.pending.pop(i)
        t["maybe"] = None
        t["blind"] = False
        if kind == "APPLY":
            t.update(text=after if after is not None else t["text"], dirty=True); t["reread"] = after is None
    def read(self, owner):
        size, out = None, b""
        while True:
            for n in (1048000, 65536, 4096, 256, 16, 1):
                k, rest = self.ask("READ", owner, len(out), n)
                if k == "BYTES": out += rest[-1]; break
            else: return out
    def listing(self):
        k, es, end = self.ask("LIST")
        if k == "REFUSED": raise Bad(f"LIST refused {es} {end}")
        return [(int(o), kind.decode(), p.decode()) for o, kind, p in es], int(end[0] or 0)

    # -- the oracle
    def version(self, path):
        try: st = os.stat(path)
        except FileNotFoundError: return None
        return st.st_ino, st.st_size, st.st_mtime_ns
    def changes(self, path):
        try: return os.stat(path).st_ctime_ns
        except FileNotFoundError: return None
    def rests(self, t):
        """The file that the text is recorded over: over 64 KiB it is not copied into the journal."""
        t["ctime"] = self.changes(t["path"]) if t["path"] else None
        t["big"] = len(t["text"]) > 65536
    def adopt(self, o, path):
        self.texts[o] = dict(text=self.read(o), dirty=False, path=path, known=self.version(path) if path else None, maybe=None)
        t = self.texts[o]; self.rests(t); return t
    def back(self, how):
        before, self.texts, self.active = self.texts, {}, 0
        es, active = self.listing()
        now = {o: (kind, p, None if kind == "UNRESOLVED" else self.read(o)) for o, kind, p in es}
        texts = [t for _, _, t in now.values()]
        drafts = [p for k, p, _ in now.values() if k == "UNRESOLVED"]
        for o, t in before.items():
            want = [t["text"]] + ([t["maybe"]] if t["maybe"] is not None else [])
            if not t["dirty"] or t.get("blind") or (not t["path"] and t["text"] == b""): continue
            if any(w in texts for w in want): continue
            if t["path"] and Path(t["path"]).exists() and Path(t["path"]).read_bytes() in want: continue
            if t.get("big") and t["path"] in drafts and self.changes(t["path"]) != t["ctime"]: self.drafts += 1; continue
            if t["path"] in drafts and self.sudden: self.races += 1; continue   # no idle moment for the copy by value
            raise Bad(f"after {how}: unsaved text of {o} {t['path']} lost: {want[0][:60]!r}, there: {[(k, p, (x or b'')[:40]) for k, p, x in now.values()]}")
        for o, (kind, p, x) in now.items():
            if kind == "UNRESOLVED": continue
            k, rest = self.ask("STATUS", o); dirty = rest[6] == b"1" if len(rest) > 6 else None
            old = before.get(o)
            self.texts[o] = dict(text=x, dirty=dirty, path=p, maybe=None, beside=kind == "RECOVERED",
                                 known=old["known"] if old and old["path"] == p and dirty else self.version(p) if p else None,
                                 origin=old["origin"] if old and "origin" in old else self.version(p) if p else None)
            if old and "big" in old and dirty: self.texts[o].update(ctime=old["ctime"], big=old["big"])
            else: self.rests(self.texts[o])
            if not dirty and p and Path(p).exists() and Path(p).read_bytes() != x: raise Bad(f"after {how}: {p} is called saved and is not")
            if dirty is False and not p and x: raise Bad(f"after {how}: an untitled text is called saved")
        self.active = active if active in self.texts else 0

    def edit(self, verb, after, *f):
        t = self.texts[self.active]
        k, rest = self.ask(verb, *f)
        self.say(verb, self.active, k, rest[:3])
        if k == "APPLY":
            t.update(text=after if after is not None else self.read(self.active), dirty=None)
            k, rest = self.ask("STATUS", self.active); t["dirty"] = rest[6] == b"1"
            if not t["dirty"] and t["path"] and Path(t["path"]).exists() and self.version(t["path"]) == t["origin"] and Path(t["path"]).read_bytes() != t["text"]:
                raise Bad(f"{t['path']} is called saved after {verb} and is not")
        elif k == "SUSPENDED": self.pending[self.id] = (t, after); t["maybe"], t["blind"] = after, after is None

    def save(self):
        o, t = self.active, self.texts[self.active]
        was = self.version(t["path"]) if t["path"] else None
        names = set(os.listdir(self.root / "work"))
        k, rest = self.ask("SAVE"); self.say("SAVE", o, t["path"], k, rest[:4])
        if k == "SAVED" and (self.pending or self.full.exists() and self.mapped):
            p = t["path"]
            if t.get("beside"): t["beside"] = False; p = str(max((self.root / "work").glob(Path(p).name + ".recovered*"), key=lambda x: x.stat().st_ctime_ns)); t["path"] = p
            if Path(p).read_bytes() != t["text"]: raise Bad(f"SAVED with an edit held, but {p} has another text")
            t.update(known=self.version(p), dirty=False); t["origin"] = t["known"]; self.rests(t)
        elif k == "SAVED":
            es, _ = self.listing(); p = next(p for i, _, p in es if i == o)
            if t.get("beside"):
                if Path(p).name in names: raise Bad(f"a text beside its file replaced {p}")
                t["beside"] = False
            elif was != t["known"]: raise Bad(f"{p}: replaced a version it had not told of: {was} {t['known']}")
            if Path(p).read_bytes() != t["text"]: raise Bad(f"SAVED, but {p} has {Path(p).read_bytes()[:60]!r}, not {t['text'][:60]!r}")
            t.update(path=p, dirty=False, known=self.version(p)); t["origin"] = t["known"]; self.rests(t)
            self.bytes += len(t["text"])
        elif k == "REFUSED":
            if rest[1] in (b"ERR_CHANGED", b"OTHER_DEPENDENT"): t["known"] = was
        if was is not None and k != "SAVED" and self.version(t["path"]) != was: raise Bad(f"{k}, and the file changed")

    def outside(self):
        f, g = self.r.sample(self.files, 2); what = self.r.choice(("write", "replace", "unlink", "chmod", "mv", "same", "touch"))
        self.say("outside", what, f.name, g.name)
        if what == "write" and self.mapped and f.exists() and f.stat().st_size > 1 << 20: return    # signed: shown by the title
        if what == "write" and f.exists(): f.chmod(0o600); self.put(f, self.stuff(self.r.choice((0, 50, 130, 70000))))
        elif what == "replace": n = f.with_name("new"); self.put(n, self.stuff(self.r.choice((50, 130, 80000, 1100000 if self.mapped else 80000)))); n.rename(f)
        elif what == "unlink": f.unlink(missing_ok=True)
        elif what == "chmod" and f.exists(): f.chmod(self.r.choice((0o444, 0o600, 0o640)))
        elif what == "mv" and f.exists(): f.rename(g)
        elif what == "touch" and f.exists(): os.utime(f)
        elif what == "same":     # another program writes the very text of a tab
            ts = [t for t in self.texts.values() if t["path"] == str(f)]
            if ts: n = f.with_name("new"); self.put(n, ts[0]["text"]); n.rename(f)

    def step(self):
        if os.environ.get("REVIEW_FLAP") and self.r.random() < .06: self.flap()
        r = self.r.random(); t = self.texts.get(self.active)
        if self.full.exists() and (r < .05 or .65 <= r < .74 or not t): r = .87    # their answers wait for the disk
        if r < .05 or (not t and not self.full.exists()):
            if self.r.random() < .3: k, rest = self.ask("NEW"); p = ""
            else:
                f = self.r.choice(self.files); k, rest = self.ask("OPEN", f); p = str(f)
            self.say("open", p, k, rest)
            if k == "OPENED":
                o = int(rest[0]); self.active = o
                if o not in self.texts: self.adopt(o, p)["origin"] = self.version(p) if p else None
            elif k != "OPENED":
                self.active = 0
                if self.texts and self.r.random() < .8: self.switch()
        elif r < .45:
            s, at = self.stuff(self.r.choice((3, 9, 9, 40))), self.r.randrange(len(t["text"]) + 1)
            cut = self.r.choice((0, 0, 0, min(7, len(t["text"]) - at), len(t["text"]) - at))
            self.edit("REPLACE", t["text"][:at] + s + t["text"][at + cut:], at, cut, s)
        elif r < .53: self.edit(self.r.choice(("UNDO", "UNDO", "REDO")), None)
        elif r < .65: self.save()
        elif r < .72: self.switch()
        elif r < .74 and t["maybe"] is None:
            k, rest = self.ask("CLOSE_DISCARD"); self.say("CLOSE", self.active, k, rest)
            if k == "CLOSED": del self.texts[self.active]; _, self.active = self.listing()
            if self.active not in self.texts: self.active = 0
        elif r < .86: self.outside()
        elif r < .90:
            self.full.unlink() if self.full.exists() else self.full.touch(); self.say("full disk", self.full.exists())
            if self.full.exists() and self.active in self.texts and not self.pending and os.environ.get("REVIEW_HELD"):
                t = self.texts[self.active]; self.edit("REPLACE", b"!" + t["text"], 0, 0, b"!")     # steps round brief_full.py
            for _ in range(200):        # the repair is one attempt for each event
                if self.full.exists() or not self.pending: break
                self.ask("STATUS", self.active); time.sleep(.005)
            else: raise Bad("an edit held by a full disk does not end with it")
            for o, x in self.texts.items():
                if x.pop("reread", False): x["text"] = self.read(o)
        elif r < .97:
            if t and self.r.random() < .4 and not self.pending:      # in the middle of a save or an edit
                at = 0; s = b"<mid>"
                if self.r.random() < .5: self.ask("REPLACE", at, 0, s, wait=False); t["maybe"] = s + t["text"]
                else:
                    was, p = self.version(t["path"]) if t["path"] else None, t["path"]
                    self.ask("SAVE", wait=False)
                    if was == t["known"]: t["mid"] = True
                time.sleep(self.r.random() * .004)
                self.say("mid", "edit" if t["maybe"] else "save")
            self.sudden = self.full.exists() or self.r.random() < .5
            if not self.sudden: time.sleep(.04)
            self.say("KILL", "sudden" if self.sudden else ""); self.p.kill(); self.p.wait(); self.s.close()
            if t and t.pop("mid", False) and t["path"] and Path(t["path"]).exists() and Path(t["path"]).read_bytes() == t["text"]: t["dirty"] = False
            if self.r.random() < .4: self.outside()
            for _ in range(self.r.choice((0, 0, 1, 2))):
                self.start(); self.id += 1; self.s.sendall(net(net(b"1") + net(b"LIST"))); time.sleep(self.r.random() * .02); self.p.kill(); self.p.wait(); self.s.close(); self.say("killed in the start")
            if os.environ.get("REVIEW_FULL_START") and self.r.random() < .7:
                if self.full_start(): return
            self.full.unlink(missing_ok=True)
            self.start(); self.back("a kill")
        else:
            k, rest = self.ask("QUIT"); self.say("QUIT", k)
            self.sudden = k == "SUSPENDED"
            if k == "SUSPENDED": self.p.kill(); how = "a kill in a held quit"
            elif k == "CLOSED_SESSION": how = "a quit"
            else: raise Bad(f"QUIT: {k} {rest}")
            try: self.p.wait(20)
            except subprocess.TimeoutExpired: raise Bad("QUIT was answered and the program stays")
            self.s.close(); self.full.unlink(missing_ok=True)
            if how == "a quit" and not any(t["dirty"] for t in self.texts.values()) and not self.drafts and self.journal.exists(): self.say("journal stays")
            self.start(); self.back(how)
    def flap(self):
        """The disk is full for a save, and then full and not full in turn, with a key at each."""
        if not self.texts.get(self.active) or self.pending or self.full.exists(): return
        self.full.touch(); self.say("flap"); self.save()
        for i in range(self.r.choice((0, 1, 4, 9, 14))):
            if self.full.exists(): self.full.unlink()
            else: self.full.touch()
            time.sleep(self.r.choice((0, 0, .001, .01, .04)))
            if self.pending or self.r.random() < .3: self.ask("STATUS", self.active); continue
            t = self.texts[self.active]; self.edit("REPLACE", b"." + t["text"], 0, 0, b".")
        self.full.unlink(missing_ok=True)
        for _ in range(400):
            if not self.pending: break
            self.ask("STATUS", self.active); time.sleep(.005)
        else: raise Bad("an edit held by a flapping disk does not end with it")
        for o, x in self.texts.items():
            if x.pop("reread", False): x["text"] = self.read(o)
        t = self.texts[self.active]
        self.edit("REPLACE", b"after" + t["text"], 0, 0, b"after"); time.sleep(.08)     # an idle moment for the copy

    def full_start(self):
        """A start while the journal's disk is full, some keys and saves there, and an end or room again. True: it goes on."""
        self.full.touch(); self.start(); self.say("a start on a full disk"); time.sleep(self.r.choice((0, .002, .02, .1)))
        self.s.settimeout(.6)
        try: self.ask("STATUS", 1); hears = True
        except Bad as e:        # the stream answers nobody before every file that was reopened has its record
            if "no answer" not in str(e): raise
            hears = False; self.waits = getattr(self, "waits", 0) + 1; self.say("  the stream waits")
        self.s.settimeout(20)
        for _ in range(self.r.randrange(5) if hears else 0):
            if self.r.random() < .6:
                before = {f: (self.version(f), f.read_bytes()) for f in (self.root / "work").iterdir()}
                k, rest = self.ask("SAVE"); self.say("  SAVE", k, rest[:4])
                after = {f: (self.version(f), f.read_bytes()) for f in (self.root / "work").iterdir()}
                changed = [f for f in after if before.get(f, (None,))[0] != after[f][0]]
                if k != "SAVED":
                    if changed: raise Bad(f"{k}, and {changed} changed")
                    if rest[1] in (b"ERR_CHANGED", b"OTHER_DEPENDENT"):     # it told of every version there is
                        for t in self.texts.values(): t["known"] = self.version(t["path"]) if t["path"] else None
                    continue
                t = self.texts.get(int(rest[0]))
                if len(changed) != 1: raise Bad(f"SAVED, and {changed} changed")
                f = changed[0]
                if not t: raise Bad(f"SAVED a text that nobody had: {rest}")
                if after[f][1] not in (t["text"], t["maybe"]) and not t.get("blind"): raise Bad(f"SAVED, but {f} has {after[f][1][:60]!r} and not {t['text'][:60]!r}")
                if f in before and str(f) == t["path"] and before[f][0] != t["known"] and before[f][1] != t["text"] and not t.get("mid"):
                    raise Bad(f"{f}: replaced a version it had not told of: {before[f][0]} {t['known']}")
                t["dirty"], t["known"], t["origin"] = False, after[f][0], after[f][0]
            else:
                k, rest = self.ask("REPLACE", 0, 0, b"@"); self.say("  REPLACE", k, rest[:3])
                if k == "APPLY": raise Bad("an edit applied while the journal takes nothing")
        how = self.r.choice(("kill", "kill", "quit", "hang up", "room") if hears else ("kill", "room")); self.say("  then", how)
        if how == "room":
            self.full.unlink()
            for _ in range(3): self.ask("STATUS", 1); time.sleep(.02)
            self.back("room after a start on a full disk")
            if self.texts: self.active = 0; self.switch()   # LIST may name another one than keys go to: standin.py
            return True
        if how == "quit":
            k, _ = self.ask("QUIT"); self.say("  QUIT", k)
            if k == "CLOSED_SESSION":
                self.p.wait(20); self.s.close(); return False
        if how == "hang up":
            self.s.close()
            try: self.p.wait(5)
            except subprocess.TimeoutExpired: self.say("  it stays")
        self.p.kill(); self.p.wait(); self.s.close(); return False
    def switch(self):
        o = self.r.choice(list(self.texts)); k, rest = self.ask("SWITCH", o); self.say("SWITCH", o, k)
        if k == "SELECTED" or k == "SUSPENDED": self.active = o
    def run(self):
        try:
            self.start(); self.back("the first start")
            for _ in range(self.steps): self.step()
            return None
        except (Bad, BrokenPipeError, ConnectionResetError, StopIteration, KeyError) as e: return repr(e)
        finally:
            self.p.kill(); self.p.wait(); self.s.close()

if __name__ == "__main__":
    first, count, steps = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3]) if len(sys.argv) > 3 else 120
    bad = wrote = drafts = races = 0; end = time.monotonic() + float(os.environ.get("REVIEW_SECONDS", "55"))
    for seed in range(first, first + count):
        if time.monotonic() > end: print("stopped at", seed); break
        life = Life(seed, steps); why = life.run(); wrote += life.bytes; drafts += life.drafts; races += life.races
        if why:
            bad += 1; print(f"seed {seed}: {why}\n   " + "\n   ".join(life.log[-int(os.environ.get('REVIEW_TAIL', '14')):]), flush=True)
        shutil.rmtree(life.root)
        if bad >= 4: break
    print(f"{bad} bad, last seed {seed}, {drafts} signed drafts, {races} drafts without an idle moment, about {wrote >> 20} MiB in files")
    sys.exit(bool(bad))
