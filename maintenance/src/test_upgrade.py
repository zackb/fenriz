#!/usr/bin/env python3
"""Real upgrades of a throwaway system: its own root, package database, cache and repository.

Runs in a user namespace, so it is root there and nowhere else. The host's /usr is mounted read-only inside the
throwaway root, for hooks and install scripts to have a shell.
"""
import http.server
import json
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

DRIVER = sys.argv[1]
TMP = None


def run(*args, **kw):
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    assert not done.returncode, f"{args[0]}: {done.stdout}"


class World:
    def __init__(self, conf="", siglevel="Never", server=None, tmp=None, mount=True):
        self.dir = pathlib.Path(tempfile.mkdtemp(dir=tmp or TMP))
        self.root, self.repo = self.dir / "root", self.dir / "repo"
        self.db = self.root / "var/lib/pacman"
        for d in (self.db, self.repo, self.root / "usr", self.root / "etc/hooks", self.root / "cache", self.root / "tmp"):
            d.mkdir(parents=True)
        (self.dir / "gnupg").mkdir(mode=0o700)
        if mount:
            run("mount", "--rbind", "-o", "ro", "/usr", self.root / "usr")
            run("mount", "-o", "remount,bind,ro", self.root / "usr")
        for name in ("bin", "lib", "lib64"):
            (self.root / name).symlink_to("usr/" + ("bin" if name == "bin" else "lib"))
        self.conf = self.dir / "pacman.conf"
        self.conf.write_text(
            f"[options]\nRootDir = {self.root}\nDBPath = {self.db}/\nCacheDir = {self.root}/cache/\n"
            f"LogFile = {self.dir}/pacman.log\nHookDir = {self.root}/etc/hooks/\nGPGDir = {self.dir}/gnupg/\n"
            f"Architecture = auto\nSigLevel = {siglevel}\n{conf}\n"
            f"[test]\nServer = {server or 'file://' + str(self.repo)}\n"
        )

    def package(self, name, version, files=None, install=None, **meta):
        """Builds a package. `files` maps path to content; `meta` is extra .PKGINFO lines."""
        build = pathlib.Path(tempfile.mkdtemp(dir=self.dir))
        info = [f"pkgname = {name}", f"pkgbase = {name}", f"pkgver = {version}", "pkgdesc = Test", "arch = any", "size = 1"]
        for key, values in meta.items():
            info += [f"{key} = {v}" for v in ([values] if isinstance(values, str) else values)]
        (build / ".PKGINFO").write_text("\n".join(info) + "\n")
        if install:
            (build / ".INSTALL").write_text(install)
        for path, content in (files if files is not None else {f"opt/{name}": version}).items():
            (build / path).parent.mkdir(parents=True, exist_ok=True)
            (build / path).write_bytes(content if isinstance(content, bytes) else content.encode())
        out = self.dir / f"{name}-{version}-any.pkg.tar.zst"
        names = sorted(os.listdir(build))
        run("bsdtar", "-cf", out, "--zstd", "--uid", "0", "--gid", "0", *names, cwd=build)
        return out

    def install(self, *packages):
        run("pacman", "-U", "--noconfirm", "--config", self.conf, *packages)

    def publish(self, *packages):
        for p in packages:
            shutil.copy(p, self.repo)
        run("repo-add", self.repo / "test.db.tar.gz", *(self.repo / p.name for p in packages))
        # libalpm skips a list that is no newer, to the second.
        self.published = getattr(self, "published", time.time()) + 10
        os.utime(self.repo / "test.db.tar.gz", (self.published, self.published))

    def version(self, name):
        found = [d.name for d in (self.db / "local").iterdir() if d.name.rsplit("-", 2)[0] == name]
        return found[0].split("-", name.count("-") + 1)[-1] if found else None

    def read(self, path):
        p = self.root / path
        return p.read_text() if p.exists() else None

    def locked(self):
        return (self.db / "db.lck").exists()

    def upgrade(self, approved=(), answer=1, on=None, env=None):
        return Upgrade(self, approved, answer, on, env)


