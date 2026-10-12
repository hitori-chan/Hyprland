#include "FloatingAlgorithm.hpp"
#include "Algorithm.hpp"
#include "../space/Space.hpp"
#include "../target/Target.hpp"
#include "../../desktop/view/window/Window.hpp"
#include "../../managers/fullscreen/FullscreenController.hpp"
#include "../../managers/fullscreen/handler/FullscreenHandler.hpp"
#include <hyprutils/math/Box.hpp>
#include <optional>

using namespace Layout;

void IFloatingAlgorithm::recalculate(eRecalculateReason reason) {
    if (!m_parent || !m_parent->space())
        return;

    // Avoid further pos recalc if in fullscreen
    if (Fullscreen::controller()->hasFullscreen(m_parent->space()->workspace(), true)) {
        m_defaultFullscreenHandler->syncTargetSizeAndPosition();
        return;
    }
}

void IFloatingAlgorithm::updateTarget(SP<ITarget> target) {
    ;
}

bool IFloatingAlgorithm::respawnIfBornFullscreen(SP<ITarget> t) {
    const auto WINDOW = t->window();

    if (!WINDOW || !WINDOW->m_bornFullscreen)
        return false;

    WINDOW->m_bornFullscreen = false;

    // only the client ever knew its windowed size — ask for it (0x0 configure)
    // and adopt its answer at commit. X11 semantics: the client owns its
    // normal geometry.
    WINDOW->backend().requestClientSize();
    if (WINDOW->backend().m_clientSizeGrant.serial)
        return true;

    // X11 has no size ask: place it like a fresh spawn
    t->rememberFloatingSize(FLOATING_DEFAULT_SIZE);
    setTargetGeom({m_parent->space()->workArea().middle() - FLOATING_DEFAULT_SIZE / 2.F, FLOATING_DEFAULT_SIZE}, t);
    return true;
}

void IFloatingAlgorithm::recenter(SP<ITarget> t) {
    const auto LAST = t->lastFloatingSize();

    if (LAST.x <= 5 || LAST.y <= 5)
        return;

    t->setPositionGlobal({m_parent->space()->workArea().middle() - LAST / 2.F, LAST});
}

std::optional<CBox> IFloatingAlgorithm::getFloatingRestoreBox(SP<ITarget> target) const {
    return std::nullopt;
}
