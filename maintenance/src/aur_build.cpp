#include "aur_build.hpp"

#include <glib/gstdio.h>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>

#include "aur.hpp"
#include "process.hpp"
#include "srcinfo.hpp"

namespace fenriz::maintenance {

    namespace fs = std::filesystem;

    namespace {

        constexpr const char* BRANCH = "origin/master";                                // the only one the AUR accepts
        constexpr const char* EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"; // git's name for no files

        std::string checkout_dir(const std::string& base) {
            const std::string dir = cache_dir() + "/aur";
            g_mkdir_with_parents(dir.c_str(), 0700);
            return dir + "/" + base;
        }

        // Throws with what git printed last.
        std::string git(const std::string& dir, std::vector<std::string> args) {
            std::vector<std::string> argv = {
                "git", "-c", "core.hooksPath=/dev/null", "-c", "http.lowSpeedLimit=1000", "-c", "http.lowSpeedTime=20"};
            argv.insert(argv.end(), args.begin(), args.end());
            std::string out, last;
            const int status = run_command({argv, dir, {{"GIT_TERMINAL_PROMPT", "0"}, {"LC_ALL", "C.UTF-8"}}},
                                           [&](const std::string& line) {
                                               out += line + "\n";
                                               last = line;
                                           });
            if (status != 0)
                throw std::runtime_error(last.empty() ? "git failed" : last);
            return out;
        }

        // Gets or refreshes the build scripts.
        void fetch(const std::string& base, const std::string& url) {
            const std::string dir = checkout_dir(base);
            if (fs::exists(dir + "/.git")) {
                git(dir, {"fetch", "--quiet", "origin"});
                return;
            }
            // Moved into place once complete, so that an interrupted one is not taken for the real thing.
            const std::string part = dir + ".part";
            fs::remove_all(part);
            git("", {"clone", "--quiet", "--no-checkout", "--", url + base + ".git", part});
            fs::rename(part, dir);
        }

        std::string arch() {
            const PacmanConfig config = PacmanConfig::load();
            return config.architectures.empty() ? "x86_64" : config.architectures.front();
        }

        std::string version_at(const std::string& dir, const std::string& commit) {
            try {
                return parse_srcinfo(git(dir, {"show", commit + ":.SRCINFO"}), "").version;
            } catch (const std::runtime_error&) { // the first commits of old packages may lack the file
                return {};
            }
        }

        // The newest commit that built `version`, or nothing.
        std::string find_version(const std::string& dir, const std::string& version) {
            std::istringstream commits(git(dir, {"log", "--format=%H", "--max-count=100", BRANCH, "--", ".SRCINFO"}));
            for (std::string commit; std::getline(commits, commit);)
                if (version_at(dir, commit) == version)
                    return commit;
            return {};
        }

        Changes changes_of(const Item& item, const std::string& url) {
            Changes c;
            fetch(item.base, url);
            const std::string dir = checkout_dir(item.base);
            std::string commit = git(dir, {"rev-parse", "--verify", BRANCH});
            commit.resize(commit.find_last_not_of('\n') + 1);
            const std::string installed = find_version(dir, item.old_version);
            c.diff = git(dir,
                         {"diff",
                          "--no-ext-diff",
                          "--no-textconv",
                          "--no-color",
                          installed.empty() ? EMPTY_TREE : installed,
                          commit,
                          "--",
                          ".",
                          ":(exclude).SRCINFO"});
            c.routine = !installed.empty() && is_routine(c.diff);
            c.summary = installed.empty() ? "The installed version is not on record, so this is everything it runs."
                        : c.routine       ? "Only the version changed."
                                          : "The build instructions changed.";
            c.commit = commit;
            return c;
        }

        struct Build {
            std::string base, commit, dir;
            std::vector<std::string> names; // the packages to update
            SrcInfo info;
        };

        // What a build still needs, seen from what is installed right now.
        struct Needs {
            std::vector<std::string> repo; // dependencies the repositories have
            std::set<std::string> first;   // bases among `pending` that have to be installed before it
        };

