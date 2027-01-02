#pragma once

#include "../helpers/time/Time.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace Monitor {
    // The HDR offered to the fullscreen window under an SDR rule (render:cm_auto_hdr's prefer_*). A client that takes it may
    // draw everything in it, SDR content too (Chromium does), so what it shows decides, once a fullscreen: a picture above
    // SDR white takes the output to HDR and keeps the offer to the end, HDR-encoded ones that stay at SDR white for TRIAL
    // end it, and the client goes back to its SDR buffers. Its pictures stopping for GAP and going on (an ad ends, the video
    // starts) offer it again, REST after the last trial at the earliest, where they ran for STEADY before the gap, at once, or
    // have since: a page that draws now and then stays in SDR.
    class CHDROffer {
      public:
        static constexpr auto TRIAL  = std::chrono::seconds(2);
        static constexpr auto GAP    = std::chrono::milliseconds(500);
        static constexpr auto REST   = std::chrono::seconds(10);
        static constexpr auto STEADY = std::chrono::seconds(1);

        void                  reset() {
            *this = {};
        }

        // an HDR-encoded picture is shown
        void picture(bool aboveWhite, const Time::steady_tp& now) {
            if (aboveWhite)
                m_state = TAKEN;
            else if (m_state == OPEN && now - m_since.emplace(m_since.value_or(now)) >= TRIAL) {
                m_state = ENDED;
                m_ended = now;
            }
        }

        // the client committed a picture. A gap is one between two in SDR: the switch back to its SDR buffers may take a while,
        // and a client that goes on in HDR needs no offer
        void commit(bool hdr, const Time::steady_tp& now) {
            if (m_state != ENDED || hdr)
                return;

            if (!m_lastSDR)
                m_run = now;
            else if (now - *m_lastSDR >= GAP) {
                m_ranOn   = m_ranOn || *m_lastSDR - m_run >= STEADY;
                m_resumed = true;
                m_run     = now;
            }
            m_lastSDR = now;
            if ((m_ranOn || (m_resumed && now - m_run >= STEADY)) && now - m_ended >= REST)
                reset();
        }

        bool taken() const {
            return m_state == TAKEN;
        }

        bool ended() const {
            return m_state == ENDED;
        }

      private:
        enum eState : uint8_t {
            OPEN = 0,
            TAKEN,
            ENDED,
        };

        eState                         m_state = OPEN;
        std::optional<Time::steady_tp> m_since; // the first HDR-encoded picture
        Time::steady_tp                m_ended;
        std::optional<Time::steady_tp> m_lastSDR;         // since then, as what follows
        Time::steady_tp                m_run;             // the first of the pictures with no gap between them
        bool                           m_resumed = false; // they follow a gap
        bool                           m_ranOn   = false; // a gap followed some that ran for STEADY
    };
}
