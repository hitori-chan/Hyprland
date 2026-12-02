#include "Backlight.hpp"
#include "fs/FsUtils.hpp"
#include "../Compositor.hpp"
#include "../debug/log/Logger.hpp"

#include <array>
#include <cerrno>
#include <filesystem>
#include <string_view>

#include <hyprutils/string/Numeric.hpp>
#include <sys/socket.h>
#include <wayland-server-core.h>

#if defined(__linux__)
#include <linux/netlink.h>
#endif

using namespace Backlight;
using namespace Hyprutils::OS;
using namespace Hyprutils::String;
using namespace std::string_view_literals;

static const std::filesystem::path PANEL = "/sys/class/backlight/apple-panel-bl/actual_brightness";

static float                       readNits() {
    const auto VALUE = NFsUtils::readFileAsString(PANEL);
    if (!VALUE)
        return 0;

    const auto NITS = strToNumber<int>(*VALUE);
    return NITS && *NITS > 0 ? sc<float>(*NITS) : 0;
}

UP<CPanelBacklight>& Backlight::panel() {
    static UP<CPanelBacklight> p = makeUnique<CPanelBacklight>();
    return p;
}

static int onUeventsReadable(int fd, uint32_t mask, void* data) {
    sc<CPanelBacklight*>(data)->onUevents();
    return 0;
}

CPanelBacklight::CPanelBacklight() : m_nits(readNits()) {
    // followed whenever the panel's backlight exists: a first read of 0 (the panel off or not up yet) is not its absence
    std::error_code ec;
    if (!std::filesystem::exists(PANEL.parent_path(), ec))
        return;

#if defined(__linux__)
    m_fd = CFileDescriptor{socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT)};
    if (!m_fd.isValid()) {
        LOG(Log::ERR, "backlight: couldn't open a uevent socket, the panel's brightness will not be followed");
        return;
    }

    // group 1 is the kernel's own uevents, which any user may read
    const sockaddr_nl ADDR = {.nl_family = AF_NETLINK, .nl_pad = 0, .nl_pid = 0, .nl_groups = 1};
    if (bind(m_fd.get(), rc<const sockaddr*>(&ADDR), sizeof(ADDR)) < 0) {
        LOG(Log::ERR, "backlight: couldn't bind the uevent socket, the panel's brightness will not be followed");
        m_fd.reset();
        return;
    }

    if (Core::compositor() && Core::compositor()->m_wlEventLoop)
        m_source = wl_event_loop_add_fd(Core::compositor()->m_wlEventLoop, m_fd.get(), WL_EVENT_READABLE, ::onUeventsReadable, this);
#endif

    LOG(Log::DEBUG, "backlight: the panel at {} nits", m_nits);
}

CPanelBacklight::~CPanelBacklight() {
    // a static: past the compositor's cleanup, the event loop is gone with its sources
    if (m_source && Core::compositor() && !Core::compositor()->m_isShuttingDown)
        wl_event_source_remove(m_source);
}

float CPanelBacklight::nits() const {
    return m_nits;
}

void CPanelBacklight::onUevents() {
    // a uevent is "action@devpath" and its KEY=value pairs, each ended by a NUL
    std::array<char, 8192> buffer = {};
    bool                   change = false;

    while (true) {
        const auto LEN = recv(m_fd.get(), buffer.data(), buffer.size(), 0);
        if (LEN < 0 && errno == ENOBUFS) { // the socket overflowed: what was lost may have been the backlight's
            change = true;
            continue;
        }

        if (LEN <= 0)
            break;

        const std::string_view EVENT{buffer.data(), sc<size_t>(LEN)};
        if (EVENT.contains("\0SUBSYSTEM=backlight\0"sv) || EVENT.contains("\0SUBSYSTEM=power_supply\0"sv))
            change = true;
    }

    if (change)
        update();
}

void CPanelBacklight::update() {
    const float NITS = readNits();
    if (NITS <= 0 || NITS == m_nits)
        return;

    m_nits = NITS;

    LOG(Log::DEBUG, "backlight: the panel at {} nits", m_nits);

    m_events.changed.emit(m_nits);
}
