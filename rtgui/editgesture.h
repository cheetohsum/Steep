#pragma once

// GTK thread only. Delayed final notifications share their press generation
// until another press, even if the slider released its grab in the meantime.
inline unsigned long long& sliderGesture()
{
    static unsigned long long serial = 0;
    return serial;
}
