#include <algorithm>
#include <cassert>
#include <cstring>
#include <stdexcept>

#include "aur.hpp"
#include "aur_build.hpp"
#include "firmware.hpp"
#include "flatpak.hpp"
#include "news.hpp"
#include "pacman.hpp"
#include "srcinfo.hpp"
#include "system.hpp"

using namespace fenriz::maintenance;

template <typename F> static bool throws(F f) {
    try {
        f();
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

static void pacman_conf() {
    const PacmanConfig c = PacmanConfig::parse("[options]\n"
                                               "DBPath = /db/\n"
                                               "CheckSpace\n"
                                               "IgnorePkg = linux\n"
                                               "IgnorePkg = mesa\n"
                                               "ParallelDownloads = 5\n"
                                               "SigLevel = PackageRequired\n"
                                               "SigLevel = PackageTrustedOnly\n"
                                               "SigLevel = DatabaseOptional\n"
                                               "SigLevel = DatabaseTrustedOnly\n"
                                               "[core]\n"
                                               "Usage = All\n"
                                               "Server = https://a/core\n"
                                               "Server = https://b/core?x = y\n"
                                               "[mine]\n"
                                               "SigLevel = PackageOptional\n"
                                               "SigLevel = PackageTrustAll\n"
                                               "SigLevel = DatabaseNever\n"
                                               "Usage = Sync\n"
                                               "Usage = Search\n");
    assert(c.db_path == "/db/" && c.root == "/");
    const PacmanConfig bare = PacmanConfig::parse("[options]\nRootDir = /mnt\nDBPath = /db\n");
    assert(bare.db_path == "/db/" && bare.root == "/mnt/");
    assert((c.ignore_pkgs == std::vector<std::string>{"linux", "mesa"}));
    assert(c.parallel_downloads == 5);
    assert(c.check_space && !c.use_syslog && c.unsupported.empty());
    assert((PacmanConfig::parse("[options]\nColor\nXferCommand = x\nNovel\n").unsupported ==
            std::vector<std::string>{"XferCommand", "Novel"}));
    assert(c.siglevel == (ALPM_SIG_PACKAGE | ALPM_SIG_DATABASE | ALPM_SIG_DATABASE_OPTIONAL));
    assert(c.repos.size() == 2);
    assert(c.repos[0].siglevel == ALPM_SIG_USE_DEFAULT && c.repos[0].usage == ALPM_DB_USAGE_ALL);
    assert(c.repos[0].servers.size() == 2 && c.repos[0].servers[1] == "https://b/core?x = y");
    assert(c.repos[1].siglevel ==
           (ALPM_SIG_PACKAGE | ALPM_SIG_PACKAGE_OPTIONAL | ALPM_SIG_PACKAGE_MARGINAL_OK | ALPM_SIG_PACKAGE_UNKNOWN_OK));
    assert(c.repos[1].usage == (ALPM_DB_USAGE_SYNC | ALPM_DB_USAGE_SEARCH));
}

static void aur_info() {
    const auto info = parse_aur_info(
        R"({"resultcount":2,"results":[{"Name":"yay","Version":"13.1.0-1","Description":null},{"Name":"x"},7]})");
    assert(info.size() == 1 && info.at("yay").new_version == "13.1.0-1");
    assert(parse_aur_info(R"({"results":[]})").empty());
    assert(throws([] { parse_aur_info("<html>"); }));
    assert(throws([] { parse_aur_info(R"({"error":"Too many","results":[]})"); }));
}

static void srcinfo() {
    const SrcInfo i = parse_srcinfo("pkgbase = b\n\tpkgver = 1.2\n\tpkgrel = 3\n\tepoch = 2\n\tmakedepends = go\n"
                                    "\tcheckdepends_x86_64 = bats\n\tcheckdepends_aarch64 = nope\n"
                                    "\tdepends = glibc>=2.1\n\tvalidpgpkeys = AB\n\n"
                                    "pkgname = b\n\tprovides = c=1\n\n"
                                    "pkgname = b-doc\n\tdepends = \n",
                                    "x86_64");
    assert(i.version == "2:1.2-3" && i.pgp_keys.size() == 1);
    assert((i.build == std::vector<std::string>{"go", "bats", "glibc>=2.1"}));
    assert(i.packages.size() == 2);
    assert((i.packages[0].depends == std::vector<std::string>{"glibc>=2.1"}));
    assert((i.packages[0].provides == std::vector<std::string>{"c=1", "b"}));
    assert(i.packages[1].depends.empty());
    assert(dependency_name("glibc>=2.1") == "glibc" && dependency_name("a") == "a");
    assert(is_package_name("gtk4-layer-shell+x@1._") && !is_package_name("../x") && !is_package_name("-x") &&
           !is_package_name(""));
}

static void routine_changes() {
    const std::string head =
        "diff --git a/PKGBUILD b/PKGBUILD\nindex 1..2 100644\n--- a/PKGBUILD\n+++ b/PKGBUILD\n@@ -1 +1 @@\n";
    const std::string sum(64, 'a');
    assert(is_routine(head + " pkgname=x\n-pkgver=1.0\n+pkgver=1.1\n-pkgrel=2\n+pkgrel=1\n"));
    assert(is_routine(head + "-sha256sums=('" + sum + "'\n+sha256sums_x86_64=('" + sum + "')\n+  '" + sum + "')\n"));
    assert(!is_routine(head + "+pkgver=$(curl evil)\n"));
    assert(!is_routine(head + "+pkgver=1; curl evil\n"));
    assert(!is_routine(head + "+sha256sums=('SKIP')\n"));
    assert(!is_routine(head + "+sha256sums=('" + sum + "') curl\n"));
    assert(!is_routine(head + "+source=(x)\n"));
    // Takes no time to see through.
    assert(!is_routine(head + "+" + std::string(1500, 'a') + "!\n"));
    assert(!is_routine(head + "+  '" + std::string(1500, 'a') + "'!\n"));
    // Lines that look like the file header are changes too.
    assert(!is_routine(head + "--- evil\n") && !is_routine(head + "+++ evil\n"));
    assert(!is_routine("diff --git a/x.install b/x.install\nindex 1..2\n"));
    assert(!is_routine("diff --git a/PKGBUILD b/PKGBUILD\nnew file mode 100644\n"));
}

static void appstream() {
    const char* xml = R"(<?xml version="1.0"?><components>
        <component><id>a</id><releases><release version="2.1"/><release version="2.0"/></releases>
          <bundle type="flatpak" runtime="r">app/a/x86_64/stable</bundle></component>
        <component><id>b</id><releases><release version="9"/></releases>
          <bundle type="flatpak">app/b/x86_64/stable</bundle></component>
        <component><id>c</id><bundle type="flatpak">app/c/x86_64/stable</bundle></component></components>)";
    std::map<std::string, std::string> versions = {{"app/a/x86_64/stable", ""}, {"app/c/x86_64/stable", ""}};
    parse_appstream(xml, strlen(xml), versions);
    assert(versions.size() == 2);
    assert(versions["app/a/x86_64/stable"] == "2.1");
    assert(versions["app/c/x86_64/stable"].empty());
}

static void news() {
    const auto items = parse_news(R"(<rss><channel><title>Feed</title><link>x</link>
        <item><title>A &amp; B</title><link>https://a</link><description>&lt;p&gt;</description>
          <pubDate>Tue, 08 Dec 2026 15:42:33 +0000</pubDate></item></channel></rss>)");
    assert(items.size() == 1);
    assert(items[0].title == "A & B" && items[0].link == "https://a" && items[0].date == 1796744553);
    assert(throws([] { parse_news("<rss><item></rss>"); }));

    assert(last_upgrade("") == 0);
    assert(last_upgrade("starting full system upgrade") == 0);
    assert(last_upgrade("[2026-12-08T07:00:00-0800] [PACMAN] starting full system upgrade\n"
                        "[2026-12-08T07:42:33-0800] [PACMAN] starting full system upgrade\n"
                        "[2026-12-09T07:42:33-0800] [ALPM] upgraded x\n"
                        "[2026-12-09T07:42:34-0800] [ALPM] transaction completed\n"
                        // Called off, and something else installed later.
                        "[2026-12-10T07:00:00-0800] [PACMAN] Running 'pacman -Syu'\n"
                        "[2026-12-10T07:00:01-0800] [PACMAN] starting full system upgrade\n"
                        "[2026-12-11T07:00:00-0800] [PACMAN] Running 'pacman -S y'\n"
                        "[2026-12-11T07:00:01-0800] [ALPM] transaction completed\n") == 1796744553);
}

static void release_notes() {
    assert(plain_text("<p>Fixes &amp;lt; &lt;b&gt;</p><ul><li>One</li><li>Two</li></ul>") ==
           "Fixes &lt; <b>\n• One\n• Two");
    assert(plain_text("plain <broken") == "plain");
}

static void flash_progress() {
    FlashProgress p;
    const auto is = [](double a, double b) { return a > b - 1e-9 && a < b + 1e-9; };
    assert(is(p.at(true, ~0u), 0));
    assert(is(p.at(true, 100), 0.1));
    assert(is(p.at(false, 100), 0.1)); // left over from the download
    assert(is(p.at(false, 0), 0.1));
    assert(is(p.at(false, 50), 0.55));
    assert(is(p.at(false, 100), 1));
}

static void package_cache() {
    const std::vector<std::string> files = {"a-b-1.9-1-x86_64.pkg.tar.zst",
                                            "a-b-1.10-1-x86_64.pkg.tar.zst",
                                            "a-b-1.10-1-x86_64.pkg.tar.zst.sig",
                                            "a-b-1:0.1-1-x86_64.pkg.tar.zst",
                                            "a-2-1-any.pkg.tar.xz",
                                            "download-x.part",
                                            "x.pkg.tar.zst",
                                            "-.pkg.tar.zst"};
    const auto old = [&files](const std::map<std::string, std::string>& installed) {
        auto out = superseded(files, installed);
        std::ranges::sort(out);
        return out;
    };
    const std::string newest = "a-b-1:0.1-1-x86_64.pkg.tar.zst", previous = "a-b-1.10-1-x86_64.pkg.tar.zst",
                      oldest = "a-b-1.9-1-x86_64.pkg.tar.zst", other = "a-2-1-any.pkg.tar.xz";
    assert((old({{"a", "2-1"}, {"a-b", "1:0.1-1"}}) == std::vector{oldest}));
    // An installed version stays, however old.
    assert(old({{"a", "2-1"}, {"a-b", "1.9-1"}}).empty());
    // Nothing stays of what is not installed.
    assert((old({{"a-b", "1:0.1-1"}}) == std::vector{other, oldest}));
    assert(old({}).size() == 4);
}

int main() {
    pacman_conf();
    aur_info();
    appstream();
    news();
    release_notes();
    package_cache();
    flash_progress();
    srcinfo();
    routine_changes();
}
