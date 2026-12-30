#pragma once

#include "../defines.hpp"
#include <vector>
#include "../SharedDefs.hpp"
#include "../helpers/MiscFunctions.hpp"
#include <array>
#include <span>
#include "../helpers/AnimatedVariable.hpp"
#include "../helpers/CMType.hpp"
#include "IMonitorArrangeable.hpp"
#include "IMonitorQueryable.hpp"
#include "MonitorTypes.hpp"

#include "MonitorZoomController.hpp"
#include "../render/Texture.hpp"
#include "MonitorResources.hpp"
#include "../helpers/time/Timer.hpp"
#include "../helpers/math/Math.hpp"
#include "../helpers/math/CornerRadii.hpp"
#include "../desktop/reserved/ReservedArea.hpp"
#include <optional>
#include "../helpers/cm/ColorManagement.hpp"
#include "../helpers/signal/Signal.hpp"
#include "DamageRing.hpp"
#include <aquamarine/output/Output.hpp>
#include <aquamarine/allocator/Swapchain.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <sys/types.h>

#include "../helpers/TransferFunction.hpp"
#include "../config/shared/monitor/MonitorRule.hpp"

class CSyncTimeline;
class CWLSurfaceResource;
namespace EventLoop {
    class CEventLoopTimer;
}

namespace Monitor {
    class CMonitorResources;
    class CMonitorFrameScheduler;
    class COutputCommitCoordinator;
    class CMonitorColorController;
    class CMonitorWindowTransaction;
    class CMonitor;

    enum eWorkspaceChangeProps : uint8_t {
        WORKSPACE_CHANGE_UNKNOWN             = 0,
        WORKSPACE_CHANGE_INTERNAL            = 1 << 0,
        WORKSPACE_CHANGE_NO_MOUSE_MOVE       = 1 << 1,
        WORKSPACE_CHANGE_NO_FOCUS            = 1 << 2,
        WORKSPACE_CHANGE_WINDOW_FOCUS_CHANGE = 1 << 3,
    };

    class CMonitorState {
      public:
        CMonitorState(CMonitor* owner);
        ~CMonitorState() = default;

        bool commit();
        bool test();
        bool updateSwapchain();
        void applyModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);
        void applyCustomModeWithSwapchain(const SP<Aquamarine::SOutputMode>& mode);

      private:
        void      ensureBufferPresent();

