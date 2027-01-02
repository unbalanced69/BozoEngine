// HostClockLag: what the EE clock is charged when the host's time runs ahead of it.
#include "bozo/host/host_clock.h"

#include <cmath>
#include <cstdio>

namespace
{
    int failures = 0;
    void check(bool ok, const char *what)
    {
        if (!ok)
        {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        }
    }
    bool near(double a, double b) { return std::fabs(a - b) < 1e-6; }
}

int main()
{
    using bozo::host::HostClockLag;
    const double f = 100.0;
    {
        HostClockLag c;
        double charged = 0;
        for (int i = 0; i < 100; ++i)
            charged += c.frame(i % 2 ? 0.1 * f : 1.9 * f, f, f, true);
        check(near(charged, 0), "an uneven pace that holds over the pair is not charged");
    }
    {
        HostClockLag c;
        double charged = 0;
        for (int i = 0; i < 100; ++i)
            charged += c.frame(1.25 * f, f, f, true);
        check(charged > 22 * f && charged <= 25 * f, "a sustained slowdown is charged");
    }
    {
        // A movie of 7000 frames, two fields each, ended inside a nested call; then the game at a field a frame.
        HostClockLag c;
        double charged = 0;
        for (int i = 0; i < 7000; ++i)
            charged += c.frame(2 * f, 2 * f, f, false);
        for (int i = 0; i < 100; ++i)
            charged += c.frame(f, f, f, true);
        check(near(charged, 0), "frames that cannot be charged leave no debt when they kept the pace");
    }
    {
        HostClockLag c;
        check(near(c.frame(1677 * f, f, f, true), 4 * f), "a long stall: four fields at once");
        double after = 0;
        for (int i = 0; i < 100; ++i)
            after += c.frame(f, f, f, true);
        check(near(after, 0), "a long stall: nothing after it");
    }
    {
        HostClockLag c;
        c.frame(0, 50 * f, f, true);
        check(near(c.lag, -2 * f), "an EE clock ahead counts two fields");
    }
    if (!failures)
        std::puts("host clock: ok");
    return failures ? 1 : 0;
}
