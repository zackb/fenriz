#include "aur.hpp"

#include <json-glib/json-glib.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>

#include "check.hpp"
#include "http.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    bool is_package_name(const std::string& name) {
        return !name.empty() && name[0] != '-' && name[0] != '.' &&
               std::ranges::all_of(name, [](unsigned char c) { return g_ascii_isalnum(c) || strchr("@._+-", c); });
    }

    std::map<std::string, Item> parse_aur_info(const std::string& json) {
        JsonNode* node = json_from_string(json.c_str(), nullptr);
        JsonObject* root = node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : nullptr;
        JsonNode* results = root ? json_object_get_member(root, "results") : nullptr;
        const std::string error = root ? json_object_get_string_member_with_default(root, "error", "") : "";
        if (!results || !JSON_NODE_HOLDS_ARRAY(results) || !error.empty()) {
            if (node)
                json_node_unref(node);
            throw std::runtime_error("The AUR sent an unexpected reply" + (error.empty() ? "" : ": " + error));
        }

        std::map<std::string, Item> out;
        JsonArray* array = json_node_get_array(results);
        for (guint i = 0; i < json_array_get_length(array); i++) {
            JsonNode* n = json_array_get_element(array, i);
            if (!JSON_NODE_HOLDS_OBJECT(n))
                continue;
            JsonObject* o = json_node_get_object(n);
            Item item;
            item.id = item.name = json_object_get_string_member_with_default(o, "Name", "");
            item.new_version = json_object_get_string_member_with_default(o, "Version", "");
            item.description = json_object_get_string_member_with_default(o, "Description", "");
            item.base = json_object_get_string_member_with_default(o, "PackageBase", item.name.c_str());
            if (!item.name.empty() && !item.new_version.empty() && is_package_name(item.base))
                out[item.name] = std::move(item);
        }
        json_node_unref(node);
        return out;
    }

    std::vector<Item> check_aur() {
        const PacmanConfig config = PacmanConfig::load();
        const Alpm alpm(config, config.db_path);

        // Installed, but in no repository.
        std::vector<alpm_pkg_t*> foreign;
        for (alpm_list_t* i = alpm_db_get_pkgcache(alpm.local()); i; i = i->next) {
            auto* pkg = static_cast<alpm_pkg_t*>(i->data);
            bool found = false;
            for (alpm_list_t* db = alpm.repos(); db && !found; db = db->next)
                found = alpm_db_get_pkg(static_cast<alpm_db_t*>(db->data), alpm_pkg_get_name(pkg));
            if (!found && !alpm_pkg_should_ignore(alpm.get(), pkg))
                foreign.push_back(pkg);
        }

        constexpr size_t BATCH = 150; // yay's request size
        std::vector<Item> items;
        for (size_t start = 0; start < foreign.size(); start += BATCH) {
            const size_t end = std::min(start + BATCH, foreign.size());
            std::string form;
            for (size_t i = start; i < end; i++) {
                char* name = g_uri_escape_string(alpm_pkg_get_name(foreign[i]), nullptr, FALSE);
                form += (form.empty() ? "arg[]=" : "&arg[]=") + std::string(name);
                g_free(name);
            }
            auto info = parse_aur_info(http_fetch("https://aur.archlinux.org/rpc/v5/info", form));
            for (size_t i = start; i < end; i++) {
                const auto it = info.find(alpm_pkg_get_name(foreign[i]));
                const char* installed = alpm_pkg_get_version(foreign[i]);
                if (it == info.end() || alpm_pkg_vercmp(it->second.new_version.c_str(), installed) <= 0)
                    continue;
                it->second.old_version = installed;
                items.push_back(std::move(it->second));
            }
        }
        return items;
    }

} // namespace fenriz::maintenance
