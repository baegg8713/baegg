#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <tuple>

#ifdef _WIN32
#define PI_EXPORT extern "C" __declspec(dllexport)
#else
#define PI_EXPORT extern "C"
#endif

// Triples are x, y, and a secondary rank. Input order breaks remaining ties.
PI_EXPORT size_t pi_nearest(const double* origin, const double* candidates, size_t count) {
    auto best = std::make_tuple(std::numeric_limits<double>::infinity(), 0.0, count);
    for (size_t index = 0; index < count; ++index) {
        const auto* p = candidates + index * 3;
        const auto key = std::make_tuple(std::hypot(p[0] - origin[0], p[1] - origin[1]), p[2], index);
        best = std::min(best, key);
    }
    return std::get<2>(best);
}

PI_EXPORT void pi_attack_cursor(const double* own, const double* target, double lead,
                               const double* scale, const double* bounds, int* out) {
    double vector[2]{own[0] - target[0], own[1] - target[1]};
    const auto distance = std::hypot(vector[0] * scale[0], vector[1] * scale[1]);
    double fraction = distance ? std::min(1.0, lead / distance) : 0.0;
    for (size_t axis = 0; axis < 2; ++axis) {
        if (vector[axis] != 0) {
            const auto edge = vector[axis] > 0 ? bounds[axis + 2] - 1 / scale[axis] : bounds[axis];
            fraction = std::min(fraction, (edge - target[axis]) / vector[axis]);
        }
    }
    for (size_t axis = 0; axis < 2; ++axis)
        out[axis] = static_cast<int>(std::nearbyint((target[axis] + vector[axis] * fraction) * scale[axis]));
}
