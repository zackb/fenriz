#include "srcinfo.hpp"

#include <sstream>

namespace fenriz::maintenance {

    std::string dependency_name(const std::string& dependency) {
        return dependency.substr(0, dependency.find_first_of("<>="));
    }

    SrcInfo parse_srcinfo(const std::string& text, const std::string& arch) {
        SrcInfo info;
        std::string epoch, version, release;
        std::vector<std::string> depends, provides; // of every package that does not set its own
        // A package that names a key at all replaces the shared values, with nothing if it is empty.
        struct Own {
            bool depends = false, provides = false;
        };
        std::vector<Own> own;

        std::istringstream lines(text);
        for (std::string line; std::getline(lines, line);) {
            const size_t start = line.find_first_not_of(" \t");
            const size_t eq = line.find('=');
            if (start == std::string::npos || line[start] == '#' || eq == std::string::npos || eq == start)
                continue;
            std::string key = line.substr(start, line.find_last_not_of(" \t", eq - 1) + 1 - start);
            const size_t from = line.find_first_not_of(" \t", eq + 1);
            const std::string value = from == std::string::npos ? "" : line.substr(from);
            if (key.ends_with("_" + arch))
                key.resize(key.size() - arch.size() - 1);

            if (key == "pkgname") {
                info.packages.push_back({value, {}, {}});
                own.push_back({});
            } else if (key == "depends" || key == "provides") {
                const bool is_depends = key == "depends";
                std::vector<std::string>* list = is_depends ? &depends : &provides;
                if (!info.packages.empty()) {
                    list = is_depends ? &info.packages.back().depends : &info.packages.back().provides;
                    (is_depends ? own.back().depends : own.back().provides) = true;
                }
                if (!value.empty())
                    list->push_back(value);
            } else if (!info.packages.empty() || value.empty())
                continue;
            else if (key == "pkgver")
                version = value;
            else if (key == "pkgrel")
                release = value;
            else if (key == "epoch")
                epoch = value;
            else if (key == "makedepends" || key == "checkdepends")
                info.build.push_back(value);
            else if (key == "validpgpkeys")
                info.pgp_keys.push_back(value);
        }

        info.version = (epoch.empty() || epoch == "0" ? "" : epoch + ":") + version + "-" + release;
        info.build.insert(info.build.end(), depends.begin(), depends.end());
        for (size_t i = 0; i < info.packages.size(); i++) {
            SrcInfo::Package& p = info.packages[i];
            if (!own[i].depends)
                p.depends = depends;
            if (!own[i].provides)
                p.provides = provides;
            p.provides.push_back(p.name);
        }
        return info;
    }

} // namespace fenriz::maintenance
