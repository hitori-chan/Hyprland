// CMonitor's underlay and video scan-out: a surface on the primary plane, the rest of the frame on the overlay
#include "Monitor.hpp"
#include "Damage.hpp"
#include "MonitorColorController.hpp"
#include "MonitorWindowTransaction.hpp"
#include "OutputCommitCoordinator.hpp"
#include "../Compositor.hpp"
#include "../config/ConfigValue.hpp"
#include "../desktop/state/FocusState.hpp"
#include "../desktop/state/WindowState.hpp"
#include "../desktop/view/window/Window.hpp"
#include "../desktop/view/window/WindowEffectsController.hpp"
#include "../desktop/view/window/WindowPresentation.hpp"
#include "../eventLoop/EventLoopManager.hpp"
#include "../fullscreen/FullscreenController.hpp"
#include "../helpers/Format.hpp"
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/time/Time.hpp"
#include "../pointer/PointerManager.hpp"
#include "../protocols/ColorManagement.hpp"
#include "../protocols/LayerShell.hpp"
#include "../protocols/PresentationTime.hpp"
#include "../protocols/core/Compositor.hpp"
#include "../protocols/core/Subcompositor.hpp"
#include "../render/Renderer.hpp"
#include "../screenshare/ScreenshareManager.hpp"
#include "debug/log/Logger.hpp"
#include <aquamarine/output/Output.hpp>
#include <algorithm>
#include <cmath>
#include <ranges>

using namespace NColorManagement;
using namespace Desktop::View;
using namespace Monitor;

static constexpr auto                                     UNDERLAY_KEEP   = std::chrono::seconds(5);        // the overlay's buffers out of the underlay
static constexpr auto                                     UNDERLAY_RETEST = std::chrono::milliseconds(100); // a failed layout at another place of its size

std::optional<Aquamarine::COutputState::SBufferPlacement> CMonitor::videoPlacement(PHLWINDOW window, SP<CWLSurfaceResource> video) {
    // the black main surface is the whole output, what the plane leaves uncovered
    const auto MAINBOX = window->wlSurface()->getSurfaceBoxGlobal();
    if (!MAINBOX || *MAINBOX != CBox{m_position, m_size})
        return std::nullopt;

    std::optional<Vector2D> offset;
    for (const auto& subsurface : window->wlSurface()->resource()->m_subsurfaces) {
        if (subsurface && subsurface->m_surface == video)
            offset = subsurface->posRelativeToParent();
    }

    if (!offset)
        return std::nullopt;

    return placementAt(video, CBox{m_position + *offset, video->m_current.size});
}

std::optional<Aquamarine::COutputState::SBufferPlacement> CMonitor::placementAt(SP<CWLSurfaceResource> video, const CBox& box) {
    // planes neither rotate nor flip here
    if (m_transform != WL_OUTPUT_TRANSFORM_NORMAL || video->m_current.transform != WL_OUTPUT_TRANSFORM_NORMAL)
        return std::nullopt;

    const auto& STATE = video->m_current;

    // in output pixels, on the output: a plane clipped by the output may show garbage
    const auto DST = box.copy().translate(-m_position).scale(m_scale).round();
    if (DST.empty() || DST.x < 0 || DST.y < 0 || DST.x + DST.w > m_pixelSize.x || DST.y + DST.h > m_pixelSize.y)
        return std::nullopt;

    // in buffer pixels: the viewport's source at the buffer scale, else the whole buffer
    const auto BUFFERBOX = CBox{{}, STATE.bufferSize};
    const auto SRC       = STATE.viewport.hasSource ? STATE.viewport.source.copy().scale(STATE.scale).intersection(BUFFERBOX) : BUFFERBOX;
    if (SRC.empty())
        return std::nullopt;

    Aquamarine::COutputState::SBufferPlacement placement = {.source = SRC, .destination = DST};

    // a YCbCr buffer converts as the renderer imports it, so a composited frame looks the same
    const auto ATTRS = STATE.buffer ? STATE.buffer->dmabuf() : Aquamarine::SDMABUFAttrs{};
    if (ATTRS.success && NFormatUtils::isFormatYUV(ATTRS.format)) {
        const auto YCBCR = STATE.colorRepresentation.resolved(STATE.bufferSize);
        switch (YCBCR.coefficients) {
            case NColorManagement::CM_YCBCR_COEFFICIENTS_BT601: placement.ycbcrEncoding = Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT601; break;
            case NColorManagement::CM_YCBCR_COEFFICIENTS_BT709: placement.ycbcrEncoding = Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT709; break;
            case NColorManagement::CM_YCBCR_COEFFICIENTS_BT2020: placement.ycbcrEncoding = Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT2020; break;
            case NColorManagement::CM_YCBCR_COEFFICIENTS_UNSET: break; // resolved() never leaves it
        }
        placement.ycbcrRange = YCBCR.range == NColorManagement::CM_YCBCR_RANGE_FULL ? Aquamarine::AQ_OUTPUT_COLOR_RANGE_FULL : Aquamarine::AQ_OUTPUT_COLOR_RANGE_LIMITED;
    }

    return placement;
}

