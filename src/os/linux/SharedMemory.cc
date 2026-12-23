#include "kickmsg/os/SharedMemory.h"

#include <cerrno>
#include <string>
#include <system_error>
#include <sys/mman.h>

namespace kickmsg
{
    void SharedMemory::create(std::string const& name, std::size_t size)
    {
        // Unlink + exclusive-create, never O_TRUNC: truncation zeroes an
        // object live peers still have mapped; orphaning leaves them intact.
        // The sequence is single-creator only (two concurrent callers could
        // both unlink) -- concurrent creators go through try_create.
        ::shm_unlink(name.c_str());
        if (not try_create(name, size))
        {
            throw std::system_error(EEXIST, std::system_category(),
                                    "SharedMemory: concurrent create '" + name + "'");
        }
    }
}
