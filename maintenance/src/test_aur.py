#!/usr/bin/env python3
"""AUR updates from a stand-in AUR: real git, real makepkg, installed into the throwaway root of test_upgrade.py."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

from test_upgrade import DRIVER, World, run


class Aur:
    def __init__(self):
        self.world = w = World(tmp=TMP, mount=False)
        self.url = w.dir / "aur"
        self.url.mkdir()
        # What pkexec does for real: the same program as root, here in a namespace where the root is ours.
        self.root = self.script("root", f"echo asked >> {w.dir}/passwords; " + self.inside(f"exec {DRIVER} serve {w.conf}"))
        self.env = dict(
            os.environ,
            XDG_CACHE_HOME=str(w.dir / "cache"),
            PACMAN=str(self.script("pacman", f'exec /usr/bin/pacman --config {w.conf} "$@"')),
            PATH=f"{w.dir / 'bin'}:{os.environ['PATH']}",
            GNUPGHOME=str(w.dir / "gnupg"),
        )
        self.script("gpg", f'echo "$@" >> {w.dir}/gpg; [ "$2" != --list-keys ]')

    def script(self, name, body):
        path = self.world.dir / "bin" / name
        path.parent.mkdir(exist_ok=True)
        path.write_text("#!/bin/sh\n" + body + "\n")
        path.chmod(0o755)
        return path

    def inside(self, command):
        return f"exec unshare -rm sh -c 'mount --rbind /usr {self.world.root}/usr && {command}'"

    def install(self, *packages, options=""):
        files = " ".join(str(p) for p in packages)
        run("sh", "-c", self.inside(f"pacman -U --noconfirm {options} --config {self.world.conf} {files}"))

    def commit(self, name, version, body="", package=""):
        """Publishes a build script, which installs a file that says its version."""
        repo = self.url / f"{name}.git"
        if not repo.exists():
            run("git", "init", "-q", "-b", "master", repo)
        (repo / "PKGBUILD").write_text(
            f"pkgname={name}\npkgver={version}\npkgrel=1\narch=(any)\n{body}\n"
            f'package() {{\n  install -d "$pkgdir/opt"\n  echo $pkgver > "$pkgdir/opt/{name}"\n{package}\n}}\n'
        )
        info = subprocess.run(["makepkg", "--printsrcinfo"], cwd=repo, env=self.env, check=True, capture_output=True, text=True)
        (repo / ".SRCINFO").write_text(info.stdout)
        run("git", "add", "-A", cwd=repo)
        run("git", "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-qm", version, cwd=repo)

    def update(self, *items, answer="1", after_review=lambda: None, root=None):
        args = [a for item in items for a in item]
        process = subprocess.Popen(
            [DRIVER, "aur", self.world.conf, answer, f"file://{self.url}/", root or self.root, *args],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            env=self.env,
        )
        time.sleep(1.5 if after_review.__name__ != "<lambda>" else 0)  # long enough to have fetched
        after_review()
        out, _ = process.communicate("\n", timeout=120)
        return out

    def passwords(self):
        path = self.world.dir / "passwords"
        return len(path.read_text().splitlines()) if path.exists() else 0


def test_update():
    a = Aur()
    w = a.world
    a.install(w.package("app", "1-1"), w.package("app-extra", "1-1"), options="--asdeps")
    a.install(w.package("lib", "1-1"))
    w.publish(w.package("tool", "1-1"))
    run("sh", "-c", a.inside(f"pacman -Sy --config {w.conf}"))
    for version in ("1", "2"):
        a.commit("lib", version)
        # Listed first, but needs the new lib. Wants a tool from the repositories to build.
        a.commit("app", version, f"makedepends=(tool)\ndepends=('lib>={version}')\nvalidpgpkeys=({'A' * 40})")

    def moved():
        a.commit("lib", "3")
        a.commit("app", "3")

    out = a.update(("app", "1-1"), ("lib", "1-1"), after_review=moved)
    assert "changes lib 1 Only the version changed." in out, out
    assert "changes app 0 The build instructions changed." in out and "+depends=('lib>=2')" in out, out
    assert out.splitlines()[-1] == "result 0 ", out
    # What was reviewed, not what the AUR moved on to.
    assert w.version("app") == "2-1" and w.version("lib") == "2-1" and w.read("opt/app") == "2\n", out
    assert w.version("tool") == "1-1" and w.version("app-extra") == "1-1"
    assert a.passwords() == 1
    reasons = {n: "%REASON%\n1" in (w.db / f"local/{n}-{v}/desc").read_text() for n, v in (("app", "2-1"), ("lib", "2-1"), ("tool", "1-1"))}
    assert reasons == {"app": True, "lib": False, "tool": True}, reasons
    assert f"--batch --recv-keys {'A' * 40}" in (w.dir / "gpg").read_text()
    checkout = w.dir / "cache/fenriz/maintenance/aur/app"
    assert sorted(p.name for p in checkout.iterdir()) == [".SRCINFO", ".git", "PKGBUILD"]


def test_unknown_installed_version():
    a = Aur()
    a.install(a.world.package("app", "0.5-1"))
    a.commit("app", "2")
    out = a.update(("app", "0.5-1"))
    assert "changes app 0 The installed version is not on record" in out and "+pkgname=app" in out, out
    assert a.world.version("app") == "2-1"


def test_new_aur_dependency():
    a = Aur()
    a.install(a.world.package("app", "1-1"))
    a.commit("app", "2", "depends=(stranger)")
    out = a.update(("app", "1-1"))
    assert "result 1 app: It now needs stranger, which is not in the Arch repositories" in out, out
    assert a.passwords() == 0 and a.world.version("app") == "1-1"  # no password for what cannot work


def test_one_fails():
    a = Aur()
    w = a.world
    a.install(w.package("bad", "1-1"), w.package("good", "1-1"))
    a.commit("bad", "2", package="  echo broken; false")
    a.commit("good", "2")
    out = a.update(("bad", "1-1"), ("good", "1-1"))
    assert "result 1 bad: It could not be built (A failure occurred in package().)" in out, out
    assert w.version("bad") == "1-1" and w.version("good") == "2-1"


def test_cancel_while_building():
    a = Aur()
    w = a.world
    a.install(w.package("app", "1-1"))
    a.commit("app", "2", package=f"  sleep 31.4159 & echo 'cancel now'; sleep 31.4159")
    start = time.monotonic()
    out = a.update(("app", "1-1"))
    assert out.splitlines()[-1] == "result 2 " and time.monotonic() - start < 15, out
    assert w.version("app") == "1-1" and not w.locked()
    assert subprocess.run(["pgrep", "-fx", "sleep 31.4159"], capture_output=True).returncode == 1


def test_no_password():
    a = Aur()
    a.install(a.world.package("app", "1-1"))
    a.commit("app", "2")
    out = a.update(("app", "1-1"), root=a.script("refuse", "exit 126"))
    assert out.splitlines()[-1] == "result 2 " and "Making package" not in out and a.world.version("app") == "1-1", out


def test_unreachable():
    a = Aur()
    a.install(a.world.package("app", "1-1"))
    out = a.update(("app", "1-1"))
    assert "changes app 0 Could not get the build instructions" in out, out
    assert "result 1 app: Its changes were not reviewed" in out and a.passwords() == 0, out


if __name__ == "__main__":
    if subprocess.run(["unshare", "-rm", "true"], capture_output=True).returncode or not shutil.which("makepkg") or os.geteuid() == 0:
        print("needs user namespaces and makepkg, and not to be root")
        sys.exit(77)
    TMP = tempfile.mkdtemp(prefix="fenriz-aur-")
    failed = 0
    for name, test in list(globals().items()):
        if name.startswith("test_") and (len(sys.argv) < 3 or name in sys.argv[2:]):
            try:
                test()
                print("ok  ", name)
            except Exception as e:
                failed += 1
                print("FAIL", name, "line", e.__traceback__.tb_next.tb_lineno, type(e).__name__, str(e)[:3000])
    # Package files may hold directories their owner cannot write.
    subprocess.run(["chmod", "-R", "u+rwX", TMP], capture_output=True)
    shutil.rmtree(TMP, ignore_errors=True)
    sys.exit(bool(failed))
