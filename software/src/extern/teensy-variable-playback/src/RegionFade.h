#pragma once
#include <stdint.h>
#include <math.h>

namespace newdigate {

// Fade length is in output frames, independent of source sample rate or pitch.
// Short regions use a triangular envelope instead of overlapping two fades.
inline float regionBoundaryGain(double position, uint32_t length, double rate, uint32_t fadeFrames) {
    if (!fadeFrames || length < 3) return 1.0f;
    const double span = length - 1.0;
    double width = fabs(rate) * fadeFrames;
    if (width > span * 0.5) width = span * 0.5;
    if (width <= 0.0) return 1.0f;
    const double distance = position < span - position ? position : span - position;
    if (distance <= 0.0) return 0.0f;
    if (distance >= width) return 1.0f;
    return float(distance / width);
}

inline float regionTransitionGain(uint32_t state) {
    if (!state) return 1.0f;
    const uint32_t total = state >> 16;
    const uint32_t remaining = state & 0xffffu;
    if (remaining <= 1 || total <= 1) return 0.0f;
    return float(remaining - 1) / float(total - 1);
}

}
