// The EE clock's lag behind the host's time over the game frames (FreeHost::Options::hostTimeClock).
#pragma once

#include <algorithm>

namespace bozo::host
{
    struct HostClockLag
    {
        double lag = 0.0; // EE cycles; below zero: the EE clock is ahead

        // A frame ended: `host` and `own` are the host's time and the EE clock's in it, `field` a field, all in EE
        // cycles. Returns the cycles to charge the EE clock now. Only a lag beyond two fields is charged, all but one
        // field of it, at most four fields at a time. Every frame is measured, also one that cannot be charged
        // (`chargeable` false: it ended inside a nested call, as a movie player's do); left out, a whole movie counted
        // as one late frame. The lag is kept within what one charge pays: the output takes no more sound than that at
        // once, and a longer debt ran the EE clock at five times its rate until it was paid.
        double frame(double host, double own, double field, bool chargeable)
        {
            lag = std::clamp(lag + host - own, -2.0 * field, 5.0 * field);
            if (!chargeable || lag <= 2.0 * field)
                return 0.0;
            const double charge = lag - field;
            lag -= charge;
            return charge;
        }
    };
}