// the plane converts YCbCr to RGB and nothing else, and the kernel sends a YCbCr
// layer as SDR: the video shows as composited only if it needs no more
bool CMonitor::videoBlockedByCM(SP<CWLSurfaceResource> video, const Aquamarine::COutputState::SBufferPlacement& placement) {
    static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");

    const bool  HAS_DESCRIPTION = video->m_colorManagement.valid() && video->m_colorManagement->hasImageDescription();
    if (HAS_DESCRIPTION && video->m_colorManagement->isHDR())
        return true;

    if (*PNONSHADER == CM_NS_IGNORE)
        return false;

    if (inHDR() || (needsCM() && !canNoShaderCM(true)))
        return true;

    // the fullscreen rule above, and any non-shader CTM, are decided for the
    // main surface's description: the video must share its primaries
    const auto FS_DESCRIPTION = getFSImageDescription();
    if (!FS_DESCRIPTION)
        return true;

    const auto& VIDEO_DESCRIPTION = HAS_DESCRIPTION ? video->m_colorManagement->imageDescription() : getDefaultImageDescription()->value();
    if (VIDEO_DESCRIPTION.getPrimaries() != FS_DESCRIPTION.value()->value().getPrimaries())
        return true;

    // SDR, decoded alike within the precision of a scan-out
    switch (VIDEO_DESCRIPTION.transferFunction) {
        case CM_TRANSFER_FUNCTION_SRGB:
        case CM_TRANSFER_FUNCTION_GAMMA22:
        case CM_TRANSFER_FUNCTION_BT1886: break;
        default: return true;
    }

    // the DCP takes a YCbCr layer's primaries from its encoding
    const bool BT2020 = VIDEO_DESCRIPTION.getPrimaries() == NColorManagement::getPrimaries(CM_PRIMARIES_BT2020);
    return placement.ycbcrEncoding != Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_DEFAULT && (placement.ycbcrEncoding == Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT2020) != BT2020;
}

