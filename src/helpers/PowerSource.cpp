#include "PowerSource.hpp"
#include "Uevent.hpp"
#include "fs/FsUtils.hpp"
#include "../debug/log/Logger.hpp"

#include <hyprutils/string/Numeric.hpp>

using namespace Power;
using namespace Hyprutils::String;

static const std::filesystem::path SUPPLIES = "/sys/class/power_supply";

// the kernel's test: power_supply_is_system_supplied()
bool Power::onBattery(const std::filesystem::path& supplies) {
    std::error_code ec;
    bool            systemSupply = false;

    for (auto it = std::filesystem::directory_iterator(supplies, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
        const auto& PATH = it->path();

        if (NFsUtils::readFileAsString(PATH / "scope") == "Device")
            continue;

        systemSupply = true;

        if (NFsUtils::readFileAsString(PATH / "type") == "Battery")
            continue;

        const auto ONLINE = NFsUtils::readFileAsString(PATH / "online");
        if (!ONLINE)
            continue;

        const auto VALUE = strToNumber<int>(*ONLINE);
        if (VALUE && *VALUE > 0)
            return false;
    }

    return systemSupply;
}

UP<CPowerSourceWatcher>& Power::watcher() {
    static UP<CPowerSourceWatcher> p = makeUnique<CPowerSourceWatcher>();
    return p;
}

CPowerSourceWatcher::CPowerSourceWatcher() : m_onBattery(Power::onBattery(SUPPLIES)) {
    m_uevents = Uevent::watcher()->listen("power_supply", [this] { update(); });

    LOG(Log::DEBUG, "power: on {}", m_onBattery ? "battery" : "AC");
}

bool CPowerSourceWatcher::onBattery() const {
    return m_onBattery;
}

void CPowerSourceWatcher::update() {
    const bool ON_BATTERY = Power::onBattery(SUPPLIES);
    if (ON_BATTERY == m_onBattery)
        return;

    m_onBattery = ON_BATTERY;

    LOG(Log::DEBUG, "power: on {}", m_onBattery ? "battery" : "AC");

    m_events.changed.emit(m_onBattery);
}
