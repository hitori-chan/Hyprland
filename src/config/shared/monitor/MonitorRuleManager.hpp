#pragma once

#include <vector>
#include <optional>
#include <string>
#include <unordered_map>

#include "MonitorRule.hpp"
#include "../../../desktop/DesktopTypes.hpp"
#include "../../../helpers/memory/Memory.hpp"
#include "../../../helpers/signal/Signal.hpp"
#include "../../../helpers/memory/ManagerRegistry.hpp"

namespace Event {
    class CEventBus;
}

namespace Config {
    class CMonitorRuleManager : public Core::Manager<Event::CEventBus> {
      public:
        CMonitorRuleManager();
        ~CMonitorRuleManager() = default;

        void                             clear();
        void                             add(CMonitorRule&&);

        void                             scheduleReload();

        void                             ensureMonitorStatus();
        void                             ensureVRR(PHLMONITOR pMonitor = nullptr);

        CMonitorRule                     get(const PHLMONITOR);
        const std::vector<CMonitorRule>& all();
        std::vector<CMonitorRule>&       allMut();

        // A runtime enable or disable of one output, by connector name, that
        // clear() keeps: a plugin's policy (an internal panel off while its
        // lid is shut over another output) outlives a config reload, which
        // applies the rules before plugins hear of it. nullopt drops it;
        // !apply leaves the change to the next rules pass (a plugin's unload,
        // which its next load may take back). A disable never takes the last
        // real output; a wlr-output-management client's state still wins.
        void                             setEnabledOverride(const std::string& name, std::optional<bool> enabled, bool apply = true);

        struct {
            CSignalT<> stateReloaded;
        } m_events;

      private:
        std::vector<CMonitorRule>             m_rules;
        std::unordered_map<std::string, bool> m_enabledOverrides;
        bool                                  m_reloadScheduled = false;

        struct {
            CHyprSignalListener preChecksRender;
        } m_listeners;
    };

    UP<CMonitorRuleManager>& monitorRuleMgr();
};