uint16_t CMonitor::isUnderlayBlocked(bool full, SUnderlayFound* found) {
    static auto PSHADER   = CConfigValue<std::string>("decoration:screen_shader");
    uint16_t    reasons   = 0;
    static auto PUNDERLAY = CConfigValue<Config::INTEGER>("render:underlay");

    if (!*PUNDERLAY) {
        reasons |= UL_BLOCK_USER;
        if (!full)
            return reasons;
    }

    // what reads the composite back would find the hole
    if (!m_mirrors.empty() || isMirror()) {
        reasons |= UL_BLOCK_MIRROR;
        if (!full)
            return reasons;
    }

    if (Screenshare::mgr()->isOutputDSBlocked(m_self.lock()) || needsACopyFB()) {
        reasons |= UL_BLOCK_RECORD;
        if (!full)
            return reasons;
    }

    // the cursor stays on its own plane, and the overlay at 1:1
    if (Pointer::mgr()->softwareLockedFor(m_self.lock()) || shouldUseSoftwareCursors() || m_cursorZoom->value() != 1.F || m_zoomAnimProgress->value() != 1.F) {
        reasons |= UL_BLOCK_SW;
        if (!full)
            return reasons;
    }

    // a screen shader would not reach the video
    // a shader set, as applyScreenShader() reads the option: unset is STRVAL_EMPTY, not ""
    if (!(*PSHADER).empty() && *PSHADER != STRVAL_EMPTY) {
        reasons |= UL_BLOCK_SHADER;
        if (!full)
            return reasons;
    }

    if (m_tearingState.activelyTearing) {
        reasons |= UL_BLOCK_TEARING;
        if (!full)
            return reasons;
    }

    const auto CANDIDATE = underlayCandidate();
    if (!CANDIDATE) {
        reasons |= UL_BLOCK_CANDIDATE;
        return reasons;
    }

    const auto PCANDIDATE = CANDIDATE->window;
    const auto PVIDEO     = CANDIDATE->surface;
    if (!PVIDEO) {
        reasons |= UL_BLOCK_SURFACE;
        return reasons;
    }

    // the composite goes on an overlay plane above the primary, in ARGB8888 for its alpha
    if (!m_output->hasOverlayPlane() || isMultiGPU() || !std::ranges::any_of(m_output->getOverlayFormats(), [](const auto& f) { return f.drmFormat == DRM_FORMAT_ARGB8888; })) {
        reasons |= UL_BLOCK_PLANE;
        if (!full)
            return reasons;
    }

    if ((m_windowTransaction && m_windowTransaction->hasPendingPresentation()) || PCANDIDATE->effects().blocksDirectScanout()) {
        reasons |= UL_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    const auto PLACEMENT = underlayPlacement(PCANDIDATE, PVIDEO);
    if (found)
        *found = {.candidate = *CANDIDATE, .placement = PLACEMENT};
    if (!PLACEMENT) {
        reasons |= UL_BLOCK_TRANSFORM;
        if (!full)
            return reasons;
    }

    // getUnderlayResource() took only a dmabuf
    const auto ATTRS = PVIDEO->m_current.buffer->dmabuf();
    if (!primaryTakes(ATTRS.format, ATTRS.modifier)) {
        reasons |= UL_BLOCK_FORMAT;
        if (!full)
            return reasons;
    }

    // a failed test is not tried again for the same layout at the same place; at another place of the same size not
    // before UNDERLAY_RETEST: the plane may take a position it refused, but each test moves the format and back, and a
    // drag moves it every frame
    if (const auto& FAILED = m_underlayFailedOn; FAILED.surface.lock() == PVIDEO && FAILED.format == ATTRS.format && FAILED.modifier == ATTRS.modifier) {
        const bool SAME_PLACE = !PLACEMENT || FAILED.placement == *PLACEMENT;
        const bool SAME_SIZE  = PLACEMENT && FAILED.placement.source.size() == PLACEMENT->source.size() && FAILED.placement.destination.size() == PLACEMENT->destination.size();
        if (SAME_PLACE || (SAME_SIZE && Time::steadyNow() - FAILED.at < UNDERLAY_RETEST)) {
            reasons |= UL_BLOCK_FAILED;
            if (!full)
                return reasons;
        }
    }

    if (inHDR() || (PLACEMENT && underlayBlockedByCM(PCANDIDATE, PVIDEO, *PLACEMENT)))
        reasons |= UL_BLOCK_CM;

    // in a window: what blurs over the hole would blur the hole, and a video must show inside its window
    if (CANDIDATE->windowed && PLACEMENT) {
        const auto HOLE = PLACEMENT->destination.copy().scale(1.F / m_scale).translate(m_position);
        if (underlayBlurredOver(PCANDIDATE, HOLE))
            reasons |= UL_BLOCK_BLUR;
        if (CANDIDATE->video && underlayClipped(PCANDIDATE, HOLE))
            reasons |= UL_BLOCK_CLIP;
    }

    return reasons;
}

std::optional<CMonitor::SUnderlayCandidate> CMonitor::underlayCandidate() {
    static auto PUNDERLAY = CConfigValue<Config::INTEGER>("render:underlay");

    // a fullscreen window alone on the monitor, with nothing above it but the cursor: its video. Without one, it is
    // scanned out directly
    if (const auto SOLITARY = m_solitaryClient.lock())
        return SUnderlayCandidate{.window = SOLITARY, .surface = SOLITARY->getUnderlayResource(), .video = true};

    if (*PUNDERLAY < 2 || !m_activeWorkspace || Fullscreen::controller()->getFullscreenWindow(m_self.lock()))
        return std::nullopt;

    // the focused window on the workspace shown, at rest: what changes is mostly its content
    const auto WINDOW = Desktop::focusState()->window();
    if (!WINDOW || WINDOW->m_monitor != m_self || !WINDOW->mapped() || WINDOW->isHidden() || !WINDOW->m_workspace)
        return std::nullopt;

    const auto SHOWN = m_activeSpecialWorkspace ? m_activeSpecialWorkspace : m_activeWorkspace;
    if (WINDOW->m_workspace != SHOWN || SHOWN->m_alpha->value() != 1.F || SHOWN->m_renderOffset->value() != Vector2D{})
        return std::nullopt;

    if (WINDOW->positionAnimation()->isBeingAnimated() || WINDOW->sizeAnimation()->isBeingAnimated() || WINDOW->presentation().dimPercent() > 0.F)
        return std::nullopt;

    // the composite would blend it: every alpha the renderer multiplies (GLRenderer's opaque test)
    float alpha = 1.F;
    for (const auto TYPE : {Desktop::View::WINDOW_ALPHA_FADE, Desktop::View::WINDOW_ALPHA_ACTIVE, Desktop::View::WINDOW_ALPHA_FULLSCREEN, Desktop::View::WINDOW_ALPHA_LAYOUT,
                            Desktop::View::WINDOW_ALPHA_MOVE_TO_WORKSPACE, Desktop::View::WINDOW_ALPHA_MOVE_FROM_WORKSPACE})
        alpha *= WINDOW->presentation().alphaValue(TYPE);
    if (alpha != 1.F)
        return std::nullopt;

    // its video, when it has one among its layers (WebRender's native compositor): the video changes, its page seldom
    if (const auto VIDEO = WINDOW->getWindowedVideoResource())
        return SUnderlayCandidate{.window = WINDOW, .surface = VIDEO, .video = true, .windowed = true};

    return SUnderlayCandidate{.window = WINDOW, .surface = WINDOW->getContentUnderlayResource(), .video = false, .windowed = true};
}

// a video's hole is square: it must lie inside its window's box. Where it reaches the window's rounded corners, the
// hole takes their shape (underlayCorners)
bool CMonitor::underlayClipped(PHLWINDOW window, const CBox& hole) {
    const auto BOX = window->getWindowMainSurfaceBox();
    // a fraction of a logical pixel from the placement's rounding to output pixels
    constexpr double SLACK = 0.5;
    return hole.x < BOX.x - SLACK || hole.y < BOX.y - SLACK || hole.x + hole.w > BOX.x + BOX.w + SLACK || hole.y + hole.h > BOX.y + BOX.h + SLACK;
}

// a window's video reaching its window's rounded corners: the window's box in output pixels, as the renderer rounds its
// main surface (ElementRenderer's windowBox), for the hole to take its corners. Empty when the hole is clear of them
CBox CMonitor::underlayCorners(PHLWINDOW window, const CBox& hole) {
    const auto R = window->presentation().rounding() * m_scale;
    if (!R.isRounded())
        return {};

    const auto BOX   = window->getWindowMainSurfaceBox().translate(-m_position).scale(m_scale).round();
    const auto INNER = hole.copy().expand(-0.5);
    for (const auto& CORNER : {CBox{BOX.x, BOX.y, R.topLeft, R.topLeft}, CBox{BOX.x + BOX.w - R.topRight, BOX.y, R.topRight, R.topRight},
                               CBox{BOX.x, BOX.y + BOX.h - R.bottomLeft, R.bottomLeft, R.bottomLeft},
                               CBox{BOX.x + BOX.w - R.bottomRight, BOX.y + BOX.h - R.bottomRight, R.bottomRight, R.bottomRight}}) {
        if (INNER.overlaps(CORNER))
            return BOX;
    }

    return {};
}

// what blurs over a window's content would sample the hole: another window over it (the cached blur samples the
// wallpaper and layers only, but a window under its blur makes it live), or a top or overlay layer
bool CMonitor::underlayBlurredOver(PHLWINDOW window, const CBox& hole) {
    static auto PBLUR = CConfigValue<Config::INTEGER>("decoration:blur:enabled");
    if (!*PBLUR)
        return false;

    // the renderer's order (renderWorkspaceWindows): tiled windows, then floating ones as stacked, pinned ones last
    const auto& WINDOWS        = Desktop::windowState()->windows();
    const auto  VIDEO_AT       = std::ranges::find(WINDOWS, window);
    const bool  VIDEO_FLOATING = window->isFloating() && !(window->m_state & WINDOW_STATE_PINNED) && VIDEO_AT != WINDOWS.end();

    for (auto it = WINDOWS.begin(); it != WINDOWS.end(); ++it) {
        const auto& w = *it;
        // only what is drawn here: a window on a hidden workspace overlaps in geometry alone
        if (w == window || !w->mapped() || w->isHidden() || !w->alphaNonZero() || !w->presentation().visibleOn(m_self.lock()))
            continue;

        // drawn under the video's window, so not over its hole: a tiled one under a floating one, or a floating one below it
        if (VIDEO_FLOATING && (!w->isFloating() || (!(w->m_state & WINDOW_STATE_PINNED) && it < VIDEO_AT)))
            continue;

        if (w->m_ruleApplicator->noBlur().valueOrDefault() || !w->getFullWindowBoundingBox().overlaps(hole))
            continue;

        return true;
    }

    for (const auto LAYER : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY}) {
        for (auto const& ls : m_layerSurfaceLayers[LAYER]) {
            if (!ls || !ls->m_ruleApplicator->blur().valueOrDefault())
                continue;

            if (const auto BOX = ls->surfaceLogicalBox(); BOX && BOX->overlaps(hole))
                return true;
        }
    }

    return false;
}