        Needs needs_of(const Build& build, const std::vector<Build>& pending, const PacmanConfig& config) {
            const Alpm alpm(config, config.db_path);
            std::vector<std::string> wanted = build.info.build;
            for (const SrcInfo::Package& p : build.info.packages)
                if (alpm_db_get_pkg(alpm.local(), p.name.c_str()))
                    wanted.insert(wanted.end(), p.depends.begin(), p.depends.end());

            Needs needs;
            for (const std::string& dependency : wanted) {
                if (alpm_find_satisfier(alpm_db_get_pkgcache(alpm.local()), dependency.c_str()))
                    continue;
                const std::string name = dependency_name(dependency);
                const auto offers = [&name](const Build& b) {
                    return std::ranges::any_of(b.info.packages, [&name](const SrcInfo::Package& p) {
                        return std::ranges::any_of(
                            p.provides, [&name](const std::string& s) { return dependency_name(s) == name; });
                    });
                };
                if (offers(build)) // a split package that needs its sibling
                    continue;
                if (const auto it = std::ranges::find_if(pending, offers); it != pending.end())
                    needs.first.insert(it->base);
                else if (alpm_find_dbs_satisfier(alpm.get(), alpm.repos(), dependency.c_str()))
                    needs.repo.push_back(dependency);
                else
                    throw std::runtime_error("It now needs " + dependency +
                                             ", which is not in the Arch repositories. Install that yourself first");
            }
            return needs;
        }

        // The reviewed build script names these keys, and a key is imported by its full fingerprint, so nothing is
        // trusted that was not trusted already.
        void import_keys(const Build& build, Observer& observer, GCancellable* token) {
            for (const std::string& key : build.info.pgp_keys) {
                if (key.size() != 40 || !std::ranges::all_of(key, [](char c) { return g_ascii_isxdigit(c); }))
                    continue;
                if (run_command({{"gpg", "--batch", "--list-keys", key}}, [](const std::string&) {}, token) == 0)
                    continue;
                observer.log("getting the signing key " + key);
                run_command(
                    {{"gpg", "--batch", "--recv-keys", key}},
                    [&observer](const std::string& line) { observer.log(line); },
                    token);
            }
        }

        // Builds and returns the files to install.
        std::vector<std::string>
            make_packages(const Build& build, const PacmanConfig& config, Observer& observer, GCancellable* token) {
            git(build.dir, {"checkout", "--quiet", "--force", "--detach", build.commit});
            const std::string out = build.dir + "/.fenriz-packages";
            fs::remove_all(out);
            fs::create_directory(out);

            std::string error;
            const int status = run_command(
                {{"makepkg", "--force", "--cleanbuild", "--noconfirm", "--noprogressbar", "--nocolor"},
                 build.dir,
                 {{"PKGDEST", out}}},
                [&](const std::string& line) {
                    observer.log(line);
                    if (const size_t at = line.find("ERROR: "); at != std::string::npos && error.empty())
                        error = line.substr(at + 7);
                },
                token);
            if (g_cancellable_is_cancelled(token))
                throw Stopped{};
            if (status != 0)
                throw std::runtime_error("It could not be built" + (error.empty() ? "" : " (" + error + ")") +
                                         ". The old version stays installed. This is usually a problem with the "
                                         "package, and Details has the rest");

            const Alpm alpm(config, config.db_path);
            std::vector<std::string> files;
            for (const auto& entry : fs::directory_iterator(out)) {
                const std::string file = entry.path();
                alpm_pkg_t* pkg = nullptr;
                if (file.find(".pkg.tar") == std::string::npos || file.ends_with(".sig") ||
                    alpm_pkg_load(alpm.get(), file.c_str(), FALSE, 0, &pkg) < 0)
                    continue;
                // It may build more than is installed. Debug packages are only kept up if they were there.
                if (alpm_db_get_pkg(alpm.local(), alpm_pkg_get_name(pkg)))
                    files.push_back(file);
                alpm_pkg_free(pkg);
            }
            if (files.empty())
                throw std::runtime_error("Building it made none of the installed packages");
            return files;
        }

        void build_and_install(const Build& build,
                               const std::vector<std::string>& dependencies,
                               const PacmanConfig& config,
                               RootSession& root,
                               Observer& observer,
                               GCancellable* token) {
            constexpr double NEEDS = 0.1, BUILT = 0.9;
            if (!dependencies.empty()) {
                Slice slice(observer, 0, NEEDS);
                root.install_dependencies(dependencies, slice, token);
                observer.stoppable(token);
            }
            observer.progress(NEEDS, "Building " + build.base + ". This can take a while");
            import_keys(build, observer, token);
            const std::vector<std::string> files = make_packages(build, config, observer, token);
            Slice slice(observer, BUILT, 1 - BUILT);
            root.install_files(files, slice, token);
            observer.stoppable(token);
            // Sources can be large, and the next update needs others.
            git(build.dir, {"clean", "-dffxq"});
        }

    } // namespace

