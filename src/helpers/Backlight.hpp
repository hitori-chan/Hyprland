#pragma once

#include "memory/Memory.hpp"
#include "signal/Signal.hpp"

#include <hyprutils/os/FileDescriptor.hpp>

struct wl_event_source;

namespace Backlight {
    // The built-in panel's SDR white in nits: appledrm's backlight (apple-panel-bl) counts its brightness in nits, and
    // its actual_brightness is the level the DCP shows, the driver's dim on battery included. Followed by the kernel's
    // uevents: the backlight core sends one on each brightness write (backlight_generate_event), and a power_supply
    // one may change the dim. 0 with no such backlight.
    class CPanelBacklight {
      public:
        CPanelBacklight();
        ~CPanelBacklight();

        CPanelBacklight(const CPanelBacklight&)            = delete;
        CPanelBacklight(CPanelBacklight&&)                 = delete;
        CPanelBacklight& operator=(const CPanelBacklight&) = delete;
        CPanelBacklight& operator=(CPanelBacklight&&)      = delete;

        float            nits() const;
        void             onUevents();

        struct {
            CSignalT<float> changed;
        } m_events;

      private:
        void                           update();

        Hyprutils::OS::CFileDescriptor m_fd;
        wl_event_source*               m_source = nullptr;
        float                          m_nits   = 0;
    };

    UP<CPanelBacklight>& panel();
}
