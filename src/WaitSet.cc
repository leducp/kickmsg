#include <algorithm>

#include "kickmsg/WaitSet.h"

namespace kickmsg
{
    void WaitSet::add_native(int fd)
    {
        if (fd < 0)
        {
            return;
        }
        if (std::find(fds_.begin(), fds_.end(), fd) == fds_.end())
        {
            fds_.push_back(fd);
        }
    }

    void WaitSet::remove_native(int fd)
    {
        auto position = std::find(fds_.begin(), fds_.end(), fd);
        if (position != fds_.end())
        {
            *position = fds_.back();
            fds_.pop_back();
        }
    }
}
