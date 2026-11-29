/* Research-only CPU recurrence. All buffers contiguous [batch,time,bin].
 * Rows repeat twice for the posterior, once for mixture statistics. No CUDA.
 * The saved coefficient is the exact forward branch, including release at ties.
 */
#include <math.h>
#include <stddef.h>
#ifdef _WIN32
#define API __declspec(dllexport)
#else
#define API
#endif

API float transfer_alpha(float ms) {
    return -expm1f(-256.0f / 48000.0f / (ms / 1000.0f));
}

#define DEFINE_EMA(TYPE, SUFFIX) \
API void forward_##SUFFIX(const TYPE *x, TYPE *y, TYPE *coeff, \
    size_t B, size_t T, size_t K, size_t repeat, TYPE attack, TYPE release, int seed_first) { \
    size_t H = T * repeat; \
    for (size_t b = 0; b < B; ++b) \
        for (size_t h = 0; h < H; ++h) \
            for (size_t k = 0; k < K; ++k) { \
                size_t i = (b * H + h) * K + k; \
                TYPE v = x[(b * T + h / repeat) * K + k]; \
                TYPE prev = h ? y[i - K] : 0; \
                TYPE a = seed_first && h == 0 ? 1 : (v > prev ? attack : release); \
                coeff[i] = a; \
                y[i] = prev + a * (v - prev); \
            } \
} \
API void backward_##SUFFIX(const TYPE *dy, const TYPE *coeff, TYPE *dx, TYPE *carry, \
    size_t B, size_t T, size_t K, size_t repeat) { \
    size_t H = T * repeat; \
    for (size_t b = 0; b < B; ++b) \
        for (size_t h = H; h-- > 0;) \
            for (size_t k = 0; k < K; ++k) { \
                size_t i = (b * H + h) * K + k; \
                TYPE a = coeff[i], d = dy[i] + carry[b * K + k]; \
                dx[(b * T + h / repeat) * K + k] += a * d; \
                carry[b * K + k] = (1 - a) * d; \
            } \
}

DEFINE_EMA(float, f32)
DEFINE_EMA(double, f64)