std::optional<Aquamarine::COutputState::SBufferPlacement> CMonitor::underlayPlacement(PHLWINDOW window, SP<CWLSurfaceResource> video) {
    const auto MAINBOX = window->wlSurface()->getSurfaceBoxGlobal();
    if (!MAINBOX)
        return std::nullopt;

    // a window's content may be its main surface
    Vector2D pos = MAINBOX->pos();
    if (video != window->wlSurface()->resource()) {
        if (!video->m_role || video->m_role->role() != SURFACE_ROLE_SUBSURFACE)
            return std::nullopt;

        const auto SUBSURFACE = sc<CSubsurfaceRole*>(video->m_role.get())->m_subsurface.lock();
        if (!SUBSURFACE)
            return std::nullopt;

        // its position through all its parents: Firefox's video is a grandchild of the main surface
        pos += SUBSURFACE->posRelativeToParent();
    }

    const auto PLACEMENT = placementAt(video, CBox{pos, video->m_current.size});
    if (!PLACEMENT)
        return std::nullopt;

    // what appledrm's planes scale: at most 4x up (2x before linux-asahi r253, whose test refuses more) and 4x down,
    // and at least 32x32 on the screen
    const auto& SRC = PLACEMENT->source;
    const auto& DST = PLACEMENT->destination;
    if (DST.w < 32 || DST.h < 32 || DST.w > SRC.w * 4 || DST.h > SRC.h * 4 || DST.w * 4 < SRC.w || DST.h * 4 < SRC.h)
        return std::nullopt;

    return PLACEMENT;
}

