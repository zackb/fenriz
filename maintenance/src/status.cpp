#include "status.hpp"

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include <algorithm>

namespace fenriz::maintenance {

    namespace {

        constexpr const char* STATES[] = {"unknown", "ok", "unavailable", "error"};

        void put(JsonObject* o, const char* key, const std::string& value) {
            if (!value.empty())
                json_object_set_string_member(o, key, value.c_str());
        }

        std::string str(JsonObject* o, const char* key) {
            return json_object_get_string_member_with_default(o, key, "");
        }

        // The objects in the array at `key`, skipping anything else.
        std::vector<JsonObject*> objects(JsonObject* o, const char* key) {
            std::vector<JsonObject*> out;
            JsonNode* node = json_object_get_member(o, key);
            if (!node || !JSON_NODE_HOLDS_ARRAY(node))
                return out;
            JsonArray* array = json_node_get_array(node);
            for (guint i = 0; i < json_array_get_length(array); i++)
                if (JsonNode* n = json_array_get_element(array, i); JSON_NODE_HOLDS_OBJECT(n))
                    out.push_back(json_node_get_object(n));
            return out;
        }

        std::string plural(size_t n, const char* one, const char* many) {
            return std::to_string(n) + " " + (n == 1 ? one : many);
        }

    } // namespace

    void Status::update(const std::string& id, Source fresh) {
        Source& known = sources[id];
        if (fresh.state == State::Error) {
            known.state = State::Error;
            known.error = std::move(fresh.error);
            return;
        }
        known = std::move(fresh);
    }

    size_t Status::updates() const {
        size_t n = 0;
        for (const auto& [id, source] : sources)
            if (id != FIRMWARE)
                n += source.items.size();
        return n;
    }

    size_t Status::firmware() const {
        const auto it = sources.find(FIRMWARE);
        return it == sources.end() ? 0 : it->second.items.size();
    }

    bool Status::failed() const {
        return std::ranges::any_of(sources, [](const auto& s) { return s.second.state == State::Error; });
    }

    int64_t Status::checked_at() const {
        int64_t oldest = 0;
        for (const auto& [id, source] : sources)
            if (source.checked_at && (!oldest || source.checked_at < oldest))
                oldest = source.checked_at;
        return oldest;
    }

    std::string Status::to_json() const {
        JsonObject* root = json_object_new();
        json_object_set_int_member(root, "version", 1);
        put(root, "firmware_restart_boot", firmware_restart_boot);
        put(root, "restart_boot", restart_boot);

        JsonObject* all = json_object_new();
        for (const auto& [id, source] : sources) {
            JsonObject* o = json_object_new();
            json_object_set_string_member(o, "state", STATES[static_cast<int>(source.state)]);
            json_object_set_int_member(o, "checked_at", source.checked_at);
            put(o, "error", source.error);
            JsonArray* items = json_array_new();
            for (const Item& item : source.items) {
                JsonObject* i = json_object_new();
                put(i, "id", item.id);
                put(i, "name", item.name);
                put(i, "old", item.old_version);
                put(i, "new", item.new_version);
                put(i, "description", item.description);
                put(i, "notes", item.notes);
                put(i, "scope", item.scope);
                put(i, "base", item.base);
                if (item.restart)
                    json_object_set_boolean_member(i, "restart", TRUE);
                json_array_add_object_element(items, i);
            }
            json_object_set_array_member(o, "items", items);
            json_object_set_object_member(all, id.c_str(), o);
        }
        json_object_set_object_member(root, "sources", all);

        JsonArray* list = json_array_new();
        for (const News& n : news) {
            JsonObject* o = json_object_new();
            put(o, "title", n.title);
            put(o, "link", n.link);
            json_object_set_int_member(o, "date", n.date);
            json_array_add_object_element(list, o);
        }
        json_object_set_array_member(root, "news", list);

        JsonNode* node = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(node, root);
        char* data = json_to_string(node, TRUE);
        std::string out = data;
        g_free(data);
        json_node_unref(node);
        return out;
    }

