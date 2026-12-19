// The math library calls TMB makes out of guest code (libraries.md section 3): sqrt, and the three float kernels
// the game's own sinf and cosf (guest code) call. Their results are the reference's bits, settled against the call
// logs:
//  - sqrt: the IEEE single square root of f12 (correctly rounded, every platform).
//  - __ieee754_rem_pio2f(x, y): n = x * (float)(2/pi) rounded to a float, then to the nearest integer (ties to
//    even); y[0] = (float)((double)x - n * (double)(float)(pi/2)), y[1] = 0; returns n. This is not the game's own
//    fdlibm reduction (pi/2 in three parts): -pi/2 gives y[0] = 0 exactly.
//  - __kernel_sinf(x, y, iy), __kernel_cosf(x, y): the sine and cosine of (float)(x + y) as the reference's C
//    runtime computes them (the Universal CRT's sinf and cosf on Windows): iy is not used. The game's own kernels
//    (fdlibm's float polynomials) give other bits on 17% of the reference's calls, a correctly rounded sine on 0.06%.
//    crtSinf and crtCosf (bozo/libs/crt_math.h) give the Universal CRT's bits on every platform (libraries.md section
//    3, L1).
#include "bozo/libs/libraries.h"
#include "bozo/libs/crt_math.h"

#include <bit>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace bozo::libs
{
    namespace
    {
        float asFloat(uint32_t b)
        {
            float f;
            std::memcpy(&f, &b, 4);
            return f;
        }
        uint32_t bits(float f)
        {
            uint32_t b;
            std::memcpy(&b, &f, 4);
            return b;
        }

        using FloatFn = float (*)(float);
        struct ReferenceMath
        {
            FloatFn sinf = nullptr, cosf = nullptr;
            ReferenceMath()
            {
#ifdef _WIN32
                // The Universal CRT's own functions, whatever libm the toolchain links (mingw-w64 has its own).
                if (HMODULE m = LoadLibraryA("ucrtbase.dll"))
                {
                    sinf = reinterpret_cast<FloatFn>(reinterpret_cast<void *>(GetProcAddress(m, "sinf")));
                    cosf = reinterpret_cast<FloatFn>(reinterpret_cast<void *>(GetProcAddress(m, "cosf")));
                }
#endif
            }
        };
        const ReferenceMath &referenceMath()
        {
            static const ReferenceMath m;
            return m;
        }

        float sine(float x) { return crtSinf(x); }
        float cosine(float x) { return crtCosf(x); }

        void sqrt_(Libraries &l, Guest &g)
        {
            if (!l.softDouble)
            {
                g.retFloat(bits(std::sqrt(asFloat(g.floatArg(0)))));
                return;
            }
            const double x = std::bit_cast<double>(g.arg64(0));
            R5900Context *ctx = g.context();
            ctx->r[2].ud[0] = std::bit_cast<uint64_t>(std::sqrt(x));
            ctx->r[2].ud[1] = 0;
        }

        void kernelSinf(Libraries &, Guest &g)
        {
            const float x = asFloat(g.floatArg(0)) + asFloat(g.floatArg(1));
            g.retFloat(bits(sine(x)));
        }

        void kernelCosf(Libraries &, Guest &g)
        {
            const float x = asFloat(g.floatArg(0)) + asFloat(g.floatArg(1));
            g.retFloat(bits(cosine(x)));
        }

        void remPio2f(Libraries &, Guest &g)
        {
            const float x = asFloat(g.floatArg(0));
            const float twoOverPi = asFloat(0x3F22F983u), halfPi = asFloat(0x3FC90FDBu);
            const float q = x * twoOverPi;
            const double n = std::nearbyint(static_cast<double>(q));
            const float y0 = static_cast<float>(static_cast<double>(x) - n * static_cast<double>(halfPi));
            const uint32_t y[2] = {bits(y0), 0};
            g.write(g.arg(0), y, 8);
            g.ret(static_cast<int32_t>(n));
        }
    }

    namespace
    {
        // The Universal CRT's float kernels, in double: Taylor to x^9 (sine) and x^10 (cosine), each 1/n! the double
        // nearest it, Horner in x^2. Plain operations in this order (libm.cpp is compiled with -ffp-contract=off,
        // although the results were also checked with fused multiply-adds).
        double crtSineKernel(double x)
        {
            const double z = x * x;
            double p = 1.0 / 362880.0;
            p = p * z - 1.0 / 5040.0;
            p = p * z + 1.0 / 120.0;
            p = p * z - 1.0 / 6.0;
            return x + x * z * p;
        }
        double crtCosineKernel(double x)
        {
            const double z = x * x;
            double p = -1.0 / 3628800.0;
            p = p * z + 1.0 / 40320.0;
            p = p * z - 1.0 / 720.0;
            p = p * z + 1.0 / 24.0;
            p = p * z - 1.0 / 2.0;
            return 1.0 + z * p;
        }

        constexpr uint32_t kPiOver4 = 0x3f490fdbu; // (float)(pi/4)
        constexpr uint32_t kCrtLimit = 0x47f00000u; // 122,880: past it the Universal CRT reduces otherwise

        // sin (cosine false) or cos of x, |x| <= kCrtLimit, as the Universal CRT computes them: in double, |x| <= pi/4
        // directly (below 2^-7: x - x^3/6 and 1 - x^2/2), else reduced by the nearest multiple k of pi/2 (pi/2 in two
        // parts: its first 33 bits, 0x1.921fb544p+0, and the double nearest the rest) to r, the kernel of r chosen and
        // signed by k mod 4 (no short formula for r); rounded once to a float.
        float crtTrig(float xf, bool cosine)
        {
            const double x = xf;
            const uint32_t magnitude = bits(xf) & 0x7fffffffu;
            if (magnitude <= kPiOver4)
            {
                const double a = std::fabs(x);
                if (cosine)
                    return static_cast<float>(a < 0x1p-7 ? 1.0 - a * a / 2.0 : crtCosineKernel(a));
                const double s = a < 0x1p-7 ? a - a * a * a / 6.0 : crtSineKernel(a);
                return std::copysign(static_cast<float>(s), xf);
            }
            const double k = std::nearbyint(x * 0.63661977236758134308); // 2/pi
            const double r = (x - k * 0x1.921fb544p+0) - k * 0x1.0b4611a626331p-34;
            const int q = static_cast<int>(static_cast<long long>(k) & 3);
            double v;
            if (!cosine)
                v = q == 0 ? crtSineKernel(r) : q == 1 ? crtCosineKernel(r) : q == 2 ? -crtSineKernel(r) : -crtCosineKernel(r);
            else
                v = q == 0 ? crtCosineKernel(r) : q == 1 ? -crtSineKernel(r) : q == 2 ? -crtCosineKernel(r) : crtSineKernel(r);
            return static_cast<float>(v);
        }
    }

    float crtSinf(float x)
    {
        if ((bits(x) & 0x7fffffffu) <= kCrtLimit)
            return crtTrig(x, false);
        const ReferenceMath &m = referenceMath();
        return m.sinf ? m.sinf(x) : static_cast<float>(std::sin(static_cast<double>(x)));
    }

    float crtCosf(float x)
    {
        if ((bits(x) & 0x7fffffffu) <= kCrtLimit)
            return crtTrig(x, true);
        const ReferenceMath &m = referenceMath();
        return m.cosf ? m.cosf(x) : static_cast<float>(std::cos(static_cast<double>(x)));
    }

    void addLibm(std::vector<Function> &out)
    {
        out.push_back({"sqrt", kLibm, sqrt_});
        out.push_back({"__kernel_sinf", kLibm, kernelSinf});
        out.push_back({"__kernel_cosf", kLibm, kernelCosf});
        out.push_back({"__ieee754_rem_pio2f", kLibm, remPio2f});
    }
}