// the surface's part outside its opaque region, in output pixels at its place: each edge through one rounding, so it
// and the hole's rest tile the place
CRegion CMonitor::underlayComposited(SP<CWLSurfaceResource> surface, const Aquamarine::COutputState::SBufferPlacement& placement) {
    const auto SIZE = surface->m_current.size;
    if (surface->fullyOpaque() || SIZE.x <= 0 || SIZE.y <= 0)
        return {};

    const auto& DST   = placement.destination;
    const auto  EDGEX = [&DST, &SIZE](double x) { return std::round(DST.x + x * DST.w / SIZE.x); };
    const auto  EDGEY = [&DST, &SIZE](double y) { return std::round(DST.y + y * DST.h / SIZE.y); };

    CRegion     out;
    CRegion{CBox{{}, SIZE}}.subtract(surface->m_current.opaque).forEachRect([&out, &EDGEX, &EDGEY](const auto& r) {
        const double X0 = EDGEX(r.x1), X1 = EDGEX(r.x2), Y0 = EDGEY(r.y1), Y1 = EDGEY(r.y2);
        if (X1 > X0 && Y1 > Y0)
            out.add(CBox{X0, Y0, X1 - X0, Y1 - Y0});
    });
    return out;
}

// the composite is colour-managed by the shader, the video by the DCP alone: it takes a YCbCr
// layer as SDR, with the primaries its encoding implies and BT.709's transfer function
bool CMonitor::underlayBlockedByCM(PHLWINDOW window, SP<CWLSurfaceResource> video, const Aquamarine::COutputState::SBufferPlacement& placement) {
    const bool HAS_DESCRIPTION = video->m_colorManagement.valid() && video->m_colorManagement->hasImageDescription();
    if (HAS_DESCRIPTION && video->m_colorManagement->isHDR())
        return true;

    // an ICC profile reaches the composite only
    if (m_imageDescription->value().icc.present)
        return true;

    // a window's RGB content reaches the DCP as is: in the output's description, or in one whose primaries alone differ,
    // which the output's CTM converts (render:non_shader_cm). The CTM takes the whole frame and the composite then skips
    // its CM, as for a fullscreen window: every other window shown must be in the same description
    const auto ATTRS = video->m_current.buffer ? video->m_current.buffer->dmabuf() : Aquamarine::SDMABUFAttrs{};
    if (ATTRS.success && !NFormatUtils::isFormatYUV(ATTRS.format)) {
        static auto PNONSHADER = CConfigValue<Config::INTEGER>("render:non_shader_cm");
        const auto  SOURCE     = underlayContentDescription(window, video);
        if (SOURCE == m_imageDescription)
            return false;

        if (*PNONSHADER == CM_NS_IGNORE || !canNoShaderCM(SOURCE, true))
            return true;

        for (auto const& w : Desktop::windowState()->windows()) {
            if (!w->mapped() || w->isHidden() || !w->wlSurface() || !w->wlSurface()->resource() || !w->presentation().intersectsMonitor(m_self.lock()))
                continue;

            const auto SURF = w->wlSurface()->resource()->findWithCM();
            if ((SURF ? CImageDescription::from(SURF->m_colorManagement->imageDescription()) : getDefaultImageDescription()) != SOURCE)
                return true;
        }

        return false;
    }

    const auto& DESCRIPTION = HAS_DESCRIPTION ? video->m_colorManagement->imageDescription() : getDefaultImageDescription()->value();
    switch (DESCRIPTION.transferFunction) {
        case CM_TRANSFER_FUNCTION_SRGB:
        case CM_TRANSFER_FUNCTION_GAMMA22:
        case CM_TRANSFER_FUNCTION_BT1886: break;
        default: return true;
    }

    // which primaries the DCP takes for BT.601 (525 or 625 lines) is not known
    switch (placement.ycbcrEncoding) {
        case Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT709: return DESCRIPTION.getPrimaries() != NColorManagement::getPrimaries(CM_PRIMARIES_SRGB);
        case Aquamarine::AQ_OUTPUT_YCBCR_ENCODING_BT2020: return DESCRIPTION.getPrimaries() != NColorManagement::getPrimaries(CM_PRIMARIES_BT2020);
        default: return true;
    }
}

// what a window's content is in: its own description, else its tree's (findWithCM, as for a fullscreen window), else the default
PImageDescription CMonitor::underlayContentDescription(PHLWINDOW window, SP<CWLSurfaceResource> content) {
    if (content->m_colorManagement.valid() && content->m_colorManagement->hasImageDescription())
        return CImageDescription::from(content->m_colorManagement->imageDescription());

    const auto SURF = window && window->wlSurface() && window->wlSurface()->resource() ? window->wlSurface()->resource()->findWithCM() : nullptr;
    return SURF ? CImageDescription::from(SURF->m_colorManagement->imageDescription()) : getDefaultImageDescription();
}

bool CMonitor::ensureUnderlaySwapchain() {
    if (!m_underlay.swapchain) {
        const auto BACKEND = m_output->getBackend();
        if (!BACKEND || !BACKEND->preferredAllocator())
            return false;

        const auto ALLOCATOR = BACKEND->preferredAllocator();

        const auto PRIMARY   = BACKEND->getPrimary();
        m_underlay.swapchain = Aquamarine::CSwapchain::create(ALLOCATOR, PRIMARY ? PRIMARY.lock() : BACKEND);
        if (!m_underlay.swapchain)
            return false;
    }

    const auto& OPTIONS = m_underlay.swapchain->currentOptions();
    if (OPTIONS.format == DRM_FORMAT_ARGB8888 && OPTIONS.scanout && OPTIONS.length == 3 && OPTIONS.size == m_pixelSize)
        return true;

    // ARGB8888 by name, for its 8-bit alpha, in a layout the output takes; the test checks it on the overlay plane
    return m_underlay.swapchain->reconfigure(Aquamarine::SSwapchainOptions{
        .length        = 3,
        .size          = m_pixelSize,
        .format        = DRM_FORMAT_ARGB8888,
        .scanout       = true,
        .scanoutOutput = m_output,
    });
}

