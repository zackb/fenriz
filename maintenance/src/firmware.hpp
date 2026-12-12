#pragma once

#include <string>

namespace fenriz::maintenance {

    // fwupd's AppStream markup (p, ul, li) as plain text.
    std::string plain_text(const std::string& markup);

    // One device's progress, 0..1, out of fwupd's status and percentage. The download and the flashing each count to
    // 100, and the download's 100 lingers into the flashing, where it would make an unfinished update look finished.
    class FlashProgress {
    public:
        double at(bool downloading, unsigned percent) {
            if (percent > 100) // not known yet
                percent = 0;
            if (downloading)
                return DOWNLOAD * percent / 100;
            flashing_ |= percent < 100;
            return flashing_ ? DOWNLOAD + (1 - DOWNLOAD) * percent / 100 : DOWNLOAD;
        }

    private:
        static constexpr double DOWNLOAD = 0.1;
        bool flashing_ = false;
    };

} // namespace fenriz::maintenance