class Upgrade:
    """Plays the window. `on` is called with every message, and may act on it."""

    def __init__(self, world, approved, answer, on, env):
        self.messages = []
        self.process = p = subprocess.Popen(
            [DRIVER, "serve", world.conf], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env
        )
        self.send(type="upgrade", approved=[{"name": n, "new": v} for n, v in approved])
        for line in p.stdout:
            m = json.loads(line)
            self.messages.append(m)
            if m["type"] == "question":
                self.send(type="answer", choice=answer)
            if on:
                on(self, m)
            if m["type"] == "result" and not p.stdin.closed:
                p.stdin.close()
            if p.stdout.closed:
                break
        self.status = p.wait(30)

    def send(self, **m):
        self.process.stdin.write((json.dumps(m) + "\n").encode())
        self.process.stdin.flush()

    def texts(self, kind):
        return [m["text"] for m in self.messages if m["type"] == kind]

    @property
    def result(self):
        last = self.messages[-1]
        assert last["type"] == "result", last
        return last["outcome"], last.get("error", "")


def test_upgrade():
    w = World()
    hook = "[Trigger]\nOperation = Upgrade\nType = Package\nTarget = a\n[Action]\nDescription = Testing\nWhen = %s\nExec = /bin/sh -c 'echo %s >> /tmp/hooks'\n"
    (w.root / "etc/hooks/1.hook").write_text(hook % ("PreTransaction", "pre"))
    (w.root / "etc/hooks/2.hook").write_text(hook % ("PostTransaction", "post"))
    w.install(w.package("a", "1-1", files={"etc/a.conf": "one", "opt/a": "1"}, backup="etc/a.conf"), w.package("b", "1-1"))
    (w.root / "etc/a.conf").write_text("mine")
    script = "post_upgrade() { echo 'hello from a'; echo out; read x && echo \"got $x\"; }\n"
    w.publish(
        w.package("a", "2-1", files={"etc/a.conf": "two", "opt/a": "2"}, install=script, backup="etc/a.conf", depend="new"),
        w.package("new", "1-1"),
        w.package("b", "1-1"),
    )
    u = w.upgrade([("a", "2-1"), ("new", "1-1")])
    assert u.result == ("done", ""), u.messages
    assert not u.texts("question")  # it is what was reviewed
    assert w.version("a") == "2-1" and w.version("new") == "1-1" and w.read("opt/a") == "2"
    assert w.read("tmp/hooks") == "pre\npost\n"
    assert w.read("etc/a.conf") == "mine" and w.read("etc/a.conf.pacnew") == "two"
    assert "hello from a" in u.texts("log") and not any("got" in t for t in u.texts("log"))
    assert any("a.conf.pacnew" in t for t in u.texts("log"))
    assert "starting full system upgrade" in (w.dir / "pacman.log").read_text()
    fractions = [round(m["fraction"], 6) for m in u.messages if m["type"] == "progress"]
    assert fractions == sorted(fractions) and fractions[-1] == 1, fractions
    assert not w.locked()

    again = w.upgrade()
    assert again.result == ("done", "") and not again.texts("question")


def test_file_names_outside_ascii():
    for locale in ("C", "en_US.UTF-8"):  # pkexec passes on the user's
        w = World()
        w.install(w.package("a", "1-1"))
        w.publish(w.package("a", "2-1", files={"opt/\u00defoo": "2"}))
        u = w.upgrade([("a", "2-1")], env=dict(os.environ, LC_ALL=locale))
        assert u.result == ("done", ""), (locale, u.messages)
        assert w.version("a") == "2-1" and w.read("opt/\u00defoo") == "2", locale


def test_unreviewed_change():
    w = World()
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "3-1"))
    u = w.upgrade([("a", "2-1")], answer=0)
    assert u.result == ("declined", "") and w.version("a") == "1-1" and not w.locked()
    assert "a 3-1" in u.texts("question")[0]
    assert w.upgrade([("a", "2-1")], answer=1).result[0] == "done" and w.version("a") == "3-1"


