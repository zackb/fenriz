#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "icons.hpp"

using namespace fenriz::desktop::icons;
namespace fs = std::filesystem;

int main() {
    char tmpl[] = "/tmp/fenriz-icons-XXXXXX";
    const fs::path dir = g_mkdtemp(tmpl);
    g_setenv("XDG_STATE_HOME", dir.c_str(), TRUE);
    g_setenv("HOME", (dir / "home").c_str(), TRUE);
    g_setenv("XDG_CONFIG_HOME", (dir / "config").c_str(), TRUE); // no user-dirs.dirs, so ~/Desktop
    g_setenv("XDG_DATA_HOME", (dir / "data").c_str(), TRUE);

    // Placement: down the first column, then the next, skipping anything overlapping.
    const Pos a = first_free({}, 1000, 400);
    const Pos b = first_free({a}, 1000, 400);
    assert(b.x == a.x && b.y > a.y);
    std::vector<Pos> taken;
    for (int i = 0; i < 6; i++) {
        const Pos p = first_free(taken, 1000, 400);
        assert(clamp(p, 1000, 400) == p);
        for (const Pos& t : taken)
            assert(!(t == p));
        taken.push_back(p);
    }
    assert(taken.back().x > a.x);
    // An icon dropped off the grid still blocks the cell it covers.
    assert(first_free({{a.x + 30, a.y + 30}}, 1000, 400).x != a.x ||
           first_free({{a.x + 30, a.y + 30}}, 1000, 400).y != a.y);
    // A full or tiny screen falls back instead of looping.
    assert(first_free({a}, 120, 160) == a);
    assert(first_free({}, 10, 10) == a);

    assert((clamp({-5, -5}, 1000, 400) == Pos{0, 0}));
    assert((clamp({50, 60}, 1000, 400) == Pos{50, 60}));
    const Pos far = clamp({5000, 5000}, 1000, 400);
    assert(far.x < 1000 && far.y < 400);
    assert((clamp({5, 5}, 10, 10) == Pos{0, 0}));

    // Snapping: the nearest free cell, always whole on screen.
    assert(snap(b, {}, 1000, 400) == b);
    assert((snap({b.x + 20, b.y - 20}, {}, 1000, 400) == b));
    assert((snap({0, 0}, {}, 1000, 400) == a));
    assert((snap({a.x + 5, a.y + 20}, {a}, 1000, 400) == b));          // occupied
    assert((snap({a.x + 5, a.y}, {{a.x, a.y - 40}}, 1000, 400) != a)); // partly covered
    const Pos edge = snap({5000, 5000}, {}, 1000, 400);
    assert(clamp(edge, 1000, 400) == edge && edge != clamp({5000, 5000}, 1000, 400));
    assert((snap({7, 9}, {a}, 120, 160) == Pos{7, 9})); // no cell left
    assert((snap({7, 9}, {}, 10, 10) == Pos{0, 0}));

    // A group keeps its shape, stopping at the edges as one.
    using Group = std::vector<Pos>;
    const Group group = {{100, 50}, {300, 150}};
    assert((move_group(group, {}, 10, 20, false, 1000, 400) == Group{{110, 70}, {310, 170}}));
    assert((move_group(group, {}, -500, -500, false, 1000, 400) == Group{{0, 0}, {200, 100}}));
    const Group corner = move_group(group, {}, 5000, 5000, false, 1000, 400);
    assert(corner[1] == far && corner[1].x - corner[0].x == 200 && corner[1].y - corner[0].y == 100);
    assert((move_group({{50, 60}}, {}, 5000, 5000, false, 1000, 400) == Group{far}));
    assert((move_group({{0, 0}}, {}, 5, 5, false, 10, 10) == Group{{0, 0}})); // smaller than an icon
    assert(move_group({}, {}, 5, 5, true, 1000, 400).empty());
    // Snapped, no two share a cell and none lands on an icon outside the group.
    const Group snapped = move_group({{20, 50}, {22, 52}, {24, 54}}, {a}, 0, 0, true, 1000, 400);
    for (size_t i = 0; i < snapped.size(); i++) {
        assert(snap(snapped[i], {}, 1000, 400) == snapped[i] && snapped[i] != a);
        for (size_t j = 0; j < i; j++)
            assert(snapped[i] != snapped[j]);
    }

    // Round trip, including names a key file cannot hold as they are.
    assert(load_positions().empty());
    const Positions saved = {{"plain.txt", {1, 2}},
                             {"we [ird]=x # y.txt", {3, 4}},
                             {"café 日.md", {5, 6}},
                             {"a\nb", {7, 8}},
                             {"100%41", {9, 10}}};
    save_positions(saved);
    assert(load_positions() == saved);
    std::ofstream(positions_path()) << "[half]\nx=1\n[ok]\nx=1\ny=2\n";
    assert((load_positions() == Positions{{"ok", {1, 2}}}));

    const fs::path entry = dir / "app.desktop", link = dir / "link.desktop";
    std::ofstream(entry) << "[Desktop Entry]\n";
    fs::create_symlink(entry, link);
    fs::permissions(entry, fs::perms::owner_read | fs::perms::owner_write);
    if (geteuid() != 0) {
        assert(!trusted(entry));
        assert(!trusted(link));
    }
    fs::permissions(entry, fs::perms::owner_exec, fs::perm_options::add);
    assert(trusted(entry));
    assert(trusted(link));
    assert(trusted("/etc/passwd")); // root-owned, not executable
    assert(!trusted(dir));          // a directory named *.desktop
    assert(!trusted(dir / "missing.desktop"));

    // Links into an applications directory launch even when the entry itself would not.
    const fs::path apps = dir / "data/applications", desktop = dir / "home/Desktop";
    fs::create_directories(apps / "sub");
    const fs::path user_app = apps / "user.desktop";
    std::ofstream(user_app) << "[Desktop Entry]\n";
    std::ofstream(dir / "data/evil.desktop") << "[Desktop Entry]\n";
    std::ofstream(dir / "exported.desktop") << "[Desktop Entry]\n";
    fs::create_symlink(dir / "exported.desktop", apps / "flatpak.desktop");

    assert(desktop_dir() == desktop);
    assert(!fs::exists(desktop));
    assert(pin_state(user_app) == Pin::None);
    assert(toggle_pin(user_app) == Pin::Pinned); // creates the directory
    assert(fs::is_symlink(desktop / "user.desktop"));
    assert(trusted(desktop / "user.desktop"));
    assert(toggle_pin(apps / "flatpak.desktop") == Pin::Pinned);
    assert(trusted(desktop / "flatpak.desktop"));
    assert(toggle_pin(user_app) == Pin::None);
    assert(!fs::exists(fs::symlink_status(desktop / "user.desktop")));
    assert(fs::exists(user_app));

    // A pin whose application is gone can still be removed.
    fs::remove(apps / "flatpak.desktop");
    assert(pin_state(apps / "flatpak.desktop") == Pin::Pinned);
    assert(toggle_pin(apps / "flatpak.desktop") == Pin::None);

    // Removing drops an application link but keeps any other file recoverable.
    assert(toggle_pin(user_app) == Pin::Pinned);
    assert(fenriz::desktop::icons::remove(desktop / "user.desktop"));
    assert(pin_state(user_app) == Pin::None && fs::exists(user_app));
    std::ofstream(desktop / "notes.txt") << "keep me";
    assert(fenriz::desktop::icons::remove(desktop / "notes.txt"));
    assert(!fs::exists(desktop / "notes.txt"));
    assert(fs::file_size(dir / "data/Trash/files/notes.txt") == 7);
    assert(!fenriz::desktop::icons::remove(desktop / "missing.txt"));

    // Files and links that are not ours stay.
    std::ofstream(desktop / "user.desktop") << "mine";
    assert(toggle_pin(user_app) == Pin::Taken);
    assert(fs::is_regular_file(desktop / "user.desktop"));
    fs::remove(desktop / "user.desktop");
    fs::create_symlink(apps / "sub/user.desktop", desktop / "user.desktop");
    assert(toggle_pin(user_app) == Pin::Taken);
    assert(fs::is_symlink(desktop / "user.desktop"));

    if (geteuid() != 0) {
        assert(!trusted(user_app));
        fs::create_symlink(dir / "data/evil.desktop", desktop / "outside.desktop");
        assert(!trusted(desktop / "outside.desktop"));
        fs::create_symlink(apps / "../evil.desktop", desktop / "dots.desktop");
        assert(!trusted(desktop / "dots.desktop"));
    }

    fs::remove_all(dir);
    std::puts("icons: ok");
    return 0;
}