bool CMonitor::prepareUnderlay(bool commit) {
    const auto LEAVE = [this] {
        const bool WAS_ON = m_underlay.entered;
        leaveUnderlay();

        // the fullscreen CTM may apply again, before the composite renders for it
        if (WAS_ON)
            m_colorController->apply();

        return false;
    };

    // a frame committed later (render:new_render_scheduling's) composites on the primary
    SUnderlayFound found;
    if (!commit || isUnderlayBlocked(false, &found))
        return LEAVE();

    // isUnderlayBlocked() found it, with a surface to take, and placed it, in this frame: no client event comes between
    // this and commitUnderlay(), so what it judged holds through the commit
    const auto& CANDIDATE  = found.candidate;
    const auto  PCANDIDATE = CANDIDATE.window;
    const auto  PVIDEO     = CANDIDATE.surface;
    const auto& PLACEMENT  = found.placement;
    const auto  ATTRS      = PVIDEO->m_current.buffer->dmabuf();
    if (!PLACEMENT || !ensureUnderlaySwapchain()) {
        LOG(Log::ERR, "prepareUnderlay: no overlay swapchain for {}", m_name);
        m_underlayFailedOn = {.surface   = PVIDEO,
                              .format    = ATTRS.format,
                              .modifier  = ATTRS.modifier,
                              .placement = PLACEMENT.value_or(Aquamarine::COutputState::SBufferPlacement{}),
                              .at        = Time::steadyNow()};
        return LEAVE();
    }

    const bool ENTERING = !m_underlay.entered;
    if (ENTERING) {
        // a direct scan-out left before this (handleDSleave): the monitor's format is the composite's
        m_prevDrmFormat    = m_drmFormat;
        m_underlay.entered = true;
    }

    // tested on entry, and when the video, its layout or its place changes
    const bool NEEDS_TEST =
        ENTERING || m_underlay.surface != PVIDEO || m_underlay.format != ATTRS.format || m_underlay.modifier != ATTRS.modifier || m_underlay.placement != *PLACEMENT;

    const auto PREVIOUS  = m_underlay.placement;
    m_underlay.surface   = PVIDEO;
    m_underlay.window    = PCANDIDATE;
    m_underlay.video     = CANDIDATE.video;
    m_underlay.format    = ATTRS.format;
    m_underlay.modifier  = ATTRS.modifier;
    m_underlay.placement = *PLACEMENT;

    // a window's content not declared opaque all over: that part composited over it, the hole the rest
    const auto COMPOSITED = CANDIDATE.video || PCANDIDATE->contentOpaque(PVIDEO) ? CRegion{} : underlayComposited(PVIDEO, *PLACEMENT);
    bool       reshaped   = false;
    if (!pixman_region32_equal(COMPOSITED.pixman(), m_underlay.composited.pixman())) {
        m_underlay.composited = COMPOSITED;
        reshaped              = true;
    }

    // a window's content: the hole's corners as the renderer rounds the surface (ElementRenderer: the window's, less one).
    // A window's video reaching its window's corners: the hole is the window's rounded shape, cut to the video
    const auto  SHAPE         = CANDIDATE.video && CANDIDATE.windowed ? underlayCorners(PCANDIDATE, PLACEMENT->destination) : CBox{};
    const bool  ROUNDED       = !CANDIDATE.video || !SHAPE.empty();
    const auto  ROUND         = ROUNDED ? (PCANDIDATE->presentation().rounding() * sc<float>(m_scale)).inset(1.F) : Math::SCornerRadii{};
    const float ROUNDINGPOWER = ROUNDED ? PCANDIDATE->presentation().roundingPower() : 2.F;
    if (ROUND != m_underlay.round || ROUNDINGPOWER != m_underlay.roundingPower || SHAPE != m_underlay.shape) {
        m_underlay.round         = ROUND;
        m_underlay.roundingPower = ROUNDINGPOWER;
        m_underlay.shape         = SHAPE;
        reshaped                 = true;
    }

    // the corners and the composited part are cut to the hole, and both follow a window that moves: what they change lies
    // where the hole was and where it is
    if (reshaped) {
        if (PREVIOUS.destination.empty() || PLACEMENT->destination.empty())
            m_damage.damageEntire();
        else {
            m_damage.damage(PREVIOUS.destination.copy().expand(1));
            m_damage.damage(PLACEMENT->destination.copy().expand(1));
        }
    }

    if (NEEDS_TEST) {
        if (m_drmFormat != ATTRS.format) {
            m_output->state->setFormat(ATTRS.format);
            m_drmFormat = ATTRS.format;
        }

        m_output->state->setBuffer(PVIDEO->m_current.buffer.m_buffer);
        m_output->state->setBufferPlacement(*PLACEMENT);
        m_output->state->resetExplicitFences();

        // the buffer the frame renders into next: the test needs its layout, not its contents
        const auto OVERLAY = m_underlay.swapchain->next(nullptr);
        m_underlay.swapchain->rollback();
        m_output->state->setOverlayBuffer(OVERLAY);

        if (!OVERLAY || !m_state.test()) {
            LOG(Log::DEBUG, "prepareUnderlay: the test failed for {} (format {}, modifier {:x})", m_name, NFormatUtils::drmFormatName(ATTRS.format), ATTRS.modifier);
            underlayFailed();
            return LEAVE();
        }

        // the hole follows the video's place: the overlay renders again where it was and where it is, its rounded corners
        // and a content's composited part inside its box (entering damages it all). In the same place too (another layout
        // of the same surface, or another surface, whose commit need not have damaged what the overlay drew there): the
        // test has staged the overlay's next buffer, and a frame without damage would flip the video alone, or skip, and
        // leave that buffer to go out undrawn. The ring adds what the buffer's age asks for
        if (PREVIOUS.destination.empty() || PLACEMENT->destination.empty())
            m_damage.damageEntire();
        else {
            if (PREVIOUS != *PLACEMENT)
                m_damage.damage(PREVIOUS.destination.copy().expand(1));
            m_damage.damage(PLACEMENT->destination.copy().expand(1));
        }

        // a hole off the output damages nothing, and the tested frame must render all the same
        if (!m_damage.hasChanged())
            m_damage.damageEntire();
    }

    if (ENTERING) {
        LOG(Log::DEBUG, "Entered an underlay ({}) to {:x}: \"{}\"", CANDIDATE.video ? "video" : "window content", rc<uintptr_t>(PCANDIDATE.get()), PCANDIDATE->metadata().title());

        // a video's composite takes its CM from the shader, not a fullscreen CTM, which would also hit the video; a window's
        // content and the composite take the CTM if it needs one. Set before the render
        m_colorController->invalidate();
        m_colorController->apply();
        m_damage.damageEntire();
    }

    return true;
}