    bool is_routine(const std::string& diff) {
        static const std::regex version(R"(\s*(pkgver|pkgrel|epoch)=['"]?[A-Za-z0-9._+~]+['"]?\s*)");
        static const std::regex checksum(
            R"(\s*((sha224|sha256|sha384|sha512|b2)sums(_[a-z0-9_]+)?=\()?(\s*['"]?[0-9a-fA-F]{56,128}['"]?)*\s*\)?\s*)");
        std::istringstream lines(diff);
        bool header = true;
        for (std::string line; std::getline(lines, line);) {
            if (line.starts_with("diff --git ")) {
                if (line != "diff --git a/PKGBUILD b/PKGBUILD")
                    return false;
                header = true;
            } else if (line.starts_with("@@"))
                header = false;
            else if (header) {
                if (!line.starts_with("index ") && !line.starts_with("--- ") && !line.starts_with("+++ "))
                    return false; // created, deleted, renamed or a new mode
            } else if (line.starts_with("+") || line.starts_with("-")) {
                const std::string text = line.substr(1);
                if (text.size() > 2000 || (!std::regex_match(text, version) && !std::regex_match(text, checksum)))
                    return false;
            }
        }
        return true;
    }

    std::map<std::string, Changes> aur_changes(const std::vector<Item>& items, const std::string& url) {
        std::map<std::string, Changes> out;
        for (const Item& item : items) {
            if (out.contains(item.base))
                continue;
            try {
                if (!is_package_name(item.base))
                    throw std::runtime_error("unknown package base");
                out[item.base] = changes_of(item, url);
            } catch (const std::exception& e) {
                g_warning("aur: %s: %s", item.base.c_str(), e.what());
                out[item.base].summary = std::string("Could not get the build instructions: ") + e.what();
            }
        }
        return out;
    }

    void apply_aur(const std::vector<Item>& items, const PacmanConfig& config, RootSession& root, Observer& observer) {
        observer.progress(0, "Preparing AUR updates");
        g_autoptr(GCancellable) token = g_cancellable_new();
        std::string failures;
        const auto fail = [&](const std::string& base, const std::string& what) {
            observer.log(base + ": " + what);
            failures += (failures.empty() ? "" : "\n") + base + ": " + what;
        };

        std::vector<Build> pending;
        const std::string machine = arch();
        for (const Item& item : items) {
            if (const auto it = std::ranges::find(pending, item.base, &Build::base); it != pending.end()) {
                it->names.push_back(item.name);
                continue;
            }
            if (item.commit.empty() || !is_package_name(item.base)) {
                fail(item.name, "Its changes were not reviewed");
                continue;
            }
            try {
                Build b{item.base, item.commit, checkout_dir(item.base), {item.name}, {}};
                b.info = parse_srcinfo(git(b.dir, {"show", b.commit + ":.SRCINFO"}), machine);
                pending.push_back(std::move(b));
            } catch (const std::exception& e) {
                fail(item.base, e.what());
            }
        }
        // What cannot work is better known before the password is asked for.
        std::set<std::string> hopeless;
        for (const Build& b : pending)
            try {
                needs_of(b, pending, config);
            } catch (const std::exception& e) {
                fail(b.base, e.what());
                hopeless.insert(b.base);
            }
        std::erase_if(pending, [&hopeless](const Build& b) { return hopeless.contains(b.base); });

        const size_t count = pending.size();
        if (count)
            root.open(observer, token);
        observer.stoppable(token);
        size_t declined = 0;
        for (size_t done = 0; !pending.empty(); done++) {
            if (g_cancellable_is_cancelled(token))
                throw Stopped{};
            // The first that waits for no other. If they all wait for each other, any order is as good.
            size_t next = 0;
            std::optional<Needs> needs;
            std::string problem;
            for (size_t i = 0; i < pending.size() && !needs; i++) {
                try {
                    Needs n = needs_of(pending[i], pending, config);
                    if (!n.first.empty() && i + 1 < pending.size())
                        continue;
                    next = n.first.empty() ? i : 0;
                    needs = std::move(n);
                } catch (const std::exception& e) {
                    next = i;
                    problem = e.what();
                    break;
                }
            }
            const Build build = std::move(pending[next]);
            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(next));
            if (!needs) {
                fail(build.base, problem);
                continue;
            }
            Slice slice(observer, static_cast<double>(done) / count, 1.0 / count);
            try {
                build_and_install(build, needs->repo, config, root, slice, token);
            } catch (const Declined&) {
                declined++;
                observer.follow_up(build.base + " was not updated.");
            } catch (const std::exception& e) {
                fail(build.base, e.what());
            }
        }
        if (!failures.empty())
            throw std::runtime_error(failures);
        if (declined && declined == count)
            throw Declined{};
    }

} // namespace fenriz::maintenance