    Status Status::from_json(const std::string& text) {
        Status status;
        JsonNode* node = json_from_string(text.c_str(), nullptr);
        if (!node)
            return status;
        if (JSON_NODE_HOLDS_OBJECT(node)) {
            JsonObject* root = json_node_get_object(node);
            status.firmware_restart_boot = str(root, "firmware_restart_boot");
            status.restart_boot = str(root, "restart_boot");

            JsonNode* all = json_object_get_member(root, "sources");
            JsonObject* sources = all && JSON_NODE_HOLDS_OBJECT(all) ? json_node_get_object(all) : nullptr;
            GList* ids = sources ? json_object_get_members(sources) : nullptr;
            for (GList* l = ids; l; l = l->next) {
                const char* id = static_cast<const char*>(l->data);
                JsonNode* n = json_object_get_member(sources, id);
                if (!JSON_NODE_HOLDS_OBJECT(n))
                    continue;
                JsonObject* o = json_node_get_object(n);
                Source source;
                const std::string state = str(o, "state");
                for (int i = 0; i < static_cast<int>(G_N_ELEMENTS(STATES)); i++)
                    if (state == STATES[i])
                        source.state = static_cast<State>(i);
                source.checked_at = json_object_get_int_member_with_default(o, "checked_at", 0);
                source.error = str(o, "error");
                for (JsonObject* i : objects(o, "items"))
                    source.items.push_back({str(i, "id"),
                                            str(i, "name"),
                                            str(i, "old"),
                                            str(i, "new"),
                                            str(i, "description"),
                                            str(i, "notes"),
                                            str(i, "scope"),
                                            str(i, "base"),
                                            {},
                                            json_object_get_boolean_member_with_default(i, "restart", FALSE) != FALSE});
                status.sources[id] = std::move(source);
            }
            g_list_free(ids);

            for (JsonObject* o : objects(root, "news"))
                status.news.push_back(
                    {str(o, "title"), str(o, "link"), json_object_get_int_member_with_default(o, "date", 0)});
        }
        json_node_unref(node);
        return status;
    }

    std::string Status::path() {
        const char* state = g_getenv("XDG_STATE_HOME");
        const std::string dir = state && *state ? state : std::string(g_get_home_dir()) + "/.local/state";
        return dir + "/fenriz/maintenance.json";
    }

    Status Status::load() {
        char* text = nullptr;
        if (!g_file_get_contents(path().c_str(), &text, nullptr, nullptr))
            return {};
        Status status = from_json(text);
        g_free(text);
        return status;
    }

    bool Status::save() const {
        const std::string file = path();
        char* dir = g_path_get_dirname(file.c_str());
        g_mkdir_with_parents(dir, 0700);
        g_free(dir);
        const std::string text = to_json();
        GError* err = nullptr;
        if (g_file_set_contents(file.c_str(), text.c_str(), static_cast<gssize>(text.size()), &err))
            return true;
        g_warning("status: %s", err->message);
        g_error_free(err);
        return false;
    }

    std::string headline(const Status& status, bool restart_required) {
        if (restart_required)
            return "Restart required";
        if (status.firmware() && !status.updates())
            return plural(status.firmware(), "firmware update available", "firmware updates available");
        if (const size_t n = status.updates() + status.firmware())
            return plural(n, "update available", "updates available");
        if (status.failed())
            return "Some updates could not be checked";
        if (!status.checked_at())
            return "Not checked yet";
        return "Everything is up to date";
    }

    std::string summary(const Status& status) {
        constexpr std::pair<const char*, const char*> NAMES[] = {
            {ARCH, "Arch"}, {AUR, "AUR"}, {FLATPAK, "Flatpak"}, {FIRMWARE, "Firmware"}};
        std::string out;
        if (!status.updates())
            return out;
        for (const auto& [id, name] : NAMES)
            if (const auto it = status.sources.find(id); it != status.sources.end() && !it->second.items.empty())
                out += (out.empty() ? "" : " · ") + std::string(name) + " " + std::to_string(it->second.items.size());
        return out;
    }

    std::string ago(int64_t then, int64_t now) {
        const int64_t minutes = (now - then) / 60;
        if (minutes < 1)
            return "just now";
        if (minutes < 60)
            return plural(static_cast<size_t>(minutes), "minute ago", "minutes ago");
        if (minutes < 24 * 60)
            return plural(static_cast<size_t>(minutes / 60), "hour ago", "hours ago");
        return plural(static_cast<size_t>(minutes / (24 * 60)), "day ago", "days ago");
    }

    bool stale(const Status& status, int64_t now, int64_t packages_changed) {
        constexpr int64_t MAX_AGE = 15 * 60;
        const int64_t checked = status.checked_at();
        // A check from the future was made while the clock was wrong.
        return status.failed() || now - checked > MAX_AGE || checked > now || packages_changed > checked;
    }

} // namespace fenriz::maintenance
