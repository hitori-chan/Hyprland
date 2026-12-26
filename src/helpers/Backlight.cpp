#include "Backlight.hpp"
#include "Uevent.hpp"
#include "fs/FsUtils.hpp"
#include "../debug/log/Logger.hpp"

#include <filesystem>

#include <hyprutils/string/Numeric.hpp>

using namespace Backlight;
using namespace Hyprutils::String;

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

CPanelBacklight::CPanelBacklight() : m_nits(readNits()) {
    // followed whenever the panel's backlight exists: a first read of 0 (the panel off or not up yet) is not its absence
    std::error_code ec;
    if (!std::filesystem::exists(PANEL.parent_path(), ec))
        return;

    // a brightness write sends a backlight uevent; a power_supply one may change the dim
    m_ueventsBacklight = Uevent::watcher()->listen("backlight", [this] { update(); });
    m_ueventsPower     = Uevent::watcher()->listen("power_supply", [this] { update(); });

    LOG(Log::DEBUG, "backlight: the panel at {} nits", m_nits);
}

float CPanelBacklight::nits() const {
    return m_nits;
}

void CPanelBacklight::update() {
    const float NITS = readNits();
    if (NITS <= 0 || NITS == m_nits)
        return;

    m_nits = NITS;

    LOG(Log::DEBUG, "backlight: the panel at {} nits", m_nits);

    m_events.changed.emit(m_nits);
}