bool CMonitor::commitUnderlay(std::optional<CDamageRing::CTransaction> damage) {
    const auto PCANDIDATE = m_underlay.window.lock();
    const auto PVIDEO     = m_underlay.surface.lock();

    // prepareUnderlay(), the render and this run in one go, with no client event between
    if (!PCANDIDATE || !PVIDEO || !PVIDEO->m_current.buffer) {
        LOG(Log::ERR, "commitUnderlay: the video went away during the frame");
        if (damage)
            damage->rollback();
        leaveUnderlay();
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_RENDER_MONITOR);
        return false;
    }

    auto       PBUFFER = PVIDEO->m_current.buffer.m_buffer;
    const auto ATTRS   = PBUFFER->dmabuf();

    // the video on the primary, under the overlay the frame went into (endRender() set it, with its fence)
    if (m_drmFormat != ATTRS.format) {
        m_output->state->setFormat(ATTRS.format);
        m_drmFormat = ATTRS.format;
    }

    m_output->state->setBuffer(PBUFFER);
    m_output->state->setBufferPlacement(m_underlay.placement);
    m_output->state->resetExplicitFences(); // a client's committed buffer is ready to read

    // a placed buffer is not in output pixels: all of it
    m_output->state->clearDamage();
    m_output->state->addDamage(CBox{{}, PVIDEO->m_current.bufferSize});

    m_colorController->apply();

    // the video is not drawn, so its frame and feedback go out here, as in a direct scan-out
    presentScanout(PVIDEO, Time::steadyNow(), false);

    COutputCommitCoordinator::SFrame frame{
        .kind             = COutputCommitCoordinator::FRAME_UNDERLAY,
        .damage           = std::move(damage),
        .scanoutCandidate = PCANDIDATE,
        .vrr              = m_vrrActive,
    };

    if (m_commitCoordinator->submit(std::move(frame)) == COutputCommitCoordinator::SUBMIT_FAILED) {
        LOG(Log::TRACE, "commitUnderlay: the commit failed");
        return false;
    }

    // keep the client's buffer while KMS scans it out, as attemptDirectScanout()
    if (!PBUFFER->lockedByBackend || PBUFFER->m_hlEvents.backendRelease)
        return true;

    PBUFFER->lock();
    PBUFFER->onBackendRelease([wb = WP<IHLBuffer>{PBUFFER}] {
        if (wb)
            wb->unlock();
    });

    return true;
}

static Time::steady_dur refreshPeriod(float hz) {
    return std::chrono::duration_cast<Time::steady_dur>(std::chrono::duration<double>(1.0 / std::max(sc<double>(hz), 1.0)));
}

