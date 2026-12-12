#include "lock.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>

#include "pacman.hpp"

namespace fenriz::maintenance {

    Lock::Lock() : fd_(open((cache_dir() + "/lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600)) {
        if (fd_ >= 0)
            while (flock(fd_, LOCK_EX) < 0 && errno == EINTR)
                ;
    }

    Lock::~Lock() {
        if (fd_ >= 0)
            close(fd_);
    }

} // namespace fenriz::maintenance