def test_replacement():
    w = World()
    w.install(w.package("old", "1-1"))
    w.publish(w.package("successor", "1-1", replaces="old", conflict="old"))
    approved = [("successor", "1-1"), ("old", "")]
    u = w.upgrade(approved, answer=0)
    assert u.result[0] == "declined" and "removes old" in u.texts("question")[0] and w.version("old") == "1-1"
    assert w.upgrade(approved).result[0] == "done"
    assert w.version("old") is None and w.version("successor") == "1-1"


def test_conflict():
    w = World()
    w.install(w.package("a", "1-1"), w.package("b", "1-1"))
    w.publish(w.package("a", "2-1", conflict="b"))
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "done" and "removes b" in u.texts("question")[0]
    assert w.version("b") is None and w.version("a") == "2-1"


def test_held():
    w = World(conf="HoldPkg = b")
    w.install(w.package("a", "1-1"), w.package("b", "1-1"))
    w.publish(w.package("a", "2-1", conflict="b"))
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "failed" and "remove b" in u.result[1], u.result
    assert w.version("a") == "1-1" and w.version("b") == "1-1" and not w.locked()


def test_broken_dependency():
    w = World()
    w.install(w.package("lib", "1-1", provides="lib.so=1"), w.package("app", "1-1", depend="lib.so=1"))
    w.publish(w.package("lib", "2-1", provides="lib.so=2"))
    u = w.upgrade([("lib", "2-1")])
    assert u.result[0] == "failed" and "app needs lib.so=1" in u.result[1], u.result
    assert w.version("lib") == "1-1" and not w.locked()


def test_options():
    w = World(conf="IgnorePkg = a\nNoUpgrade = opt/b\nNoExtract = opt/skip")
    w.install(w.package("a", "1-1"), w.package("b", "1-1"))
    w.publish(w.package("a", "2-1"), w.package("b", "2-1", files={"opt/b": "2", "opt/skip": "x", "opt/more": "y"}))
    u = w.upgrade([("b", "2-1")])
    assert u.result[0] == "done" and not u.texts("question")
    assert w.version("a") == "1-1" and w.version("b") == "2-1"
    assert w.read("opt/b") == "1-1" and w.read("opt/b.pacnew") == "2"
    assert w.read("opt/skip") is None and w.read("opt/more") == "y"


def test_unsupported_option():
    w = World(conf="XferCommand = /bin/false")
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "2-1"))
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "failed" and "XferCommand" in u.result[1] and w.version("a") == "1-1"


def test_bad_packages():
    for siglevel, damage in (("Required DatabaseNever", False), ("Never", True)):
        w = World(siglevel="Never")
        w.install(w.package("a", "1-1"))
        new = w.package("a", "2-1")
        w.publish(new)
        w.conf.write_text(w.conf.read_text().replace("SigLevel = Never", "SigLevel = " + siglevel))
        if damage:
            data = bytearray(new.read_bytes())
            data[len(data) // 2] ^= 0xFF
            (w.repo / new.name).write_bytes(data)
        u = w.upgrade([("a", "2-1")])
        # A missing signature file already fails the download.
        reason = "not signed correctly" if damage else "Could not download"
        assert u.result[0] == "failed" and reason in u.result[1], u.result
        assert "Nothing was changed" in u.result[1] and w.version("a") == "1-1" and not w.locked()


def test_signatures():
    w = World()
    gpg = ("gpg", "--homedir", w.dir / "gnupg", "--batch", "--passphrase", "", "--pinentry-mode", "loopback")
    run(*gpg, "--quick-gen-key", "tester", "ed25519", "sign", "never")
    w.install(w.package("a", "1-1"))
    good, forged = w.package("a", "2-1"), w.package("a", "3-1")
    for p in (good, forged):
        run(*gpg, "--detach-sign", p)
    shutil.copy(f"{good}.sig", w.repo)
    shutil.copy(f"{good}.sig", w.repo / (forged.name + ".sig"))  # a real signature, of something else
    w.conf.write_text(w.conf.read_text().replace("SigLevel = Never", "SigLevel = Required DatabaseNever"))
    w.publish(good)
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "done" and w.version("a") == "2-1", u.messages
    w.publish(forged)
    u = w.upgrade([("a", "3-1")])
    assert u.result[0] == "failed" and "not signed correctly" in u.result[1] and w.version("a") == "2-1", u.messages
    run("gpgconf", "--homedir", w.dir / "gnupg", "--kill", "all")


def test_file_conflict():
    w = World()
    w.install(w.package("a", "1-1"))
    (w.root / "opt/extra").write_text("not from a package")
    w.publish(w.package("a", "2-1", files={"opt/extra": "x"}))
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "failed" and "/opt/extra" in u.result[1], u.result
    assert w.version("a") == "1-1" and w.read("opt/extra") == "not from a package" and not w.locked()


def test_locked():
    w = World()
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "2-1"))
    (w.db / "db.lck").touch()
    u = w.upgrade([("a", "2-1")])
    assert u.result[0] == "failed" and "Another package manager" in u.result[1], u.result
    assert w.locked() and w.version("a") == "1-1"  # it is not ours to delete


