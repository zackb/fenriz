#include "http.hpp"

#include <libsoup/soup.h>

#include <stdexcept>

namespace fenriz::maintenance {

    std::string http_fetch(const char* url, const std::string& form) {
        // The AUR serves a bot check instead of its API to clients that do not name themselves.
        SoupSession* session =
            soup_session_new_with_options("timeout", 20, "user-agent", "maintenance-client/1.0", nullptr);
        SoupMessage* message = soup_message_new(form.empty() ? "GET" : "POST", url);
        if (!form.empty()) {
            GBytes* body = g_bytes_new(form.data(), form.size());
            soup_message_set_request_body_from_bytes(message, "application/x-www-form-urlencoded", body);
            g_bytes_unref(body);
        }

        GError* err = nullptr;
        GBytes* reply = soup_session_send_and_read(session, message, nullptr, &err);
        const guint code = soup_message_get_status(message);
        std::string out;
        if (reply) {
            gsize size = 0;
            const char* data = static_cast<const char*>(g_bytes_get_data(reply, &size));
            if (data)
                out.assign(data, size);
            g_bytes_unref(reply);
        }
        g_object_unref(message);
        g_object_unref(session);

        if (err) {
            const std::string what = err->message;
            g_error_free(err);
            throw std::runtime_error(what);
        }
        if (code != SOUP_STATUS_OK)
            throw std::runtime_error("The server answered " + std::to_string(code));
        return out;
    }

} // namespace fenriz::maintenance