        CMonitor* m_owner = nullptr;
    };

    class CMonitor : public IMonitorQueryable, public IMonitorArrangeable {
      public:
        CMonitor(SP<Aquamarine::IOutput> output);
        virtual ~CMonitor() override;

        Vector2D                    m_position         = Vector2D(-1, -1); // means unset
        Vector2D                    m_xwaylandPosition = Vector2D(-1, -1); // means unset
        Vector2D                    m_size             = Vector2D(0, 0);
        Vector2D                    m_pixelSize        = Vector2D(0, 0);
        Vector2D                    m_transformedSize  = Vector2D(0, 0);

        MONITORID                   m_id                     = MONITOR_INVALID;
        PHLWORKSPACE                m_activeWorkspace        = nullptr;
        PHLWORKSPACE                m_activeSpecialWorkspace = nullptr;
        float                       m_scale                  = 1; // real scale

        std::string                 m_name             = "";
        std::string                 m_description      = "";
        std::string                 m_shortDescription = "";

        Desktop::CReservedArea      m_reservedArea;
        Desktop::CReservedArea      m_lastAnnouncedReservedArea;

        CMonitorState               m_state;
        CDamageRing                 m_damage;

        SP<Aquamarine::IOutput>     m_output;
        float                       m_refreshRate     = 60; // Hz
        int                         m_forceFullFrames = 0;
        bool                        m_scheduledRecalc = false;
        wl_output_transform         m_transform       = WL_OUTPUT_TRANSFORM_NORMAL;
        float                       m_xwaylandScale   = 1.f;

        SP<Aquamarine::SOutputMode> m_currentMode;
        SP<Aquamarine::CSwapchain>  m_cursorSwapchain;
        uint32_t                    m_drmFormat = DRM_FORMAT_INVALID;

        CMonitorZoomController      m_zoomController;

        bool                        m_dpmsStatus       = true;
        bool                        m_vrrActive        = false; // this can be TRUE even if VRR is not active in the case that this display does not support it.
        bool                        m_enabled10bit     = false; // as above, this can be TRUE even if 10 bit failed.
        NCMType::eCMType            m_cmType           = NCMType::CM_SRGB;
        NTransferFunction::eTF      m_sdrEotf          = NTransferFunction::TF_DEFAULT;
        float                       m_sdrSaturation    = 1.0f;
        float                       m_sdrBrightness    = 1.0f;
        float                       m_sdrMinLuminance  = 0.2f;
        int                         m_sdrMaxLuminance  = 80;
        bool                        m_createdByUser    = false;
        bool                        m_isUnsafeFallback = false;

        bool                        m_pendingFrame    = false; // if we schedule a frame during rendering, reschedule it after
        bool                        m_renderingActive = false;

        CTimer                      m_lastPresentationTimer;

        bool                        m_isBeingLeased = false;

        Config::CMonitorRule        m_activeMonitorRule;

        SP<Render::ITexture>        m_splash;
        SP<Render::ITexture>        m_background;

        // explicit sync
        Hyprutils::OS::CFileDescriptor m_inFence; // TODO: remove when aq uses CFileDescriptor

        PHLMONITORREF                  m_self;

        UP<CMonitorFrameScheduler>     m_frameScheduler;
        UP<COutputCommitCoordinator>   m_commitCoordinator;
        UP<CMonitorColorController>    m_colorController;
        UP<CMonitorWindowTransaction>  m_windowTransaction;

        // mirroring
        PHLMONITORREF              m_mirrorOf;
        std::vector<PHLMONITORREF> m_mirrors;

        // ctm
        Mat3x3 m_ctm = Mat3x3::identity();

        // for tearing
        PHLWINDOWREF m_solitaryClient;

        // for direct scanout
        PHLWINDOWREF m_lastScanout;
        bool m_directScanoutIsActive    = false; // for cleanup logic. m_lastScanout.expired() can become true before the DS cleanup if client crashes/exits while DS is active.
        bool m_scanoutNeedsCursorUpdate = false;

        // direct scan-out frames since the start: committed, or with the buffer on the plane unchanged (no flip)
        struct {
            uint64_t flipped   = 0;
            uint64_t unchanged = 0;
        } m_scanoutFrames;

        // for the underlay: a fullscreen window's video, or with render:underlay 2 a window's content, on the primary plane,
        // the rest of the frame composited over it on an overlay plane, with a hole where it shows
        struct {
            WP<CWLSurfaceResource>                     surface;      // the video, or the window's content
            PHLWINDOWREF                               window;       // its window
            bool                                       video = true; // a fullscreen window's video, not a window's content
            Math::SCornerRadii                         round;        // the hole's corners, in output pixels, as the surface's
            float                                      roundingPower = 2.F;
            CBox                                       shape;                         // a window's video at its window's corners: the window's box, in output pixels
            CRegion                                    composited;                    // in output pixels: the content's part not declared opaque, composited over it
            Aquamarine::COutputState::SBufferPlacement placement;                     // its place on the primary, as last tested
            uint32_t                                   format   = DRM_FORMAT_INVALID; // its buffer's layout, as last tested
            uint64_t                                   modifier = DRM_FORMAT_MOD_INVALID;
            SP<Aquamarine::CSwapchain>                 swapchain;            // the overlay's buffers, which the frame renders into
            bool                                       entered      = false; // from the first underlay frame to the leave: the primary is in the video's format
            bool                                       active       = false; // the overlay plane is on
            bool                                       videoDamaged = false; // a new video buffer since the last commit
        } m_underlay;
        SP<EventLoop::CEventLoopTimer> m_underlayRelease; // the overlay's buffers go a while after the leave

        // a frame that flips nothing (an underlay's video, or a direct scan-out's buffer, unchanged): no presentation paces
        // the clients, so what a flip would answer goes out a refresh after the last presentation or the last such answer
        struct {
            Time::steady_tp                last;             // the last such answer, or the last presentation
            SP<EventLoop::CEventLoopTimer> timer;            // armed while an answer waits
            bool                           underlay = false; // an underlay frame: the clients' frame events and the video's feedback
            WP<CWLSurfaceResource>         scanout;          // a direct scan-out's surface: its frame events and feedback
            WP<CWLSurfaceResource>         scanoutMain;      // and, under a scanned-out video, its window's main surface's frame events
            bool                           composed = false; // a composed frame, answered already: until its refresh no other is, as with a flip pending
        } m_skippedFrame;

        // underlay frames since the start: the overlay rendered, or the primary flipped alone (the video's damage only)
        struct {
            uint64_t rendered  = 0;
            uint64_t videoOnly = 0;
            uint64_t skipped   = 0; // a video commit with no new buffer: no flip
        } m_underlayFrames;

        // composited frames since the start: drawn straight into the output's buffer (render:direct_composite), or into
        // the work buffer and copied; or skipped, with no damage and nothing to commit (no flip)
        struct {
            uint64_t direct  = 0;
            uint64_t copied  = 0;
            uint64_t skipped = 0;
        } m_compositeFrames;

        // render:cm_hdr_headroom: in HDR the metadata's MaxCLL follows the HDR content shown: SDR white with none, so a
        // panel that lights highlights by it (mini-LED) keeps its backlight at the SDR level; the content's peak while
        // some is drawn, reached by a geometric ramp. In headroom over SDR white (1: none)
        struct {
            float           request = 0; // the largest peak the HDR content shown asks for at this frame, nits (0: none)
            float           origin = 1.F, target = 1.F, current = 1.F;
            float           duration = 0; // the ramp's, in seconds
            Time::steady_tp start;
            Time::steady_tp lastSeen; // the last frame with HDR content
        } m_hdrHeadroom;
        SP<EventLoop::CEventLoopTimer> m_hdrHeadroomTimer; // the ramp down's start, after the hold
        bool                           hdrHeadroomApplies();
        void                           hdrHeadroomRequest(const NColorManagement::SImageDescription& desc);
        void                           hdrHeadroomFrame();   // a frame begins: the request from the content shown, the ramp advanced
        void                           hdrHeadroomStep();    // the ramp advanced; damages the monitor on a step, schedules its frames
        uint16_t                       hdrHeadroomMaxCLL();  // the MaxCLL to send: SDR white times the headroom now
        float                          hdrCeiling();         // the PQ level of the panel's peak at the brightness now (0: n/a)
        void                           onBacklightChanged(); // the brightness moved: the HDR description's ceiling with it
        bool                           hdrHeadroomPending(); // a ramp step not yet sent

        // for special fade/blur
        PHLANIMVAR<float> m_specialFade;
        PHLANIMVAR<float> m_specialDim;
        PHLANIMVAR<float> m_specialBlur;

        // for dpms off anim
        PHLANIMVAR<float> m_dpmsBlackOpacity;

        PHLANIMVAR<float> m_cursorZoom;

        // for fading in the wallpaper because it doesn't happen instantly (it's loaded async)
        PHLANIMVAR<float> m_backgroundOpacity;

        // for initial zoom anim
        PHLANIMVAR<float> m_zoomAnimProgress;

        struct {
            bool canTear         = false;
            bool nextRenderTorn  = false;
            bool activelyTearing = false;

            bool busy                    = false;
            bool frameScheduledWhileBusy = false;
        } m_tearingState;

        struct {
            CSignalT<>                commit;
            CSignalT<>                destroy;
            CSignalT<>                connect;
            CSignalT<>                disconnect;
            CSignalT<>                dpmsChanged;
            CSignalT<>                modeChanged;
            CSignalT<>                imageDescriptionChanged;
            CSignalT<Time::steady_tp> presented;
        } m_events;

        std::array<std::vector<PHLLSREF>, 4> m_layerSurfaceLayers;

        // keep in sync with socket1 output
        enum eDSBlockReason : uint16_t {
            DS_OK = 0,

            DS_BLOCK_UNKNOWN         = (1 << 0),
            DS_BLOCK_USER            = (1 << 1),
            DS_BLOCK_WINDOWED        = (1 << 2),
            DS_BLOCK_CONTENT         = (1 << 3),
            DS_BLOCK_MIRROR          = (1 << 4),
            DS_BLOCK_RECORD          = (1 << 5),
            DS_BLOCK_SW              = (1 << 6),
            DS_BLOCK_CANDIDATE       = (1 << 7),
            DS_BLOCK_SURFACE         = (1 << 8),
            DS_BLOCK_TRANSFORM       = (1 << 9),
            DS_BLOCK_DMA             = (1 << 10),
            DS_BLOCK_FAILED          = (1 << 11),
            DS_BLOCK_CM              = (1 << 12),
            DS_BLOCK_NO_SCREEN_SHARE = (1 << 13),
            DS_BLOCK_FORMAT          = (1 << 14),

            DS_CHECKS_COUNT = 15,
        };

        // keep in sync with socket1 output
        enum eUnderlayBlockReason : uint16_t {
            UL_OK = 0,

            UL_BLOCK_UNKNOWN   = (1 << 0),
            UL_BLOCK_USER      = (1 << 1),
            UL_BLOCK_PLANE     = (1 << 2),
            UL_BLOCK_MIRROR    = (1 << 3),
            UL_BLOCK_RECORD    = (1 << 4),
            UL_BLOCK_SW        = (1 << 5),
            UL_BLOCK_SHADER    = (1 << 6),
            UL_BLOCK_TEARING   = (1 << 7),
            UL_BLOCK_CANDIDATE = (1 << 8),
            UL_BLOCK_SURFACE   = (1 << 9),
            UL_BLOCK_TRANSFORM = (1 << 10),
            UL_BLOCK_FORMAT    = (1 << 11),
            UL_BLOCK_FAILED    = (1 << 12),
            UL_BLOCK_CM        = (1 << 13),
            UL_BLOCK_BLUR      = (1 << 14),
            UL_BLOCK_CLIP      = (1 << 15),

            UL_CHECKS_COUNT = 16,
        };

        // keep in sync with socket1 output
        enum eSolitaryCheck : uint32_t {
            SC_OK = 0,

            SC_UNKNOWN      = (1 << 0),
            SC_NOTIFICATION = (1 << 1),
            SC_LOCK         = (1 << 2),
            SC_WORKSPACE    = (1 << 3),
            SC_WINDOWED     = (1 << 4),
            SC_DND          = (1 << 5),
            SC_SPECIAL      = (1 << 6),
            SC_ALPHA        = (1 << 7),
            SC_OFFSET       = (1 << 8),
            SC_CANDIDATE    = (1 << 9),
            SC_OPAQUE       = (1 << 10),
            SC_TRANSFORM    = (1 << 11),
            SC_OVERLAYS     = (1 << 12),
            SC_FLOAT        = (1 << 13),
            SC_WORKSPACES   = (1 << 14),
            SC_SURFACES     = (1 << 15),
            SC_ERRORBAR     = (1 << 16),
            SC_FADEOUT      = (1 << 17),

            SC_CHECKS_COUNT = 18,
        };

        // keep in sync with socket1 output
        enum eTearingCheck : uint8_t {
            TC_OK = 0,

            TC_UNKNOWN   = (1 << 0),
            TC_NOT_TORN  = (1 << 1),
            TC_USER      = (1 << 2),
            TC_ZOOM      = (1 << 3),
            TC_SUPPORT   = (1 << 4),
            TC_CANDIDATE = (1 << 5),
            TC_WINDOW    = (1 << 6),
            TC_HW_CURSOR = (1 << 7),

            TC_CHECKS_COUNT = 8,
        };

        // methods
        void onConnect(bool noRule);
        void onDisconnect(bool destroy = false);
        void emitReservedChangedIfNeeded();
        void applyCMType(NCMType::eCMType cmType, NTransferFunction::eTF cmSdrEotf);
        void addDamage(const pixman_region32_t* rg);
        void addDamage(const CRegion& rg);
        void addDamage(const CBox& box);
        void scheduleFrame(Aquamarine::IOutput::scheduleFrameReason reason = Aquamarine::IOutput::AQ_SCHEDULE_CLIENT_UNKNOWN);
        // makes sure at least the next n frames are fully rendered
        void         requestFullFrames(int n);
        bool         shouldSkipScheduleFrameOnMouseEvent();
        void         setMirror(const std::string&);
        bool         isMirror();
        float        getDefaultScale();
        void         changeWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag = WORKSPACE_CHANGE_UNKNOWN);
        void         setSpecialWorkspace(const PHLWORKSPACE& pWorkspace, eWorkspaceChangeProps flag = WORKSPACE_CHANGE_UNKNOWN);
        PHLWORKSPACE getCurrentWorkspace();
        void         scheduleDone();
        uint32_t     isSolitaryBlocked(bool full = false);
        void         recheckSolitary();
        uint8_t      isTearingBlocked(bool full = false);
        void         updateSurfaceScaleTransformDetails();
        bool         updateTearing();
        uint16_t     isDSBlocked(bool full = false);
        bool         attemptDirectScanout();
        void         handleDSleave();
        bool         canAttemptDirectScanoutFast() const;
        struct SUnderlayCandidate {
            PHLWINDOW              window;
            SP<CWLSurfaceResource> surface; // null: the window has none to take
            bool                   video    = true;
            bool                   windowed = false; // in a window among others, not fullscreen alone
        };
        struct SUnderlayFound {
            SUnderlayCandidate                                        candidate;
            std::optional<Aquamarine::COutputState::SBufferPlacement> placement;
        };
        // found: on a 0 return, the candidate and its place it judged (prepareUnderlay takes them for the frame)
        uint16_t isUnderlayBlocked(bool full = false, SUnderlayFound* found = nullptr);
        bool     prepareUnderlay(bool commit);                                    // before a frame: true if it renders into the overlay
        bool     commitUnderlay(std::optional<CDamageRing::CTransaction> damage); // after it: the video on the primary, the frame over it
        void     leaveUnderlay();                                                 // the overlay goes off with the next commit
        void     underlayFailed();
        void     presentScanout(SP<CWLSurfaceResource> surface, const Time::steady_tp& when, bool hides); // the answers to a surface on a plane
        void     scheduleSkippedFrameEvents(); // a frame that flipped nothing (m_skippedFrame says whose): its answers at the refresh
        void     sendSkippedFrameEvents();
        bool     canSkipFrame(); // a composed frame would commit the picture already on the screen, and nothing else
        void     skipFrame();
        void     sendFrameEvents(const Time::steady_tp& now);
        bool     isMultiGPU();
        void     setCTM(const Mat3x3& ctm);
        void     onCursorMovedOnMonitor();
        void     setDPMS(bool on);
        bool     shouldUseSoftwareCursors();

        // IMonitorQueryable / IMonitorArrangeable
        virtual MONITORID                   id() const override;
        virtual std::string_view            name() const override;
        virtual std::string_view            description() const override;
        virtual std::string_view            shortDescription() const override;
        virtual bool                        matchesStaticSelector(std::string_view selector) const override;
        virtual Vector2D                    position() const override;
        virtual Vector2D                    size() const override;
        virtual Vector2D                    pixelSize() const override;
        virtual Vector2D                    transformedSize() const override;
        virtual float                       scale() const override;
        virtual Hyprutils::Math::eTransform transform() const override;
        virtual CBox                        logicalBox() const override;
        virtual CBox                        logicalBoxMinusReserved() const override;
        virtual Vector2D                    middle() const override;
        virtual void                        moveTo(const Vector2D& pos) override;
        virtual bool                        enabled() const override;
        virtual bool                        hasOutput() const override;
        virtual SP<Aquamarine::IOutput>     output() const override;
        virtual std::optional<Vector2D>     explicitPosition() const override;
        virtual Config::eAutoDirs           autoDirection() const override;
        virtual Vector2D                    xwaylandPosition() const override;
        virtual float                       xwaylandScale() const override;
        virtual void                        setXWaylandPosition(const Vector2D& pos) override;
        virtual void                        setXWaylandScale(float scale) override;

        //
        bool applyMonitorRule(Config::CMonitorRule&& pMonitorRule);
        bool applyMonitorRuleSoft(Config::CMonitorRule&& pMonitorRule);

        //
        const Mat3x3&                                               getTransformMatrix();
        const Mat3x3&                                               getScaleMatrix();

        void                                                        debugLastPresentation(const std::string& message);

        bool                                                        supportsWideColor();
        bool                                                        supportsHDR();
        float                                                       minLuminance(float defaultValue = 0);
        int                                                         maxLuminance(int defaultValue = 80);
        int                                                         maxAvgLuminance(int defaultValue = 80);
        float                                                       maxFALL();
        float                                                       maxCLL();

        bool                                                        wantsWideColor();
        bool                                                        wantsHDR();

        bool                                                        inHDR();
        bool                                                        inAutoHDR();
        bool                                                        autoHDRFormatPending();
        void                                                        autoHDRFormat();
        bool                                                        gammaRampsInUse();

        std::optional<NColorManagement::PImageDescription>          getFSImageDescription();
        NColorManagement::PImageDescription                         getPreferredImageDescription(const SP<CWLSurfaceResource>& surface);
        NColorManagement::PImageDescription                         getOfferedImageDescription(); // the output's, as clients see it
        int                                                         autoHDRMode();                // render:cm_auto_hdr, its auto resolved for this monitor
        NCMType::eCMType                                            getAutoHDRType();
        bool                                                        offersHDR();
        bool                                                        saysHDR(); // to clients, of the output itself
        bool                                                        prefersHDRFor(PHLWINDOW window);

        NColorManagement::SPCPRimaries                              getMasteringPrimaries();
        NColorManagement::SImageDescription::SPCMasteringLuminances getMasteringLuminances();
        NColorManagement::PImageDescription                         getHDRImageDescription(NCMType::eCMType cmType);

        uint32_t                                                    getPreferredReadFormat();

        bool                                                        needsCM();
        /// Can do CM without shader (forDSmode ? check output image description : check workbuffer image description)
        bool                                canNoShaderCM(bool forDSmode = false);
        bool                                canNoShaderCM(const NColorManagement::PImageDescription& source, bool forDSmode);
        bool                                doesNoShaderCM();

        bool                                m_enabled = false;
        std::optional<bool>                 m_autoHDRFormatRefused; // the depth the output refused autoHDRFormat() (true 10 bits), not tried again until it wants the other

        NColorManagement::PImageDescription m_imageDescription     = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});
        NColorManagement::PImageDescription m_ruleImageDescription = m_imageDescription; // the rule's own, while auto HDR holds the output

        bool                                m_blurFBDirty        = true;
        bool                                m_blurFBShouldRender = false;

        // For the list lookup

        bool operator==(const CMonitor& rhs) {
            return m_position == rhs.m_position && m_size == rhs.m_size && m_name == rhs.m_name;
        }

        bool                                needsACopyFB();
        bool                                needsUnmodifiedCopy();
        bool                                useFP16();
        NColorManagement::PImageDescription workBufferImageDescription();
        WP<Monitor::CMonitorResources>      resources();
        // the current resources without making them: no GL, so callable outside a render pass
        WP<Monitor::CMonitorResources> currentResources();

      private:
        std::optional<Vector2D> m_forceSize;
        uint32_t                m_prevDrmFormat        = DRM_FORMAT_INVALID;
        bool                    m_renderingInitPassed  = false;
        int                     m_zoomAnimFrameCounter = 0;

        // dpms
        SP<EventLoop::CEventLoopTimer> m_dpmsRetryTimer;
        bool                           m_pendingDpmsAnimation        = false;
        int                            m_pendingDpmsAnimationCounter = 0;

        // gpu topology cache
        std::optional<dev_t>           m_cachedAllocatorDRMDev;
        std::optional<dev_t>           m_cachedCompositorDRMDev;
        int                            m_cachedAllocatorDRMFD  = -1;
        int                            m_cachedCompositorDRMFD = -1;
        std::optional<bool>            m_cachedSameGPU;

        void                           updateMatrix();
        Mat3x3                         m_projMatrix;
        Mat3x3                         m_projOutputMatrix;

        void                           setSpecialWorkspaceVisualState(bool active);
        void                           commitDPMSState(bool state);
        void                           scheduleModeRetry();
        void                           clearModeRetry();
        void                           updateVCGTRamps();
        void                           onImageDescriptionChanged();
        bool                           trySetFormat(std::span<const uint32_t> formats);
        bool                           primaryTakes(uint32_t format, uint64_t modifier);

        bool                           m_doneScheduled  = false;
        bool                           m_vcgtRampsSet   = false;
        int                            m_modeRetryCount = 0;
        SP<EventLoop::CEventLoopTimer> m_modeRetryTimer;

        // primaryTakes()'s last answer: the primary plane's formats are fixed
        // for an output, a client's buffer layout changes rarely
        struct {
            uint32_t format   = DRM_FORMAT_INVALID;
            uint64_t modifier = DRM_FORMAT_MOD_INVALID;
            bool     takes    = false;
        } m_primaryTakesCache;

        // a surface's buffer layout whose direct-scanout or underlay test failed: not tried
        // again, as each try moves the swapchain to its format and back
        struct SScanoutFailure {
            WP<CWLSurfaceResource>                     surface;
            uint32_t                                   format   = DRM_FORMAT_INVALID;
            uint64_t                                   modifier = DRM_FORMAT_MOD_INVALID;
            Aquamarine::COutputState::SBufferPlacement placement;
            Time::steady_tp                            at; // an underlay's: when it failed
        };
        SScanoutFailure m_dsFailedOn;
        SScanoutFailure m_underlayFailedOn;

        // a solitary surface, scanned out on the primary plane: scaled to the output if its buffer has another size
        std::optional<Aquamarine::COutputState::SBufferPlacement> solitaryPlacement(PHLWINDOW window, SP<CWLSurfaceResource> surface);
        // a video subsurface over a black fullscreen main surface, scanned out on the primary plane
        std::optional<Aquamarine::COutputState::SBufferPlacement> videoPlacement(PHLWINDOW window, SP<CWLSurfaceResource> video);
        bool                                                      videoBlockedByCM(SP<CWLSurfaceResource> video, const Aquamarine::COutputState::SBufferPlacement& placement);
        // a video at a global logical box, placed on the primary plane
        std::optional<Aquamarine::COutputState::SBufferPlacement> placementAt(SP<CWLSurfaceResource> video, const CBox& box);
        // an underlay's video, anywhere in its window's tree, within the plane's scaling
        std::optional<SUnderlayCandidate>                         underlayCandidate();
        bool                                                      underlayBlurredOver(PHLWINDOW window, const CBox& hole);
        bool                                                      underlayClipped(PHLWINDOW window, const CBox& hole);
        CBox                                                      underlayCorners(PHLWINDOW window, const CBox& hole);
        NColorManagement::PImageDescription                       underlayContentDescription(PHLWINDOW window, SP<CWLSurfaceResource> content);
        std::optional<Aquamarine::COutputState::SBufferPlacement> underlayPlacement(PHLWINDOW window, SP<CWLSurfaceResource> video);
        bool    underlayBlockedByCM(PHLWINDOW window, SP<CWLSurfaceResource> video, const Aquamarine::COutputState::SBufferPlacement& placement);
        CRegion underlayComposited(SP<CWLSurfaceResource> surface, const Aquamarine::COutputState::SBufferPlacement& placement);
        bool    ensureUnderlaySwapchain();

        // Resources
        UP<Monitor::CMonitorResources> m_resources;
        // cached should contain one of predefined descriptions for FP16: sRGB primaries with either linear TF by default and in HDR mode with render:hdr_blend_space = linear,
        // extended sRGB with SDR content's range in HDR mode with render:hdr_blend_space = srgb, or monitor's TF in SDR with render:fp16_sdr_tf = 0
        // avoids lookup for an id when ::from is used
        NColorManagement::PImageDescription m_cachedInternalDescription = NColorManagement::CImageDescription::from(NColorManagement::SImageDescription{});

        struct {
            CHyprSignalListener frame;
            CHyprSignalListener destroy;
            CHyprSignalListener state;
            CHyprSignalListener needsFrame;
            CHyprSignalListener presented;
            CHyprSignalListener commit;
            CHyprSignalListener commitResult;
            CHyprSignalListener backlight;
        } m_listeners;

        int   m_supportsWideColor = 0;
        int   m_supportsHDR       = 0;
        float m_minLuminance      = -1.0f;
        int   m_maxLuminance      = -1;
        int   m_maxAvgLuminance   = -1;
    };
}