def test_failing_hooks():
    hook = "[Trigger]\nOperation = Upgrade\nType = Package\nTarget = a\n[Action]\nWhen = %s\nExec = /bin/false\n%s"
    for when, extra, outcome, version in (
        ("PreTransaction", "AbortOnFail\n", "failed", "1-1"),
        ("PostTransaction", "", "done", "2-1"),
    ):
        w = World()
        (w.root / "etc/hooks/1.hook").write_text(hook % (when, extra))
        w.install(w.package("a", "1-1"))
        w.publish(w.package("a", "2-1"))
        u = w.upgrade([("a", "2-1")])
        assert u.result[0] == outcome and w.version("a") == version and not w.locked(), u.messages
        # An image that failed to build must be heard of before the restart.
        assert bool(u.texts("follow_up")) == (outcome == "done"), u.messages


def test_offline():
    w = World(server="http://127.0.0.1:1")
    w.install(w.package("a", "1-1"))
    u = w.upgrade()
    assert u.result[0] == "failed" and "Could not get the package lists" in u.result[1] and not w.locked()


def request(w, **message):
    process = subprocess.Popen([DRIVER, "serve", w.conf], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    process.stdin.write(json.dumps(message) + "\n")
    process.stdin.flush()
    out = []
    while not out or out[-1]["type"] != "result":  # closing stdin any sooner would stop it
        out.append(json.loads(process.stdout.readline()))
    process.communicate()
    return out


def test_one_password_for_several_requests():
    w = World()
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "2-1"), w.package("tool", "1-1", provides="tool-api=3"))
    process = subprocess.Popen([DRIVER, "serve", w.conf], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def ask(**message):
        process.stdin.write(json.dumps(message) + "\n")
        process.stdin.flush()
        for line in process.stdout:
            m = json.loads(line)
            if m["type"] == "result":
                return m["outcome"]

    assert ask(type="open") == "done"
    assert ask(type="nonsense") == "failed"
    assert ask(type="upgrade", approved=[{"name": "a", "new": "2-1"}]) == "done" and w.version("a") == "2-1"
    assert ask(type="install_dependencies", names=["tool-api>=2", "a"]) == "done" and w.version("tool") == "1-1"
    assert "%REASON%\n1" in (w.db / "local/tool-1-1/desc").read_text()
    assert ask(type="install_dependencies", names=["nowhere"]) == "failed"
    process.stdin.close()
    assert process.wait(5) == 0 and not w.locked()


def test_orphans():
    w = World()
    w.install(w.package("app", "1-1", depend="used"), w.package("used", "1-1"))
    w.install("--asdeps", w.package("lone", "1-1", depend="chain"), w.package("chain", "1-1"), w.package("later", "1-1"))
    run("pacman", "-D", "--asdeps", "--config", w.conf, "used")
    # Of what was reviewed, only what is an orphan now goes; "later" was not reviewed.
    done = request(w, type="remove_orphans", names=["lone", "chain", "used", "app", "absent"])
    assert done[-1]["outcome"] == "done", done
    assert [w.version(n) for n in ("app", "used", "lone", "chain", "later")] == ["1-1", "1-1", None, None, "1-1"]


def test_clean_cache():
    w = World()
    w.install(w.package("a", "5-1"))
    cache = w.root / "cache"
    for name in ("a", "gone"):
        for v in range(1, 6):
            (cache / f"{name}-{v}-1-any.pkg.tar.zst").write_text("x")
            (cache / f"{name}-{v}-1-any.pkg.tar.zst.sig").write_text("x")
    (cache / "keep me").write_text("x")
    outside = w.dir / "outside"
    outside.mkdir()
    (outside / "file").write_text("x")
    (cache / "download-x1").mkdir(mode=0o700)
    (cache / "download-x1" / "half.part").write_text("x")
    (cache / "download-x1" / "link").symlink_to(outside)
    (cache / "download-link").symlink_to(outside)

    def left():
        return sorted(p.name for p in cache.iterdir())

    # Never under a running pacman.
    before = left()
    (w.db / "db.lck").touch()
    assert request(w, type="clean_cache")[-1]["outcome"] == "failed" and left() == before
    (w.db / "db.lck").unlink()
    assert request(w, type="clean_cache")[-1]["outcome"] == "done" and not w.locked()
    kept = [f"a-{v}-1-any.pkg.tar.zst{s}" for v in (4, 5) for s in ("", ".sig")]
    assert left() == sorted(["keep me", "download-link"] + kept), left()
    assert (outside / "file").exists()


def test_cache_that_is_a_repository():
    w = World()
    cache = w.root / "cache"
    for name in ("mine-1-1-any.pkg.tar.zst", "mine-2-1-any.pkg.tar.zst", "mine.db"):
        (cache / name).write_text("x")
    assert request(w, type="clean_cache")[-1]["outcome"] == "done"
    assert len(list(cache.iterdir())) == 3


SLOW = "post_upgrade() { echo started; sleep 1; echo yes > /tmp/finished; }\n"


def test_window_dies_while_installing():
    for how in ("close", "stop", signal.SIGTERM, signal.SIGHUP):
        w = World()
        w.install(w.package("a", "1-1"), w.package("b", "1-1"))
        w.publish(w.package("a", "2-1", install=SLOW), w.package("b", "2-1"))

        def act(u, m):
            if m["type"] == "log" and m["text"] == "started":
                if how == "close":
                    u.process.stdin.close()
                    u.process.stdout.close()
                elif how == "stop":
                    u.send(type="stop")
                else:
                    u.process.send_signal(how)

        u = w.upgrade([("a", "2-1"), ("b", "2-1")], on=act)
        assert u.status == 0, (how, u.status, u.messages[-3:])
        assert w.read("tmp/finished") == "yes\n" and w.version("a") == "2-1" and w.version("b") == "2-1", how
        assert not w.locked()


def test_stop_at_question():
    for how in ("close", "stop", signal.SIGTERM):
        w = World()
        w.install(w.package("a", "1-1"))
        w.publish(w.package("a", "2-1"))
        process = subprocess.Popen([DRIVER, "serve", w.conf], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        process.stdin.write(b'{"type":"upgrade","approved":[]}\n')
        process.stdin.flush()
        for line in process.stdout:
            if json.loads(line)["type"] == "question":
                break
        assert w.locked()
        if how == "close":
            process.stdin.close()
        elif how == "stop":
            process.stdin.write(b'{"type":"stop"}\n')
            process.stdin.flush()
        else:
            process.send_signal(how)
        assert json.loads(process.stdout.read())["outcome"] == "stopped"
        process.wait(5)
        assert not w.locked() and w.version("a") == "1-1", how


def test_stop_while_downloading():
    """The package arrives in drips, so the stop lands in the middle of it."""
    holder = {}

    class Drip(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            path = holder["repo"] / self.path.lstrip("/")
            if not path.exists():
                return self.send_error(404)
            data = path.read_bytes()
            start = int(self.headers.get("Range", "bytes=0-")[6:].split("-")[0])
            holder["resumed"] = start > 0
            self.send_response(206 if start else 200)
            if start:
                self.send_header("Content-Range", f"bytes {start}-{len(data) - 1}/{len(data)}")
                data = data[start:]
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            step = len(data) if ".db" in path.name else 60_000
            try:
                for i in range(0, len(data), step):
                    self.wfile.write(data[i : i + step])
                    self.wfile.flush()
                    time.sleep(0.1)
            except OSError:
                pass

        def log_message(self, *args):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Drip)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    w = World(server=f"http://127.0.0.1:{server.server_port}")
    holder["repo"] = w.repo
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "2-1", files={"opt/a": os.urandom(3_000_000)}))

    def stop(u, m):
        if m["type"] == "progress" and m["text"].startswith("Downloading") and not holder.get("at"):
            holder["at"] = time.monotonic()
            u.send(type="stop")

    u = w.upgrade([("a", "2-1")], on=stop)
    assert u.result == ("stopped", ""), u.messages
    took = time.monotonic() - holder["at"]
    assert took < 1 and not w.locked() and w.version("a") == "1-1", (took, w.locked())
    del holder["at"]
    again = w.upgrade([("a", "2-1")])  # with the half of it that is there
    assert again.result[0] == "done" and w.version("a") == "2-1" and holder["resumed"], again.messages[-6:]
    server.shutdown()


