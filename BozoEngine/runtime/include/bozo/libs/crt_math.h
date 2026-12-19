#pragma once

// The Universal CRT's float sine and cosine (ucrtbase.dll's sinf and cosf, what the reference build links), computed
// the same way on every platform: the same bits as ucrtbase.dll for every float of magnitude up to 122,880 (checked on
// all of them; libraries.md section 3, L1). Past that (and for NaN and infinities): ucrtbase.dll itself on Windows, the
// correctly rounded value elsewhere. For a port's own host code that must draw or compute as the reference did, the
// way libm's kernels do (libs/libm.cpp).

namespace bozo::libs
{
    float crtSinf(float x);
    float crtCosf(float x);
}
