#pragma once

#ifdef __linux__
#include <sys/prctl.h>
#endif

// Keeps PINs and passwords out of reach while they are in use: the process is
// not dumpable, so other processes of the user can't read its memory through
// /proc or ptrace. Only for the operation itself, because a non-dumpable
// process also hides /proc/<pid>/root, which the desktop portal's file
// chooser needs. Core dumps stay off for the whole process (RLIMIT_CORE, set
// in main). Nested guards leave the state to the outermost one.
class ProtectedMemory {
public:
    ProtectedMemory() {
#ifdef __linux__
        m_restore = prctl(PR_GET_DUMPABLE) == 1 && prctl(PR_SET_DUMPABLE, 0) == 0;
        m_ok = prctl(PR_GET_DUMPABLE) == 0;
#else
        m_ok = true;
#endif
    }
    ~ProtectedMemory() {
#ifdef __linux__
        if (m_restore)
            prctl(PR_SET_DUMPABLE, 1);
#endif
    }
    ProtectedMemory(const ProtectedMemory &) = delete;
    ProtectedMemory &operator=(const ProtectedMemory &) = delete;

    bool ok() const { return m_ok; }

private:
    bool m_restore = false;
    bool m_ok = false;
};
