#include "Uevent.hpp"
#include "../Compositor.hpp"
#include "../debug/log/Logger.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <string_view>
#include <utility>

#include <sys/socket.h>
#include <wayland-server-core.h>

#if defined(__linux__)
#include <linux/netlink.h>
#endif

using namespace Uevent;
using namespace Hyprutils::OS;

UP<CWatcher>& Uevent::watcher() {
    static UP<CWatcher> p = makeUnique<CWatcher>();
    return p;
}

static int onUeventsReadable(int fd, uint32_t mask, void* data) {
    sc<CWatcher*>(data)->onReadable();
    return 0;
}

CWatcher::CWatcher() {
#if defined(__linux__)
    m_fd = CFileDescriptor{socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT)};
    if (!m_fd.isValid()) {
        LOG(Log::ERR, "uevent: couldn't open a uevent socket, the power source and the panel's brightness will not be followed");
        return;
    }

    const sockaddr_nl ADDR = {.nl_family = AF_NETLINK, .nl_pad = 0, .nl_pid = 0, .nl_groups = 1};
    if (bind(m_fd.get(), rc<const sockaddr*>(&ADDR), sizeof(ADDR)) < 0) {
        LOG(Log::ERR, "uevent: couldn't bind the uevent socket, the power source and the panel's brightness will not be followed");
        m_fd.reset();
        return;
    }

    if (Core::compositor() && Core::compositor()->m_wlEventLoop)
        m_source = wl_event_loop_add_fd(Core::compositor()->m_wlEventLoop, m_fd.get(), WL_EVENT_READABLE, ::onUeventsReadable, this);
    else // the first user decides for all of them
        LOG(Log::ERR, "uevent: no event loop yet, the power source and the panel's brightness will not be followed");
#endif
}

CWatcher::~CWatcher() {
    // a static: past the compositor's cleanup, the event loop is gone with its sources
    if (m_source && Core::compositor() && !Core::compositor()->m_isShuttingDown)
        wl_event_source_remove(m_source);
}

CHyprSignalListener CWatcher::listen(const std::string& subsystem, std::function<void()> fn) {
    auto it = std::ranges::find_if(m_subsystems, [&](const auto& s) { return s->name == subsystem; });
    if (it == m_subsystems.end()) {
        auto s    = makeUnique<SSubsystem>();
        s->name   = subsystem;
        s->needle = std::string{"\0SUBSYSTEM=", 11} + subsystem + '\0';
        m_subsystems.emplace_back(std::move(s));
        it = std::prev(m_subsystems.end());
    }

    return (*it)->changed.listen(std::move(fn));
}

void CWatcher::onReadable() {
    // a uevent is "action@devpath" and its KEY=value pairs, each ended by a NUL
    std::array<char, 8192> buffer = {};

    while (true) {
        const auto LEN = recv(m_fd.get(), buffer.data(), buffer.size(), 0);
        if (LEN < 0 && errno == ENOBUFS) { // the socket overflowed: what was lost may have been anyone's
            for (const auto& s : m_subsystems)
                s->seen = true;
            continue;
        }

        if (LEN <= 0)
            break;

        const std::string_view EVENT{buffer.data(), sc<size_t>(LEN)};
        for (const auto& s : m_subsystems)
            s->seen = s->seen || EVENT.contains(s->needle);
    }

    // by index: a listener may listen() for a subsystem not yet there, which grows the vector
    for (size_t i = 0; i < m_subsystems.size(); ++i) {
        if (std::exchange(m_subsystems[i]->seen, false))
            m_subsystems[i]->changed.emit();
    }
}
