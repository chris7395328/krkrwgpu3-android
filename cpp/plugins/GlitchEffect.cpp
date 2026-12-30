// GlitchEffect.cpp
// Registers glitch, fadeglitch, and loopglitch divisible transition handlers
// and attaches Layer.doGlitch / Layer.glitchCopy.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "LayerBitmap.h"
#include "Random.h"
#include "TransIntf.h"
#include "tjsNativeLayer.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#define NCB_MODULE_NAME TJS_N("GlitchEffect.dll")

namespace
{
inline double SanitizeFinite(double v, double fallback, double lo, double hi)
{
    if (!std::isfinite(v))
        return fallback;
    return std::max(lo, std::min(hi, v));
}

inline tjs_int SafeRoundToInt(double v, tjs_int lo, tjs_int hi)
{
    if (!std::isfinite(v))
        return 0;
    const double clamped = std::max(static_cast<double>(lo), std::min(static_cast<double>(hi), v));
    return static_cast<tjs_int>(std::llround(clamped));
}

struct GlitchParams
{
    double noise = 4.0;
    double shiftX = 16.0;
    double shiftY = 8.0;
    double shiftCol = 8.0;
    double perX = 0.5;
    double perY = 0.25;
    double perCol = 0.05;
    double perReset = 0.02;
    tjs_int block = 16;
    double coef = 1.0;
    uint64_t seed = 0x5DEECE66Dull;
};

struct GlitchRng
{
    uint64_t state;
    explicit GlitchRng(uint64_t seed) : state(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint32_t nextU32()
    {
        uint64_t x = state;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        state = x;
        return static_cast<uint32_t>(x >> 16);
    }
    double nextUnit() { return static_cast<double>(nextU32() & 0xFFFFFFu) / 16777216.0; }
    tjs_int nextSigned(double amp)
    {
        if (!std::isfinite(amp) || amp <= 0.0)
            return 0;
        const double clamped = std::min(amp, 16384.0);
        return SafeRoundToInt((nextUnit() * 2.0 - 1.0) * clamped, -16384, 16384);
    }
};

inline uint8_t ClampByte(tjs_int v)
{
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline tjs_uint32 BlendPx(tjs_uint32 a, tjs_uint32 b, double t)
{
    if (!std::isfinite(t) || t <= 0.0)
        return a;
    if (t >= 1.0)
        return b;
    const double inv = 1.0 - t;
    const uint32_t r = ClampByte(SafeRoundToInt((a & 0xFFu) * inv + (b & 0xFFu) * t, 0, 255));
    const uint32_t g = ClampByte(SafeRoundToInt(((a >> 8) & 0xFFu) * inv + ((b >> 8) & 0xFFu) * t, 0, 255));
    const uint32_t bl = ClampByte(SafeRoundToInt(((a >> 16) & 0xFFu) * inv + ((b >> 16) & 0xFFu) * t, 0, 255));
    const uint32_t al = ClampByte(SafeRoundToInt(((a >> 24) & 0xFFu) * inv + ((b >> 24) & 0xFFu) * t, 0, 255));
    return r | (g << 8) | (bl << 16) | (al << 24);
}

inline tjs_uint32 ApplyNoise(tjs_uint32 px, tjs_int n)
{
    if (n == 0)
        return px;
    const uint32_t r = ClampByte(static_cast<tjs_int>(px & 0xFFu) + n);
    const uint32_t g = ClampByte(static_cast<tjs_int>((px >> 8) & 0xFFu) + n);
    const uint32_t b = ClampByte(static_cast<tjs_int>((px >> 16) & 0xFFu) + n);
    return r | (g << 8) | (b << 16) | (px & 0xFF000000u);
}

inline tjs_uint32 SamplePixel(const tjs_uint8* base,
                              tjs_int pitch,
                              tjs_int w,
                              tjs_int h,
                              tjs_int x,
                              tjs_int y)
{
    if (!base || w <= 0 || h <= 0)
        return 0;
    if (x < 0) x = 0;
    else if (x >= w) x = w - 1;
    if (y < 0) y = 0;
    else if (y >= h) y = h - 1;
    return reinterpret_cast<const tjs_uint32*>(base + static_cast<ptrdiff_t>(y) * pitch)[x];
}

void RenderGlitchRect(tjs_uint8* dstBase,
                      tjs_int dstPitch,
                      tjs_int dstLeft,
                      tjs_int dstTop,
                      const tjs_uint8* srcBase,
                      tjs_int srcPitch,
                      tjs_int srcW,
                      tjs_int srcH,
                      tjs_int srcLeft,
                      tjs_int srcTop,
                      tjs_int rectW,
                      tjs_int rectH,
                      const GlitchParams& params,
                      double intensity)
{
    if (!dstBase || !srcBase || srcW <= 0 || srcH <= 0 || rectW <= 0 || rectH <= 0)
        return;
    const tjs_int block = std::max<tjs_int>(1, std::min<tjs_int>(4096, params.block));
    const double safeCoef = SanitizeFinite(params.coef, 1.0, 0.0, 100.0);
    const double safeIntensity = SanitizeFinite(intensity, 1.0, 0.0, 100.0);
    const double strength = std::min(100.0, safeIntensity * safeCoef);
    if (strength <= 0.0001 && srcLeft >= 0 && srcTop >= 0 &&
        static_cast<int64_t>(srcLeft) + rectW <= srcW &&
        static_cast<int64_t>(srcTop) + rectH <= srcH)
    {
        for (tjs_int y = 0; y < rectH; ++y)
        {
            const auto* sp = reinterpret_cast<const tjs_uint32*>(srcBase + static_cast<ptrdiff_t>(srcTop + y) * srcPitch) + srcLeft;
            auto* dp = reinterpret_cast<tjs_uint32*>(dstBase + static_cast<ptrdiff_t>(dstTop + y) * dstPitch) + dstLeft;
            std::memcpy(dp, sp, static_cast<size_t>(rectW) * sizeof(tjs_uint32));
        }
        return;
    }

    GlitchRng rng(params.seed ^ (static_cast<uint64_t>(SafeRoundToInt(strength * 1024.0, 0, 102400)) << 17));
    tjs_int curShiftX = 0;
    tjs_int curShiftY = 0;
    tjs_int curShiftCol = 0;
    const tjs_int noiseAmp = SafeRoundToInt(SanitizeFinite(params.noise, 0.0, 0.0, 255.0) * strength, 0, 255);

    for (tjs_int y = 0; y < rectH; ++y)
    {
        if (y % block == 0)
        {
            if (rng.nextUnit() < SanitizeFinite(params.perReset, 0.02, 0.0, 1.0))
            {
                curShiftX = 0;
                curShiftY = 0;
                curShiftCol = 0;
            }
            curShiftX = (rng.nextUnit() < SanitizeFinite(params.perX, 0.5, 0.0, 1.0)) ? rng.nextSigned(params.shiftX * strength) : 0;
            curShiftY = (rng.nextUnit() < SanitizeFinite(params.perY, 0.25, 0.0, 1.0)) ? rng.nextSigned(params.shiftY * strength) : 0;
            curShiftCol = (rng.nextUnit() < SanitizeFinite(params.perCol, 0.05, 0.0, 1.0)) ? rng.nextSigned(params.shiftCol * strength) : 0;
        }
        const tjs_int sy = srcTop + y + curShiftY;
        auto* dp = reinterpret_cast<tjs_uint32*>(dstBase + static_cast<ptrdiff_t>(dstTop + y) * dstPitch) + dstLeft;
        if (curShiftCol == 0 && noiseAmp == 0)
        {
            for (tjs_int x = 0; x < rectW; ++x)
                dp[x] = SamplePixel(srcBase, srcPitch, srcW, srcH, srcLeft + x + curShiftX, sy);
        }
        else
        {
            for (tjs_int x = 0; x < rectW; ++x)
            {
                const tjs_int sx = srcLeft + x + curShiftX;
                const tjs_uint32 basePx = SamplePixel(srcBase, srcPitch, srcW, srcH, sx, sy);
                tjs_uint32 out = basePx;
                if (curShiftCol != 0)
                {
                    const tjs_uint32 rPx = SamplePixel(srcBase, srcPitch, srcW, srcH, sx + curShiftCol, sy);
                    const tjs_uint32 bPx = SamplePixel(srcBase, srcPitch, srcW, srcH, sx - curShiftCol, sy);
                    out = (rPx & 0x000000FFu) | (basePx & 0xFF00FF00u) | (bPx & 0x00FF0000u);
                }
                if (noiseAmp > 0)
                {
                    const tjs_int n = static_cast<tjs_int>((rng.nextU32() % (static_cast<uint32_t>(noiseAmp) * 2u + 1u))) - noiseAmp;
                    out = ApplyNoise(out, n);
                }
                dp[x] = out;
            }
        }
    }
}

double GetOptReal(iTVPSimpleOptionProvider* opt, const tjs_char* name, double fallback)
{
    if (!opt)
        return fallback;
    tTJSVariant v;
    if (TJS_SUCCEEDED(opt->GetValue(name, &v)) && v.Type() != tvtVoid)
        return v.AsReal();
    return fallback;
}

tjs_int64 GetOptInt(iTVPSimpleOptionProvider* opt, const tjs_char* name, tjs_int64 fallback)
{
    if (!opt)
        return fallback;
    tTJSVariant v;
    if (TJS_SUCCEEDED(opt->GetValue(name, &v)) && v.Type() != tvtVoid)
        return v.AsInteger();
    return fallback;
}

double GetDictReal(iTJSDispatch2* dict, const tjs_char* name, double fallback)
{
    if (!dict)
        return fallback;
    tTJSVariant v;
    if (TJS_SUCCEEDED(dict->PropGet(TJS_MEMBERMUSTEXIST, name, nullptr, &v, dict)) &&
        v.Type() != tvtVoid)
        return v.AsReal();
    return fallback;
}

tjs_int64 GetDictInt(iTJSDispatch2* dict, const tjs_char* name, tjs_int64 fallback)
{
    if (!dict)
        return fallback;
    tTJSVariant v;
    if (TJS_SUCCEEDED(dict->PropGet(TJS_MEMBERMUSTEXIST, name, nullptr, &v, dict)) &&
        v.Type() != tvtVoid)
        return v.AsInteger();
    return fallback;
}

GlitchParams ReadGlitchParamsFromOptions(iTVPSimpleOptionProvider* opt, uint64_t seed)
{
    GlitchParams p;
    p.noise = GetOptReal(opt, TJS_N("noise"), 4.0);
    p.shiftX = GetOptReal(opt, TJS_N("sft_x"), 16.0);
    p.shiftY = GetOptReal(opt, TJS_N("sft_y"), 8.0);
    p.shiftCol = GetOptReal(opt, TJS_N("sft_col"), 8.0);
    p.perX = GetOptReal(opt, TJS_N("per_x"), 0.5);
    p.perY = GetOptReal(opt, TJS_N("per_y"), 0.25);
    p.perCol = GetOptReal(opt, TJS_N("per_col"), 0.05);
    p.perReset = GetOptReal(opt, TJS_N("per_reset"), 0.02);
    const tjs_int64 block = GetOptInt(opt, TJS_N("block"), 16);
    p.block = (block <= 0) ? 16 : static_cast<tjs_int>(std::min<tjs_int64>(block, 4096));
    p.coef = GetOptReal(opt, TJS_N("coef"), 1.0);
    p.seed = seed;
    return p;
}

enum class GlitchMode
{
    Exchange,
    Fade,
    Loop,
};

std::atomic<uint64_t> g_transitionSeedCounter{1};

class GlitchTransHandler : public iTVPDivisibleTransHandler
{
    std::atomic<tjs_int> refCount_{1};
    GlitchMode mode_;
    tjs_uint64 time_;
    tjs_uint width_;
    tjs_uint height_;
    GlitchParams params_;
    double gammaIn_ = 1.0;
    double gammaOut_ = 1.0;
    bool fadeIn_ = false;
    bool hasTint_ = false;
    tjs_uint32 tintPx_ = 0xFF000000u;
    bool first_ = true;
    tjs_uint64 startTick_ = 0;
    double progress_ = 0.0;
    bool done_ = false;

public:
    GlitchTransHandler(GlitchMode mode,
                       tjs_uint64 time,
                       tjs_uint width,
                       tjs_uint height,
                       const GlitchParams& params,
                       double gammaIn,
                       double gammaOut,
                       bool fadeIn,
                       bool hasTint,
                       tjs_uint32 tintRgb)
      : mode_(mode),
        time_(time),
        width_(width),
        height_(height),
        params_(params),
        gammaIn_((std::isfinite(gammaIn) && gammaIn > 0.0) ? gammaIn : 1.0),
        gammaOut_((std::isfinite(gammaOut) && gammaOut > 0.0) ? gammaOut : 1.0),
        fadeIn_(fadeIn),
        hasTint_(hasTint)
    {
        const uint32_t r = (tintRgb >> 16) & 0xFFu;
        const uint32_t g = (tintRgb >> 8) & 0xFFu;
        const uint32_t b = tintRgb & 0xFFu;
        tintPx_ = 0xFF000000u | r | (g << 8) | (b << 16);
    }

    tjs_error AddRef() override
    {
        refCount_.fetch_add(1, std::memory_order_relaxed);
        return TJS_S_OK;
    }

    tjs_error Release() override
    {
        if (refCount_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
        return TJS_S_OK;
    }

    tjs_error SetOption(iTVPSimpleOptionProvider* /*options*/) override { return TJS_S_OK; }

    tjs_error StartProcess(tjs_uint64 tick) override
    {
        if (first_)
        {
            first_ = false;
            startTick_ = tick;
        }
        if (mode_ == GlitchMode::Loop && time_ == 0)
        {
            progress_ = 1.0;
            done_ = true;
            return TJS_S_OK;
        }
        const tjs_uint64 elapsed = tick >= startTick_ ? (tick - startTick_) : 0;
        if (elapsed >= time_)
        {
            progress_ = 1.0;
            done_ = true;
        }
        else
        {
            progress_ = static_cast<double>(elapsed) / static_cast<double>(std::max<tjs_uint64>(1, time_));
            done_ = false;
        }
        return TJS_S_OK;
    }

    tjs_error Process(tTVPDivisibleData* data) override
    {
        if (!data || !data->Dest || !data->Src1)
            return TJS_E_FAIL;
        data->Dest->DiscardBeforeWrite(data->DestLeft, data->DestTop, data->Width, data->Height);
        tjs_uint8* dst = nullptr;
        const tjs_uint8* src1 = nullptr;
        const tjs_uint8* src2 = nullptr;
        tjs_int dstPitch = 0, src1Pitch = 0, src2Pitch = 0;
        if (TJS_FAILED(data->Dest->GetScanLineForWrite(0, reinterpret_cast<void**>(&dst))) ||
            TJS_FAILED(data->Src1->GetScanLine(0, reinterpret_cast<const void**>(&src1))) ||
            TJS_FAILED(data->Dest->GetPitchBytes(&dstPitch)) ||
            TJS_FAILED(data->Src1->GetPitchBytes(&src1Pitch)))
            return TJS_E_FAIL;
        if (data->Src2)
        {
            if (TJS_FAILED(data->Src2->GetScanLine(0, reinterpret_cast<const void**>(&src2))) ||
                TJS_FAILED(data->Src2->GetPitchBytes(&src2Pitch)))
                src2 = nullptr;
        }

        const tjs_int w = data->Width;
        const tjs_int h = data->Height;
        if (w <= 0 || h <= 0)
            return TJS_S_OK;

        if (done_)
        {
            const tjs_uint8* target = (mode_ == GlitchMode::Exchange && src2) ? src2 : src1;
            const tjs_int targetPitch = (mode_ == GlitchMode::Exchange && src2) ? src2Pitch : src1Pitch;
            const tjs_int tx = (mode_ == GlitchMode::Exchange && src2) ? data->Src2Left : data->Src1Left;
            const tjs_int ty = (mode_ == GlitchMode::Exchange && src2) ? data->Src2Top : data->Src1Top;
            if (mode_ == GlitchMode::Fade && !fadeIn_ && hasTint_)
            {
                for (tjs_int y = 0; y < h; ++y)
                {
                    auto* dp = reinterpret_cast<tjs_uint32*>(dst + static_cast<ptrdiff_t>(data->DestTop + y) * dstPitch) + data->DestLeft;
                    for (tjs_int x = 0; x < w; ++x)
                        dp[x] = tintPx_;
                }
            }
            else if (mode_ == GlitchMode::Fade && fadeIn_ && src2)
            {
                for (tjs_int y = 0; y < h; ++y)
                {
                    const auto* sp = reinterpret_cast<const tjs_uint32*>(src2 + static_cast<ptrdiff_t>(data->Src2Top + y) * src2Pitch) + data->Src2Left;
                    auto* dp = reinterpret_cast<tjs_uint32*>(dst + static_cast<ptrdiff_t>(data->DestTop + y) * dstPitch) + data->DestLeft;
                    std::memcpy(dp, sp, static_cast<size_t>(w) * sizeof(tjs_uint32));
                }
            }
            else
            {
                for (tjs_int y = 0; y < h; ++y)
                {
                    const auto* sp = reinterpret_cast<const tjs_uint32*>(target + static_cast<ptrdiff_t>(ty + y) * targetPitch) + tx;
                    auto* dp = reinterpret_cast<tjs_uint32*>(dst + static_cast<ptrdiff_t>(data->DestTop + y) * dstPitch) + data->DestLeft;
                    std::memcpy(dp, sp, static_cast<size_t>(w) * sizeof(tjs_uint32));
                }
            }
            return TJS_S_OK;
        }

        const double pulse = std::sin(progress_ * 3.14159265358979323846);
        GlitchParams frameParams = params_;
        frameParams.seed = params_.seed ^ (static_cast<uint64_t>(SafeRoundToInt(progress_ * 1000.0, 0, 1000)) << 11);

        if (mode_ == GlitchMode::Exchange && src2)
        {
            const bool useIn = progress_ >= 0.5;
            const double blend = std::pow(progress_, useIn ? gammaIn_ : gammaOut_);
            std::vector<tjs_uint32> tmp1(static_cast<size_t>(w) * h);
            std::vector<tjs_uint32> tmp2(static_cast<size_t>(w) * h);
            RenderGlitchRect(reinterpret_cast<tjs_uint8*>(tmp1.data()), w * 4, 0, 0,
                             src1, src1Pitch, static_cast<tjs_int>(width_), static_cast<tjs_int>(height_),
                             data->Src1Left, data->Src1Top, w, h, frameParams, pulse);
            RenderGlitchRect(reinterpret_cast<tjs_uint8*>(tmp2.data()), w * 4, 0, 0,
                             src2, src2Pitch, static_cast<tjs_int>(width_), static_cast<tjs_int>(height_),
                             data->Src2Left, data->Src2Top, w, h, frameParams, pulse);
            for (tjs_int y = 0; y < h; ++y)
            {
                auto* dp = reinterpret_cast<tjs_uint32*>(dst + static_cast<ptrdiff_t>(data->DestTop + y) * dstPitch) + data->DestLeft;
                for (tjs_int x = 0; x < w; ++x)
                {
                    const size_t i = static_cast<size_t>(y) * w + x;
                    dp[x] = BlendPx(tmp1[i], tmp2[i], blend);
                }
            }
        }
        else if (mode_ == GlitchMode::Fade)
        {
            const tjs_uint8* src = (fadeIn_ && src2) ? src2 : src1;
            const tjs_int spitch = (fadeIn_ && src2) ? src2Pitch : src1Pitch;
            const tjs_int sx = (fadeIn_ && src2) ? data->Src2Left : data->Src1Left;
            const tjs_int sy = (fadeIn_ && src2) ? data->Src2Top : data->Src1Top;
            RenderGlitchRect(dst, dstPitch, data->DestLeft, data->DestTop,
                             src, spitch, static_cast<tjs_int>(width_), static_cast<tjs_int>(height_),
                             sx, sy, w, h, frameParams, pulse);
            if (hasTint_)
            {
                const double t = fadeIn_ ? (1.0 - std::pow(progress_, gammaIn_))
                                         : std::pow(progress_, gammaOut_);
                for (tjs_int y = 0; y < h; ++y)
                {
                    auto* dp = reinterpret_cast<tjs_uint32*>(dst + static_cast<ptrdiff_t>(data->DestTop + y) * dstPitch) + data->DestLeft;
                    for (tjs_int x = 0; x < w; ++x)
                        dp[x] = BlendPx(dp[x], tintPx_, t);
                }
            }
        }
        else
        {
            RenderGlitchRect(dst, dstPitch, data->DestLeft, data->DestTop,
                             src1, src1Pitch, static_cast<tjs_int>(width_), static_cast<tjs_int>(height_),
                             data->Src1Left, data->Src1Top, w, h, frameParams, 1.0);
        }
        return TJS_S_OK;
    }

    tjs_error EndProcess() override
    {
        return done_ ? TJS_S_FALSE : TJS_S_TRUE;
    }

    tjs_error MakeFinalImage(iTVPScanLineProvider** dest,
                             iTVPScanLineProvider* src1,
                             iTVPScanLineProvider* src2) override
    {
        if (!dest)
            return TJS_E_FAIL;
        *dest = (mode_ == GlitchMode::Exchange && src2) ? src2 : src1;
        return TJS_S_OK;
    }
};

class GlitchTransProvider : public iTVPTransHandlerProvider
{
    std::atomic<tjs_int> refCount_{1};
    const tjs_char* name_;
    GlitchMode mode_;

public:
    GlitchTransProvider(const tjs_char* name, GlitchMode mode) : name_(name), mode_(mode) {}

    tjs_error AddRef() override
    {
        refCount_.fetch_add(1, std::memory_order_relaxed);
        return TJS_S_OK;
    }
    tjs_error Release() override
    {
        if (refCount_.fetch_sub(1, std::memory_order_acq_rel) == 1)
            delete this;
        return TJS_S_OK;
    }
    tjs_error GetName(const tjs_char** name) override
    {
        if (name)
            *name = name_;
        return TJS_S_OK;
    }

    tjs_error StartTransition(iTVPSimpleOptionProvider* options,
                              iTVPSimpleImageProvider* /*imagepro*/,
                              tTVPLayerType /*layertype*/,
                              tjs_uint src1w,
                              tjs_uint src1h,
                              tjs_uint src2w,
                              tjs_uint src2h,
                              tTVPTransType* type,
                              tTVPTransUpdateType* updatetype,
                              iTVPBaseTransHandler** handler) override
    {
        if (type)
            *type = (mode_ == GlitchMode::Exchange) ? ttExchange : ttSimple;
        if (updatetype)
            *updatetype = tutDivisible;
        if (!handler || !options || src1w == 0 || src1h == 0)
            return TJS_E_FAIL;
        if (mode_ == GlitchMode::Exchange && (src1w != src2w || src1h != src2h))
            return TJS_E_FAIL;
        if (mode_ == GlitchMode::Fade && (src2w != 0 || src2h != 0) &&
            (src1w != src2w || src1h != src2h))
            return TJS_E_FAIL;

        tjs_int64 time = GetOptInt(options, TJS_N("time"), -1);
        if (mode_ == GlitchMode::Loop)
        {
            time = (time < 0) ? 0 : std::max<tjs_int64>(2, time);
        }
        else
        {
            if (time < 0)
                return TJS_E_FAIL;
            if (time < 2)
                time = 2;
        }

        const uint64_t seed = 0x5DEECE66Dull ^ (g_transitionSeedCounter.fetch_add(1, std::memory_order_relaxed) << 20);
        const GlitchParams params = ReadGlitchParamsFromOptions(options, seed);
        const double gammaIn = GetOptReal(options, TJS_N("gamma_in"), 1.0);
        const double gammaOut = GetOptReal(options, TJS_N("gamma_out"), 1.0);
        const bool noFade = GetOptInt(options, TJS_N("nofade"), 0) != 0;
        const bool fadeIn = GetOptInt(options, TJS_N("fadein"), 0) != 0;
        const tjs_uint32 color = noFade ? 0x808080u
                                        : static_cast<tjs_uint32>(GetOptInt(options, TJS_N("color"), 0)) & 0xFFFFFFu;
        const bool hasTint = !noFade;

        *handler = new GlitchTransHandler(mode_, static_cast<tjs_uint64>(time), src1w, src1h,
                                          params, gammaIn, gammaOut, fadeIn, hasTint, color);
        return TJS_S_OK;
    }
};

tjs_error ApplyLayerGlitch(iTJSDispatch2* dstObj,
                           iTJSDispatch2* srcObj,
                           tjs_int dx,
                           tjs_int dy,
                           tjs_int sx,
                           tjs_int sy,
                           tjs_int sw,
                           tjs_int sh,
                           iTJSDispatch2* paramsDict)
{
    tTJSNI_BaseLayer* dstLayer = nullptr;
    tTJSNI_BaseLayer* srcLayer = nullptr;
    if (!dstObj || !srcObj ||
        TJS_FAILED(dstObj->NativeInstanceSupport(TJS_NIS_GETINSTANCE, tTJSNC_Layer::ClassID,
                                                 reinterpret_cast<iTJSNativeInstance**>(&dstLayer))) ||
        TJS_FAILED(srcObj->NativeInstanceSupport(TJS_NIS_GETINSTANCE, tTJSNC_Layer::ClassID,
                                                 reinterpret_cast<iTJSNativeInstance**>(&srcLayer))) ||
        !dstLayer || !srcLayer)
        return TJS_S_OK;

    tTVPBaseTexture* dstImg = dstLayer->GetMainImage();
    tTVPBaseTexture* srcImg = srcLayer->GetMainImage();
    if (!dstImg || !srcImg || !dstImg->Is32BPP() || !srcImg->Is32BPP())
        return TJS_S_OK;

    const int64_t srcW = static_cast<int64_t>(srcImg->GetWidth());
    const int64_t srcH = static_cast<int64_t>(srcImg->GetHeight());
    if (srcW <= 0 || srcH <= 0)
        return TJS_S_OK;
    const int64_t effSw = (sw < 0) ? srcW : static_cast<int64_t>(sw);
    const int64_t effSh = (sh < 0) ? srcH : static_cast<int64_t>(sh);

    const int64_t x0 = std::max<int64_t>(0, sx);
    const int64_t y0 = std::max<int64_t>(0, sy);
    const int64_t x1 = std::min<int64_t>(srcW, static_cast<int64_t>(sx) + effSw);
    const int64_t y1 = std::min<int64_t>(srcH, static_cast<int64_t>(sy) + effSh);
    const tTVPRect& clip = dstLayer->GetClip();
    const int64_t cl = std::max<int64_t>(0, clip.left);
    const int64_t ct = std::max<int64_t>(0, clip.top);
    const int64_t cr = std::min<int64_t>(static_cast<int64_t>(dstImg->GetWidth()), clip.right);
    const int64_t cb = std::min<int64_t>(static_cast<int64_t>(dstImg->GetHeight()), clip.bottom);

    const int64_t l64 = std::max<int64_t>(x0 - sx + dx, cl);
    const int64_t t64 = std::max<int64_t>(y0 - sy + dy, ct);
    const int64_t r64 = std::min<int64_t>(x1 - sx + dx, cr);
    const int64_t b64 = std::min<int64_t>(y1 - sy + dy, cb);
    if (r64 <= l64 || b64 <= t64)
        return TJS_S_OK;
    const tjs_int l = static_cast<tjs_int>(l64);
    const tjs_int t = static_cast<tjs_int>(t64);
    const tjs_int r = static_cast<tjs_int>(r64);
    const tjs_int b = static_cast<tjs_int>(b64);

    GlitchParams p;
    p.noise = GetDictReal(paramsDict, TJS_N("noise"), 4.0);
    p.shiftX = GetDictReal(paramsDict, TJS_N("sft_x"), 16.0);
    p.shiftY = GetDictReal(paramsDict, TJS_N("sft_y"), 8.0);
    p.shiftCol = GetDictReal(paramsDict, TJS_N("sft_col"), 8.0);
    p.perX = GetDictReal(paramsDict, TJS_N("per_x"), 0.5);
    p.perY = GetDictReal(paramsDict, TJS_N("per_y"), 0.25);
    p.perCol = GetDictReal(paramsDict, TJS_N("per_col"), 0.05);
    p.perReset = GetDictReal(paramsDict, TJS_N("per_reset"), 0.02);
    const tjs_int64 block = GetDictInt(paramsDict, TJS_N("block"), 16);
    p.block = (block <= 0) ? 16 : static_cast<tjs_int>(std::min<tjs_int64>(block, 4096));
    p.coef = GetDictReal(paramsDict, TJS_N("coef"), 1.0);
    tTJSVariant seedVar;
    if (paramsDict &&
        TJS_SUCCEEDED(paramsDict->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("seed"), nullptr, &seedVar,
                                          paramsDict)) &&
        seedVar.Type() != tvtVoid)
        p.seed = static_cast<uint64_t>(seedVar.AsInteger());
    else
        p.seed = 0x5DEECE66Dull ^ (g_transitionSeedCounter.fetch_add(1, std::memory_order_relaxed) << 20);

    const tjs_int dstPitch = dstImg->GetPitchBytes();
    const tjs_int srcPitch = srcImg->GetPitchBytes();
    auto* dstBase = static_cast<tjs_uint8*>(dstImg->GetScanLineForWrite(0));
    const auto* srcBase = static_cast<const tjs_uint8*>(srcImg->GetScanLine(0));
    if (!dstBase || !srcBase)
        return TJS_S_OK;

    std::vector<tjs_uint32> copyBuf;
    const tjs_uint8* readBase = srcBase;
    tjs_int readPitch = srcPitch;
    if (dstImg == srcImg)
    {
        copyBuf.resize(static_cast<size_t>(srcW) * static_cast<size_t>(srcH));
        for (int64_t y = 0; y < srcH; ++y)
            std::memcpy(copyBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(srcW),
                        srcBase + static_cast<ptrdiff_t>(y) * srcPitch,
                        static_cast<size_t>(srcW) * 4);
        readBase = reinterpret_cast<const tjs_uint8*>(copyBuf.data());
        readPitch = static_cast<tjs_int>(srcW * 4);
    }

    RenderGlitchRect(dstBase, dstPitch, l, t,
                     readBase, readPitch, static_cast<tjs_int>(srcW), static_cast<tjs_int>(srcH),
                     static_cast<tjs_int>(l64 - dx + sx), static_cast<tjs_int>(t64 - dy + sy),
                     r - l, b - t, p, 1.0);
    dstLayer->SetImageModified(true);
    dstLayer->Update(tTVPRect(l, t, r, b));
    return TJS_S_OK;
}

tjs_error GlitchCopyCallback(tTJSVariant* result,
                             tjs_int numparams,
                             tTJSVariant** param,
                             iTJSDispatch2* objthis)
{
    if (numparams < 3 || !param[2] || param[2]->Type() != tvtObject)
        return TJS_E_BADPARAMCOUNT;
    const auto intArg = [&](tjs_int idx, tjs_int def) -> tjs_int {
        return (numparams > idx && param[idx] && param[idx]->Type() != tvtVoid)
                   ? static_cast<tjs_int>(param[idx]->AsInteger())
                   : def;
    };
    iTJSDispatch2* params = (numparams > 7 && param[7] && param[7]->Type() == tvtObject)
                                ? param[7]->AsObjectNoAddRef()
                                : nullptr;
    ApplyLayerGlitch(objthis, param[2]->AsObjectNoAddRef(),
                     intArg(0, 0), intArg(1, 0),
                     intArg(3, 0), intArg(4, 0),
                     intArg(5, -1), intArg(6, -1),
                     params);
    if (result)
        result->Clear();
    return TJS_S_OK;
}

tjs_error DoGlitchCallback(tTJSVariant* result,
                           tjs_int numparams,
                           tTJSVariant** param,
                           iTJSDispatch2* objthis)
{
    if (numparams < 1 || !param[0] || param[0]->Type() != tvtObject)
        return TJS_E_BADPARAMCOUNT;
    iTJSDispatch2* params = (numparams > 1 && param[1] && param[1]->Type() == tvtObject)
                                ? param[1]->AsObjectNoAddRef()
                                : nullptr;
    ApplyLayerGlitch(objthis, param[0]->AsObjectNoAddRef(), 0, 0, 0, 0, -1, -1, params);
    if (result)
        result->Clear();
    return TJS_S_OK;
}

GlitchTransProvider* g_glitchProvider = nullptr;
GlitchTransProvider* g_fadeGlitchProvider = nullptr;
GlitchTransProvider* g_loopGlitchProvider = nullptr;

void PreRegist_GlitchEffect()
{
    if (!g_glitchProvider)
    {
        g_glitchProvider = new GlitchTransProvider(TJS_N("glitch"), GlitchMode::Exchange);
        TVPAddTransHandlerProvider(g_glitchProvider);
    }
    if (!g_fadeGlitchProvider)
    {
        g_fadeGlitchProvider = new GlitchTransProvider(TJS_N("fadeglitch"), GlitchMode::Fade);
        TVPAddTransHandlerProvider(g_fadeGlitchProvider);
    }
    if (!g_loopGlitchProvider)
    {
        g_loopGlitchProvider = new GlitchTransProvider(TJS_N("loopglitch"), GlitchMode::Loop);
        TVPAddTransHandlerProvider(g_loopGlitchProvider);
    }
}

void PostUnregist_GlitchEffect()
{
    if (g_glitchProvider)
    {
        TVPRemoveTransHandlerProvider(g_glitchProvider);
        g_glitchProvider->Release();
        g_glitchProvider = nullptr;
    }
    if (g_fadeGlitchProvider)
    {
        TVPRemoveTransHandlerProvider(g_fadeGlitchProvider);
        g_fadeGlitchProvider->Release();
        g_fadeGlitchProvider = nullptr;
    }
    if (g_loopGlitchProvider)
    {
        TVPRemoveTransHandlerProvider(g_loopGlitchProvider);
        g_loopGlitchProvider->Release();
        g_loopGlitchProvider = nullptr;
    }
}
} // namespace

NCB_PRE_REGIST_CALLBACK(PreRegist_GlitchEffect);
NCB_POST_UNREGIST_CALLBACK(PostUnregist_GlitchEffect);
NCB_ATTACH_FUNCTION(glitchCopy, Layer, GlitchCopyCallback);
NCB_ATTACH_FUNCTION(doGlitch, Layer, DoGlitchCallback);
