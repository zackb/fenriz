#include <cassert>

#include "background.hpp"
#include "status.hpp"

using namespace fenriz::maintenance;

static Source good(size_t n) {
    Source s{State::Ok, 100, {}, {}};
    for (size_t i = 0; i < n; i++)
        s.items.push_back({"id", "name \"quoted\"", "1", "2", "desc", "line\nline", "user", "base", "", true});
    return s;
}

static void round_trip() {
    Status s;
    s.sources[ARCH] = good(2);
    s.sources[AUR] = {State::Error, 50, "offline", {}};
    s.sources[FIRMWARE] = {State::Unavailable, 0, {}, {}};
    s.news.push_back({"Title", "https://example.org", 1234});
    s.firmware_restart_boot = "abc";
    s.restart_boot = "def";
    const Status back = Status::from_json(s.to_json());
    assert(back.sources == s.sources);
    assert(back.news == s.news);
    assert(back.firmware_restart_boot == "abc" && back.restart_boot == "def");
}

static void bad_files() {
    for (const char* text : {"", "nonsense", "[]", "{}", R"({"sources": 3})", R"({"sources": {"arch": 1}})"})
        assert(Status::from_json(text).updates() == 0);
    // Wrong shapes inside a source are skipped, the rest survives.
    const Status s =
        Status::from_json(R"({"sources": {"arch": {"state": "ok", "items": [1, {"name": "a"}]}}, "news": {}})");
    assert(s.updates() == 1);
}

static void failed_check_keeps_items() {
    Status s;
    s.update(ARCH, good(3));
    s.update(ARCH, {State::Error, 0, "offline", {}});
    assert(s.sources[ARCH].state == State::Error);
    assert(s.sources[ARCH].items.size() == 3);
    assert(s.sources[ARCH].checked_at == 100);
    s.update(ARCH, good(0));
    assert(s.sources[ARCH].error.empty() && s.sources[ARCH].items.empty());
}

static void notifies_once() {
    Status none, some, more, restart;
    some.update(ARCH, good(1));
    more.update(ARCH, good(5));
    restart.restart_boot = "a";
    assert(!newly_pending(none, none) && newly_pending(none, some));
    assert(!newly_pending(some, more) && !newly_pending(some, none));
    Status firmware = some;
    firmware.update(FIRMWARE, good(1));
    assert(newly_pending(some, firmware));
    assert(newly_pending(none, restart) && !newly_pending(restart, restart));
    // Needed again, under another boot.
    Status later = restart;
    later.restart_boot = "b";
    assert(newly_pending(restart, later));
}

static void bar() {
    Status s;
    assert(bar_line(s, false) == R"({"status":null})");
    s.update(ARCH, good(2));
    s.update(FLATPAK, good(1));
    assert(bar_line(s, false) == R"({"status":{"text":"3","icon":"software-update-available-symbolic",)"
                                 R"("tooltip":"3 updates available\nArch 2 · Flatpak 1","action":"open"}})");
    s.update(FIRMWARE, good(1));
    assert(bar_line(s, false).find("software-update-urgent-symbolic") != std::string::npos);
    assert(bar_line(s, true).find(R"("text":"","icon":"fenriz-restart-symbolic","tooltip":"Restart required)") !=
           std::string::npos);
}

static void headlines() {
    Status s;
    assert(headline(s, false) == "Not checked yet");
    s.update(ARCH, good(0));
    assert(headline(s, false) == "Everything is up to date");
    s.update(AUR, {State::Error, 0, "offline", {}});
    assert(headline(s, false) == "Some updates could not be checked");
    s.update(ARCH, good(1));
    assert(headline(s, false) == "1 update available");
    s.update(FLATPAK, good(2));
    assert(headline(s, false) == "3 updates available");
    s.update(FIRMWARE, good(1));
    assert(headline(s, false) == "4 updates available");
    s.update(ARCH, good(0));
    s.update(FLATPAK, good(0));
    assert(headline(s, false) == "1 firmware update available");
    assert(headline(s, true) == "Restart required");
}

static void ages() {
    assert(ago(1000, 1000) == "just now" && ago(1000, 900) == "just now");
    assert(ago(0, 60) == "1 minute ago" && ago(0, 59 * 60) == "59 minutes ago");
    assert(ago(0, 3600) == "1 hour ago" && ago(0, 47 * 3600) == "1 day ago");
    assert(ago(0, 48 * 3600) == "2 days ago");

    Status s;
    assert(stale(s, 100000, 0)); // never checked
    s.update(ARCH, good(0));     // checked at 100
    assert(!stale(s, 200, 50));
    assert(stale(s, 200, 150)); // pacman ran since
    assert(stale(s, 100 + 16 * 60, 50));
    assert(stale(s, 50, 20)); // the clock was ahead then
    s.update(AUR, {State::Error, 0, "offline", {}});
    assert(stale(s, 200, 50));
}

int main() {
    ages();
    round_trip();
    bad_files();
    failed_check_keeps_items();
    headlines();
    notifies_once();
    bar();
}
