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

    // A desktop notification. Returns once the server has it, so the process may exit right after.
    void notify(const char* summary, const char* body);

} // namespace fenriz::maintenance
