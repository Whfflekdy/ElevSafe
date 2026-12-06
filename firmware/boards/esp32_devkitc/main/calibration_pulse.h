#pragma once

#include "door_controller.h"

namespace elevsafe::model::esp32
{
// Local hold-to-run interaction. A new boot always starts at the neutral candidate.
class CalibrationPulse
{
public:
    unsigned sample(Millis now, bool open, bool close, bool stop)
    {
        if (stop || (open && close))
        {
            releasedSince_.reset();
            pressSince_.reset();
            ready_ = started_ = active_ = false;
            width_ = 1500;
            return 0;
        }
        if (!open && !close)
        {
            active_ = false;
            pressSince_.reset();
            if (!releasedSince_) releasedSince_ = now;
            if (now - *releasedSince_ >= Settings{}.debounce) ready_ = true;
            return 0;
        }
        releasedSince_.reset();
        if ((pressSince_ || active_) && open != direction_)
        {
            ready_ = active_ = false;
            pressSince_.reset();
        }
        if (ready_)
        {
            if (!pressSince_)
            {
                pressSince_ = now;
                direction_ = open;
            }
            if (now - *pressSince_ >= Settings{}.debounce)
            {
                ready_ = false;
                if (started_)
                {
                    const auto next = open ? width_ + 25 : width_ - 25;
                    if (next < 1300 || next > 1700) return 0;
                    width_ = next;
                }
                started_ = active_ = true;
                appliedAt_ = now;
            }
        }
        if (active_ && now - appliedAt_ >= 700) active_ = false;
        return active_ ? width_ : 0;
    }

private:
    std::optional<Millis> releasedSince_, pressSince_;
    Millis appliedAt_{};
    unsigned width_{1500};
    bool ready_{}, started_{}, active_{}, direction_{};
};
} // namespace elevsafe::model::esp32
