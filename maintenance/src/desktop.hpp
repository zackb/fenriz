#pragma once

namespace fenriz::maintenance {

    // Holds off sleep, shutdown and the lid switch while it lives. Without logind it does nothing.
    class Inhibitor {
    public:
        explicit Inhibitor(const char* why);
        ~Inhibitor();
        Inhibitor(const Inhibitor&) = delete;
        Inhibitor& operator=(const Inhibitor&) = delete;

    private:
        int fd_ = -1;
    };

    void restart_computer();

    // A desktop notification. Returns once the server has it, so the process may exit right after. With `wait_seconds`,
    // it stays that long for the user to close or click it, and returns whether it was clicked.
    bool notify(const char* summary, const char* body, int wait_seconds = 0);

    // Opens the window as a process of its own, independent of the caller.
    void activate_window();

    // The units that run the background check.
    enum class Background { NotInstalled, Off, On };
    Background background_checks();
    void set_background_checks(bool on);

} // namespace fenriz::maintenance
