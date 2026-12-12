#include "check.hpp"

#include <glib.h>

#include <future>
#include <stdexcept>

#include "lock.hpp"
#include "system.hpp"

namespace fenriz::maintenance {

    namespace {

        template <typename Check> Source run(const char* id, Check check) {
            Source source;
            try {
                source.items = check();
                source.state = State::Ok;
                source.checked_at = g_get_real_time() / G_USEC_PER_SEC;
            } catch (const Unavailable&) {
                source.state = State::Unavailable;
            } catch (const std::exception& e) {
                g_warning("%s: %s", id, e.what());
                source.state = State::Error;
                source.error = e.what();
            }
            return source;
        }

        // Call with the lock held.
        Status check() {
            bool restart_pending = false;
            auto flatpak = std::async(std::launch::async, [] { return run(FLATPAK, check_flatpak); });
            auto firmware = std::async(std::launch::async, [&restart_pending] {
                return run(FIRMWARE, [&restart_pending] {
                    Firmware f = check_firmware();
                    restart_pending = f.restart_pending;
                    return f.items;
                });
            });
            auto news = std::async(std::launch::async, check_news);
            // One after the other: libalpm touches process-wide state such as the umask.
            Source arch = run(ARCH, check_arch);
            Source aur = run(AUR, check_aur);

            Status status = Status::load();
            status.update(ARCH, std::move(arch));
            status.update(AUR, std::move(aur));
            status.update(FLATPAK, flatpak.get());
            status.update(FIRMWARE, firmware.get());
            if (status.sources[FIRMWARE].state != State::Error)
                status.firmware_restart_boot = restart_pending ? boot_id() : "";
            try {
                status.news = news.get();
            } catch (const std::exception& e) { // missing news is not worth a warning in the window
                g_warning("news: %s", e.what());
            }
            status.restart_boot = restart_required(status) ? boot_id() : "";
            status.save();
            return status;
        }

    } // namespace

    Status check_all() {
        const Lock lock;
        return check();
    }

    Refresh refresh_if_stale() {
        const Lock lock;
        Refresh r;
        r.before = Status::load();
        r.after = stale(r.before, g_get_real_time() / G_USEC_PER_SEC, packages_changed()) ? check() : r.before;
        return r;
    }

} // namespace fenriz::maintenance
