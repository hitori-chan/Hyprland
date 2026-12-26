// CMonitor's HDR headroom: the panel's MaxCLL follows the content shown
#include "Monitor.hpp"
#include "Damage.hpp"
#include "MonitorFrameScheduler.hpp"
#include "../config/ConfigValue.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../desktop/view/LayerSurface.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../helpers/Backlight.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/time/Time.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../protocols/core/Compositor.hpp"
#include <algorithm>
#include <cmath>

using namespace NColorManagement;
using namespace Desktop::View;
using namespace Monitor;

// a headroom change ramps over 2 s whatever its size, up or down, geometrically in headroom; a rise starts at once and
// cancels a pending drop, a drop waits 15 s, so content that comes and goes holds the headroom
static constexpr float HDR_HEADROOM_RAMP = 2.F;  // s
static constexpr float HDR_HEADROOM_HOLD = 15.F; // s
static constexpr float HDR_HEADROOM_MAX  = 16.F; // the panel's potential

bool                   CMonitor::hdrHeadroomApplies() {
    static auto PHEADROOM = CConfigValue<Config::INTEGER>("render:cm_hdr_headroom");
    return *PHEADROOM == 2 || (*PHEADROOM == 1 && m_name.starts_with("eDP"));
}

// content asks for headroom when it can go above its reference white, as an EDR layer asks CoreBrightness: PQ, HLG and
// Windows scRGB by their transfer function; any other (extended sRGB, extended linear, a power curve: Chromium's HDR
// output) when the luminance range it declares reaches above its reference
static bool reachesAboveWhite(const SImageDescription& desc) {
    switch (desc.transferFunction) {
        case CM_TRANSFER_FUNCTION_ST2084_PQ:
        case CM_TRANSFER_FUNCTION_HLG: return true;
        case CM_TRANSFER_FUNCTION_EXT_LINEAR:
            if (desc.isWindows || desc.primariesNamed == CM_PRIMARIES_SRGB)
                return true;
            break;
        default: break;
    }
    return desc.luminances.max > desc.luminances.reference;
}

// the content's peak where it declares one above its reference white, else its mastering display's, else the range it
// declares, else all the panel has (the step caps the request at its peak): a peak at white says nothing (Chromium sets
// MaxCLL 203 over a 203 reference for an HDR video and an SDR page alike, luminances to 1000), and a peak above it
// keeps the backlight at what the content reaches
void CMonitor::hdrHeadroomRequest(const SImageDescription& desc) {
    if (!reachesAboveWhite(desc))
        return;

    const auto WHITE = desc.luminances.reference;
    // PQ's range is always 10000 here (the protocol's rule): the client's own max_lum says more
    const auto RANGE = desc.transferFunction == CM_TRANSFER_FUNCTION_ST2084_PQ && desc.pqDeclaredMax ? desc.pqDeclaredMax : desc.luminances.max;
    float      peak  = HDR_MAX_LUMINANCE;
    for (const auto DECLARED : {desc.maxCLL, desc.masteringLuminances.max, RANGE}) {
        if (DECLARED > WHITE) {
            peak = DECLARED;
            break;
        }
    }
    m_hdrHeadroom.request = std::max(m_hdrHeadroom.request, peak);
}

// the request is the largest the HDR content shown on the monitor asks for, over its visible layers:
// from the surfaces of the windows that render here and of its layers, whether or not a frame redraws them, so content
// that stays still keeps its headroom and content gone lets it go with the next frame
void CMonitor::hdrHeadroomFrame() {
    m_hdrHeadroom.request = 0;
    if (!hdrHeadroomApplies() || !inHDR()) {
        m_hdrHeadroom = {};
        return;
    }

    const auto ASK = [this](SP<CWLSurfaceResource> s, const Vector2D&, void*) {
        if (s && s->m_current.texture && s->m_colorManagement.valid() && s->m_colorManagement->hasImageDescription())
            hdrHeadroomRequest(s->m_colorManagement->imageDescription());
    };

    const auto SELF = m_self.lock();
    for (auto const& w : Desktop::windowState()->windows()) {
        if (!w->mapped() || !w->presentation().visibleOn(SELF))
            continue;
        if (const auto SURF = w->wlSurface(); SURF && SURF->resource())
            SURF->resource()->breadthfirst(ASK, nullptr);
    }

    for (auto const& layer : m_layerSurfaceLayers) {
        for (auto const& ref : layer) {
            const auto LS = ref.lock();
            if (LS && LS->mapped() && LS->wlSurface() && LS->wlSurface()->resource())
                LS->wlSurface()->resource()->breadthfirst(ASK, nullptr);
        }
    }

    hdrHeadroomStep();
}

bool CMonitor::hdrHeadroomPending() {
    return hdrHeadroomApplies() && inHDR() && m_hdrHeadroom.current != m_hdrHeadroom.target;
}

