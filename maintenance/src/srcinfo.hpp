#pragma once

#include <string>
#include <vector>

namespace fenriz::maintenance {

    // What an AUR package's .SRCINFO says about building it.
    struct SrcInfo {
        struct Package {
            std::string name;
            std::vector<std::string> depends;
            std::vector<std::string> provides; // and its own name
        };
        std::string version;               // epoch:pkgver-pkgrel
        std::vector<std::string> build;    // dependencies of building and testing it
        std::vector<std::string> pgp_keys; // fingerprints its sources are signed with
        std::vector<Package> packages;
    };

    SrcInfo parse_srcinfo(const std::string& text, const std::string& arch);

    // "name>=1.2" without the version.
    std::string dependency_name(const std::string& dependency);

} // namespace fenriz::maintenance
