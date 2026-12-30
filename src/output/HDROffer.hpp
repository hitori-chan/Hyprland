#pragma once

#include "../helpers/time/Time.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace Monitor {
    // The HDR offered to the fullscreen window under an SDR rule (render:cm_auto_hdr's prefer_*). A client that takes it may
    // draw everything in it, SDR content too (Chromium does), so what it shows decides, once a fullscreen: a picture above
    // SDR white takes the output to HDR and keeps the offer to the end, HDR-encoded ones that stay at SDR white for TRIAL
    // end it, and the client goes back to its SDR buffers.
    class CHDROffer {
      public:
        static constexpr auto TRIAL = std::chrono::seconds(2);

        void                  reset() {
            *this = {};
        }

        // an HDR-encoded picture is shown
        void picture(bool aboveWhite, const Time::steady_tp& now) {
            if (aboveWhite)
                m_state = TAKEN;
            else if (m_state == OPEN && now - m_since.emplace(m_since.value_or(now)) >= TRIAL)
                m_state = ENDED;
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
    };
}