// the headroom's ramp, advanced at the frame's start: a rise, or the same, at once; a drop (the content gone, or asking
// less) after the hold, a timer waking the frame that starts it. A step damages the monitor, so the frame renders and
// sends its MaxCLL even with nothing else changed, and frames follow until the ramp ends
void CMonitor::hdrHeadroomStep() {
    const auto  NOW     = Time::steadyNow();
    const float WHITE   = std::max(m_sdrMaxLuminance, 1);
    const float REQUEST = m_hdrHeadroom.request;
    const float PANEL   = maxCLL() > 0 ? maxCLL() : maxLuminance(HDR_MAX_LUMINANCE);

    const auto  rampAt = [this](const Time::steady_tp& t) {
        const float ELAPSED = std::chrono::duration<float>(t - m_hdrHeadroom.start).count();
        if (m_hdrHeadroom.duration <= 0 || ELAPSED >= m_hdrHeadroom.duration)
            return m_hdrHeadroom.target;
        return m_hdrHeadroom.origin * std::pow(m_hdrHeadroom.target / m_hdrHeadroom.origin, std::max(ELAPSED, 0.F) / m_hdrHeadroom.duration);
    };

    const float WANT   = REQUEST > 0 ? std::clamp(std::min(REQUEST, PANEL) / WHITE, 1.F, HDR_HEADROOM_MAX) : 1.F;
    float       target = WANT;
    if (WANT >= m_hdrHeadroom.target)
        m_hdrHeadroom.lastSeen = NOW;
    else {
        const float SINCE = std::chrono::duration<float>(NOW - m_hdrHeadroom.lastSeen).count();
        if (SINCE < HDR_HEADROOM_HOLD) {
            target = m_hdrHeadroom.target;
            if (!m_hdrHeadroomTimer) {
                m_hdrHeadroomTimer = makeShared<EventLoop::CEventLoopTimer>(
                    std::nullopt,
                    [self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
                        if (const auto MON = self.lock())
                            MON->scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
                    },
                    nullptr);
                EventLoop::mgr()->addTimer(m_hdrHeadroomTimer);
            }
            m_hdrHeadroomTimer->updateTimeout(std::chrono::duration_cast<Time::steady_dur>(std::chrono::duration<float>(HDR_HEADROOM_HOLD - SINCE)));
        }
    }

    const float NOW_HEADROOM = rampAt(NOW);
    if (target != m_hdrHeadroom.target) {
        m_hdrHeadroom.origin   = NOW_HEADROOM;
        m_hdrHeadroom.target   = target;
        m_hdrHeadroom.start    = NOW;
        m_hdrHeadroom.duration = target != NOW_HEADROOM ? HDR_HEADROOM_RAMP : 0.F;
    }

    // as an animation: every frame of the ramp, its first (still the old value) included, damages the monitor, so each
    // commits and its flip brings the next; a frame with nothing damaged commits nothing and the ramp would stop
    const float CURRENT = rampAt(NOW);
    if (CURRENT != m_hdrHeadroom.current || CURRENT != m_hdrHeadroom.target) {
        m_hdrHeadroom.current = CURRENT;
        m_damage.damageEntire();
    }

    if (m_hdrHeadroom.current != m_hdrHeadroom.target)
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_ANIMATION);
}

// The PQ level the panel's peak shows at, the HDR description's maximum. appledrm puts SDR white (PQ at
// sdr_max_luminance, as its hdr_sdr_white) at the backlight's B nits and, once MaxCLL is above it, lights the headroom
// to the panel's peak, at most 16 B, so the ceiling is white · min(peak / B, 16): PQ 3093 at B 105 for the 1600-nit
// panel, where an absolute 1600 leaves half the headroom unused (Chromium's target is this over the reference, 15.2 at
// B 105, as macOS's potential headroom). White alone when the desktop's MaxCLL cannot rise above it; 0 off the
// built-in panel: the description keeps its nits.
float CMonitor::hdrCeiling() {
    const float B = Backlight::panel()->nits();
    if (!m_name.starts_with("eDP") || B <= 0 || !m_output->parsedEDID.hdrMetadata.has_value())
        return 0;

    // appledrm shows PQ at its hdr_sdr_white (203, this description's reference) at B, whatever SDR white the rule sets
    const float WHITE = HDR_REF_LUMINANCE;
    const float PEAK  = m_output->parsedEDID.hdrMetadata->desiredContentMaxLuminance;
    const float ASK   = maxCLL() > 0 ? maxCLL() : maxLuminance(HDR_MAX_LUMINANCE);
    return ASK > WHITE ? WHITE * std::clamp(PEAK / B, 1.F, HDR_HEADROOM_MAX) : WHITE;
}

// a brightness change moves the ceiling: an HDR description is redone with it and its clients told
void CMonitor::onBacklightChanged() {
    const auto& NOW  = m_imageDescription->value();
    const auto  CEIL = sc<uint32_t>(std::round(hdrCeiling()));
    if (CEIL == 0 || NOW.transferFunction != NColorManagement::CM_TRANSFER_FUNCTION_ST2084_PQ)
        return;

    auto desc                    = NOW;
    desc.luminances.max          = CEIL;
    desc.masteringLuminances.max = CEIL;
    if (desc == NOW)
        return;

    m_imageDescription = CImageDescription::from(desc);
    if (PROTO::colorManagement)
        PROTO::colorManagement->onMonitorImageDescriptionChanged(m_self);
    m_blurFBDirty = true;
    Monitor::Damage::monitor(m_self.lock());
}

uint16_t CMonitor::hdrHeadroomMaxCLL() {
    return sc<uint16_t>(std::round(std::min(m_hdrHeadroom.current * std::max(m_sdrMaxLuminance, 1), 65535.F)));
}