// a frame that flips nothing (a skipped underlay frame, or a direct scan-out of the buffer already on the plane) has no
// presentation to pace the clients: answered at once, Firefox commits its next frame request at once (about 5,500
// skipped underlay frames a second, build 4; 5,000 round trips a second on a scanned-out 30 fps video). What a flip
// would send goes out a refresh after the last presentation or the last such answer
void CMonitor::scheduleSkippedFrameEvents() {
    if (m_skippedFrame.timer && m_skippedFrame.timer->armed())
        return;

    const auto NOW = Time::steadyNow();
    const auto DUE = m_skippedFrame.last + refreshPeriod(m_refreshRate);

    if (!m_skippedFrame.timer) {
        m_skippedFrame.timer = makeShared<EventLoop::CEventLoopTimer>(
            std::nullopt,
            [self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
                if (const auto MON = self.lock())
                    MON->sendSkippedFrameEvents();
            },
            nullptr);
        EventLoop::mgr()->addTimer(m_skippedFrame.timer);
    }

    // after an idle the refresh is long past and the answer goes at once: the first two of a burst may then fall within
    // one refresh, and the client draws one frame more than the panel shows
    m_skippedFrame.timer->updateTimeout(DUE > NOW ? DUE - NOW : Time::steady_dur{0});
}

void CMonitor::sendSkippedFrameEvents() {
    const auto NOW    = Time::steadyNow();
    const auto PERIOD = refreshPeriod(m_refreshRate);
    const auto DUE    = m_skippedFrame.last + PERIOD;

    // on the refresh's grid: the timer's delay does not add up from one to the next. Not yet due: a flip came since
    m_skippedFrame.last = NOW >= DUE && NOW - DUE < PERIOD ? DUE : NOW;

    // a direct scan-out's: the surface's frame events and feedback, as attemptDirectScanout() answered them at once
    if (const auto SCANOUT = m_skippedFrame.scanout.lock(); SCANOUT) {
        presentScanout(SCANOUT, NOW, true);
        if (const auto MAIN = m_skippedFrame.scanoutMain.lock(); MAIN)
            MAIN->frame(NOW);
        PROTO::presentation->tagQueued(m_self.lock(), 0, m_tearingState.activelyTearing, m_vrrActive);
    }

    // an underlay's: the video's feedback and its containers' frame events, as commitUnderlay() answers them; every
    // client's frame events
    if (m_skippedFrame.underlay) {
        const auto PVIDEO = m_underlay.surface.lock();
        if (PVIDEO && m_underlay.entered)
            presentScanout(PVIDEO, NOW, false);

        sendFrameEvents(NOW);
    }

    m_skippedFrame.underlay = false;
    m_skippedFrame.scanout.reset();
    m_skippedFrame.scanoutMain.reset();

    if (!std::exchange(m_skippedFrame.composed, false))
        return;

    // a composed one's: what a presentation releases (FIFO barriers, timed commits, max_fps's grid), then the frame asked
    // for since
    m_events.presented.emit(m_skippedFrame.last);

    if (m_output && m_output->needsFrame)
        scheduleFrame(Aquamarine::IOutput::AQ_SCHEDULE_NEEDS_FRAME);
}

void CMonitor::leaveUnderlay() {
    const bool OVERLAY_PENDING = m_output && (m_output->state->state().committed & Aquamarine::COutputState::AQ_OUTPUT_STATE_OVERLAY_BUFFER);
    if (!m_underlay.entered && !m_underlay.active && !OVERLAY_PENDING)
        return;

    // off with the next commit, the composite's on the primary, which draws what the overlay showed
    if (m_underlay.active || OVERLAY_PENDING)
        m_output->state->setOverlayBuffer(nullptr);

    const bool ENTERED = m_underlay.entered;

    // aquamarine keeps the buffer the overlay scans out until the plane goes off. The overlay's buffers outlive the leave
    // (a menu or a popup over the video leaves and comes back, each time a reallocation of the output's size): they go
    // UNDERLAY_KEEP later if no underlay came back, or at a modeset. Their contents are stale then: entering damages all
    auto SWAPCHAIN = std::move(m_underlay.swapchain);
    m_underlay     = {};
    if (SWAPCHAIN) {
        m_underlay.swapchain = std::move(SWAPCHAIN);
        if (!m_underlayRelease) {
            m_underlayRelease = makeShared<EventLoop::CEventLoopTimer>(
                std::nullopt,
                [self = m_self](SP<EventLoop::CEventLoopTimer>, void*) {
                    if (const auto MON = self.lock(); MON && !MON->m_underlay.entered)
                        MON->m_underlay.swapchain.reset();
                },
                nullptr);
            EventLoop::mgr()->addTimer(m_underlayRelease);
        }
        m_underlayRelease->updateTimeout(UNDERLAY_KEEP);
    }

    if (!ENTERED)
        return;

    LOG(Log::DEBUG, "Left a video underlay.");

    // the composite's format back, as handleDSleave()
    if (m_output->state->state().drmFormat != m_prevDrmFormat)
        m_output->state->setFormat(m_prevDrmFormat);

    m_drmFormat = m_prevDrmFormat;
    m_colorController->invalidate(); // recalc fs settings
    m_blurFBDirty = true;
    m_damage.damageEntire();
    m_state.updateSwapchain();
}

void CMonitor::underlayFailed() {
    m_underlayFailedOn = {.surface = m_underlay.surface, .format = m_underlay.format, .modifier = m_underlay.modifier, .placement = m_underlay.placement, .at = Time::steadyNow()};
}
