#include "news.hpp"

#include <libsoup/soup.h>

#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "check.hpp"
#include "http.hpp"
#include "pacman.hpp"

namespace fenriz::maintenance {

    namespace {

        struct Feed {
            std::vector<News> news;
            std::string element, date;
            bool in_item = false;
        };

        void start(GMarkupParseContext*, const char* element, const char**, const char**, gpointer data, GError**) {
            auto* feed = static_cast<Feed*>(data);
            feed->element = element;
            if (feed->element == "item") {
                feed->in_item = true;
                feed->news.emplace_back();
                feed->date.clear();
            }
        }

        void text(GMarkupParseContext*, const char* text, gsize size, gpointer data, GError**) {
            auto* feed = static_cast<Feed*>(data);
            if (!feed->in_item)
                return;
            if (feed->element == "title")
                feed->news.back().title.append(text, size);
            else if (feed->element == "link")
                feed->news.back().link.append(text, size);
            else if (feed->element == "pubDate")
                feed->date.append(text, size);
        }

        void end(GMarkupParseContext*, const char* element, gpointer data, GError**) {
            auto* feed = static_cast<Feed*>(data);
            feed->element.clear();
            if (!g_str_equal(element, "item"))
                return;
            feed->in_item = false;
            if (GDateTime* when = soup_date_time_new_from_http_string(feed->date.c_str())) {
                feed->news.back().date = g_date_time_to_unix(when);
                g_date_time_unref(when);
            }
        }

    } // namespace

    std::vector<News> parse_news(const std::string& rss) {
        static constexpr GMarkupParser parser = {start, end, text, nullptr, nullptr};
        Feed feed;
        GMarkupParseContext* context =
            g_markup_parse_context_new(&parser, static_cast<GMarkupParseFlags>(0), &feed, nullptr);
        const bool ok = g_markup_parse_context_parse(context, rss.data(), static_cast<gssize>(rss.size()), nullptr);
        g_markup_parse_context_free(context);
        if (!ok)
            throw std::runtime_error("The news feed is malformed");
        return feed.news;
    }

    int64_t last_upgrade(const std::string& log) {
        std::string_view started, completed;
        for (size_t at = 0; at < log.size();) {
            const size_t end = std::min(log.find('\n', at), log.size());
            const std::string_view line = std::string_view(log).substr(at, end - at);
            at = end + 1;
            if (line.ends_with("starting full system upgrade"))
                started = line;
            else if (line.find("[PACMAN] Running '") != std::string_view::npos)
                started = {}; // the one before was called off
            else if (line.ends_with("[ALPM] transaction completed") && !started.empty())
                completed = std::exchange(started, {});
        }
        const size_t close = completed.find(']');
        if (!completed.starts_with('[') || close == std::string_view::npos)
            return 0;
        GDateTime* when = g_date_time_new_from_iso8601(std::string(completed.substr(1, close - 1)).c_str(), nullptr);
        if (!when)
            return 0;
        const int64_t seconds = g_date_time_to_unix(when);
        g_date_time_unref(when);
        return seconds;
    }

    std::vector<News> check_news() {
        char* log = nullptr;
        gsize size = 0;
        g_file_get_contents(PacmanConfig::load().log_file.c_str(), &log, &size, nullptr);
        const int64_t upgraded = log ? last_upgrade(std::string(log, size)) : 0;
        g_free(log);

        std::vector<News> news = parse_news(http_fetch("https://archlinux.org/feeds/news/"));
        // Nothing older than a month, for a system with no upgrade on record.
        const int64_t month_ago = g_get_real_time() / G_USEC_PER_SEC - 30 * 24 * 60 * 60;
        const int64_t since = std::max(upgraded, month_ago);
        std::erase_if(news, [since](const News& n) { return n.date <= since; });
        return news;
    }

} // namespace fenriz::maintenance
