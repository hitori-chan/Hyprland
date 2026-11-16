#include "RectPassElement.hpp"
#include "../Renderer.hpp"
#include <cmath>

CRectPassElement::CRectPassElement(const CRectPassElement::SRectData& data_) : m_data(data_) {
    ;
}

bool CRectPassElement::needsLiveBlur(Render::CRenderContext& ctx) {
    return m_data.color.a < 1.F && m_data.blur && (!m_data.xray || Render::renderer()->blurProviderRequiresLiveBlur());
}

bool CRectPassElement::needsPrecomputeBlur(Render::CRenderContext& ctx) {
    return m_data.color.a < 1.F && m_data.xray && m_data.blur && !Render::renderer()->blurProviderRequiresLiveBlur();
}

std::optional<CBox> CRectPassElement::boundingBox(Render::CRenderContext& ctx) {
    // a hole cut to its window's shape: the hole
    if (m_data.punch && !m_data.clipBox.empty())
        return m_data.clipBox.copy().scale(1.F / ctx.m_data.pMonitor->m_scale).round();

    return m_data.box.copy().scale(1.F / ctx.m_data.pMonitor->m_scale).round();
}

CRegion CRectPassElement::opaqueRegion(Render::CRenderContext& ctx) {
    // a hole hides what is under it as an opaque rect does. One logical pixel in, so the rounding to pixels never hides
    // more than the hole replaces, and a rounded one's corners in by their radius, as a rounded surface's
    if (m_data.punch) {
        const double SCALE = ctx.m_data.pMonitor->m_scale;
        CRegion      hole;
        if (m_data.clipBox.empty())
            hole = m_data.box.copy().scale(1.F / SCALE).expand(-1 - m_data.round.max() / SCALE);
        else {
            // one cut to its window's shape: the hole, one logical pixel in, less the shape's corners
            const auto   SHAPE = m_data.box.copy().scale(1.F / SCALE);
            const double TL    = 1 + m_data.round.topLeft / SCALE;
            const double TR    = 1 + m_data.round.topRight / SCALE;
            const double BR    = 1 + m_data.round.bottomRight / SCALE;
            const double BL    = 1 + m_data.round.bottomLeft / SCALE;
            hole               = CRegion{m_data.clipBox.copy().scale(1.F / SCALE).expand(-1)}
                                     .subtract(CBox{SHAPE.x, SHAPE.y, TL, TL})
                                     .subtract(CBox{SHAPE.x + SHAPE.w - TR, SHAPE.y, TR, TR})
                                     .subtract(CBox{SHAPE.x, SHAPE.y + SHAPE.h - BL, BL, BL})
                                     .subtract(CBox{SHAPE.x + SHAPE.w - BR, SHAPE.y + SHAPE.h - BR, BR, BR});
        }
        // the part the composite draws over the hole (an underlay's content not declared opaque) is not hidden
        if (!m_data.punchExcept.empty())
            hole.subtract(m_data.punchExcept.copy().scale(1.F / SCALE).expand(1));
        return hole;
    }

    if (m_data.color.a < 1.F)
        return CRegion{};

    CRegion rg = boundingBox(ctx)->expand(-std::ceil(std::max(0.F, m_data.round.max()) / ctx.m_data.pMonitor->m_scale));

    if (!m_data.clipBox.empty())
        rg.intersect(m_data.clipBox);

    return rg;
}
