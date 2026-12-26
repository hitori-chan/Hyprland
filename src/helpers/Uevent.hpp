#pragma once

#include "memory/Memory.hpp"
#include "signal/Signal.hpp"

#include <functional>
#include <string>
#include <vector>

#include <hyprutils/os/FileDescriptor.hpp>

struct wl_event_source;

namespace Uevent {
    // One socket on the kernel's own uevents (netlink group 1, which any user may read), shared by what follows them: a
    // listener is called once per burst of uevents that carried its subsystem, and after an overflow, which may have
    // lost one
    class CWatcher {
      public:
        CWatcher();
        ~CWatcher();

        CWatcher(const CWatcher&)                                    = delete;
        CWatcher(CWatcher&&)                                         = delete;
        CWatcher&                         operator=(const CWatcher&) = delete;
        CWatcher&                         operator=(CWatcher&&)      = delete;

        [[nodiscard]] CHyprSignalListener listen(const std::string& subsystem, std::function<void()> fn);
        void                              onReadable();

      private:
        struct SSubsystem {
            std::string name;
            std::string needle; // "\0SUBSYSTEM=<name>\0"
            CSignalT<>  changed;
            bool        seen = false;
        };

        std::vector<UP<SSubsystem>>    m_subsystems;
        Hyprutils::OS::CFileDescriptor m_fd;
        wl_event_source*               m_source = nullptr;
    };

    UP<CWatcher>& watcher();
}
