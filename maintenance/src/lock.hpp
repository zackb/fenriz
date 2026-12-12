#pragma once

namespace fenriz::maintenance {

    // Keeps checks and updates from overlapping, across processes. Waits its turn; the kernel lets go of it if the
    // process dies.
    class Lock {
    public:
        Lock();
        ~Lock();
        Lock(const Lock&) = delete;
        Lock& operator=(const Lock&) = delete;

    private:
        int fd_;
    };

} // namespace fenriz::maintenance