def test_window_end():
    w = World()
    w.install(w.package("a", "1-1"))
    w.publish(w.package("a", "2-1", install="post_upgrade() { printf 'caf\\xe9\\n'; }\n"))
    window = lambda answer: subprocess.run(
        [DRIVER, "window", w.conf, answer], capture_output=True, text=True, timeout=30
    ).stdout.splitlines()
    out = window("0")
    assert out[-1] == "result 2 " and any(l.startswith("ask New since") for l in out) and w.version("a") == "1-1", out
    out = window("1")
    assert out[-1] == "result 0 " and w.version("a") == "2-1", out
    assert "stoppable 1" in out and any(l.startswith("log caf") for l in out), out
    w.conf.write_text("nonsense")
    out = window("1")
    assert out[-1] == "result 1 Could not read pacman.conf", out


if __name__ == "__main__":
    if "FENRIZ_IN_NAMESPACE" not in os.environ:
        if subprocess.run(["unshare", "-rm", "true"], capture_output=True).returncode:
            print("no user namespaces here")
            sys.exit(77)
        os.environ["FENRIZ_IN_NAMESPACE"] = "1"
        os.execvp("unshare", ["unshare", "-rm", sys.executable, *sys.argv])
    if os.geteuid() or pathlib.Path("/proc/self/uid_map").read_text().split()[2] != "1":
        sys.exit("not in a namespace of our own")
    TMP = tempfile.mkdtemp(prefix="fenriz-upgrade-")
    failed = 0
    only = sys.argv[2:]
    for name, test in list(globals().items()):
        if name.startswith("test_") and (not only or name in only):
            try:
                test()
                print("ok  ", name)
            except Exception as e:
                failed += 1
                where = e.__traceback__.tb_next
                print("FAIL", name, "line", where.tb_lineno, type(e).__name__, str(e)[:1500])
    for mount in pathlib.Path(TMP).glob("*/root/usr"):
        subprocess.run(["umount", "-R", "-l", mount])
    # Never crosses into a mount that would not go away.
    subprocess.run(["rm", "-rf", "--one-file-system", TMP])
    sys.exit(bool(failed))
