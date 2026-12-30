// wvdecoder.cpp
// Implements WaveSoundData (plus WaveSoundData.F32 and WaveSoundData.S16) backed
// by TVPCreateWaveDecoder (wuopus/wuvorbis/RIFF WAV).

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "LayerBitmap.h"
#include "TVPMsg.h"
#include "TVPScript.h"
#include "TVPStorage.h"
#include "TVPWaveManager.h"
#include "WaveFormatConverter.h"
#include "tjsNativeLayer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#define NCB_MODULE_NAME TJS_N("wvdecoder.dll")

namespace
{
constexpr tjs_uint64 kMaxDecodeFrames = 16ull * 1024ull * 1024ull;
constexpr tjs_uint kDecodeChunkFrames = 4096u;

void WriteLe16(std::vector<tjs_uint8>& out, uint16_t v)
{
    out.push_back(static_cast<tjs_uint8>(v & 0xFFu));
    out.push_back(static_cast<tjs_uint8>((v >> 8) & 0xFFu));
}

void WriteLe32(std::vector<tjs_uint8>& out, uint32_t v)
{
    out.push_back(static_cast<tjs_uint8>(v & 0xFFu));
    out.push_back(static_cast<tjs_uint8>((v >> 8) & 0xFFu));
    out.push_back(static_cast<tjs_uint8>((v >> 16) & 0xFFu));
    out.push_back(static_cast<tjs_uint8>((v >> 24) & 0xFFu));
}

class WaveSoundDataBase
{
protected:
    bool isFloat_ = false;
    tjs_uint channels_ = 0;
    tjs_uint frequency_ = 0;
    std::vector<int16_t> s16_;
    std::vector<float> f32_;

    void clearSamples()
    {
        channels_ = 0;
        frequency_ = 0;
        s16_.clear();
        f32_.clear();
    }

    size_t frameCount() const
    {
        if (channels_ == 0)
            return 0;
        return (isFloat_ ? f32_.size() : s16_.size()) / channels_;
    }

    bool computeRange(tjs_int numparams,
                      tTJSVariant** param,
                      tjs_int startIdx,
                      size_t totalFrames,
                      size_t& start,
                      size_t& count) const
    {
        tjs_int64 s = 0;
        if (numparams > startIdx && param[startIdx] && param[startIdx]->Type() != tvtVoid)
            s = param[startIdx]->AsInteger();
        if (s < 0)
            s = 0;
        if (static_cast<size_t>(s) >= totalFrames)
        {
            start = totalFrames;
            count = 0;
            return true;
        }
        start = static_cast<size_t>(s);
        size_t remain = totalFrames - start;
        if (numparams > startIdx + 1 && param[startIdx + 1] &&
            param[startIdx + 1]->Type() != tvtVoid)
        {
            tjs_int64 c = param[startIdx + 1]->AsInteger();
            if (c < 0)
                c = 0;
            count = std::min(remain, static_cast<size_t>(c));
        }
        else
        {
            count = remain;
        }
        return true;
    }

public:
    explicit WaveSoundDataBase(bool isFloat) : isFloat_(isFloat) {}
    virtual ~WaveSoundDataBase() = default;

    bool open(ttstr storage)
    {
        if (storage.IsEmpty())
            TVPThrowExceptionMessage(TJS_N("cannot file open: %1"), storage);
        if (!TVPIsExistentStorage(storage))
            TVPThrowExceptionMessage(TJS_N("cannot file open: %1"), storage);

        std::unique_ptr<tTVPWaveDecoder> decoder(TVPCreateWaveDecoder(storage));
        if (!decoder)
            TVPThrowExceptionMessage(TJS_N("unknown file format: %1"), storage);

        tTVPWaveFormat fmt{};
        decoder->GetFormat(fmt);
        if (fmt.Channels == 0 || fmt.Channels > 16 || fmt.SamplesPerSec == 0 ||
            fmt.BytesPerSample == 0 || fmt.BytesPerSample > 8)
            TVPThrowExceptionMessage(TJS_N("cannot decode: %1"), storage);
        if (fmt.TotalSamples > kMaxDecodeFrames)
            TVPThrowExceptionMessage(TJS_N("cannot decode: %1"), storage);

        clearSamples();
        const size_t chunkBytes =
            static_cast<size_t>(kDecodeChunkFrames) * fmt.Channels * fmt.BytesPerSample;
        std::vector<tjs_uint8> raw(chunkBytes);
        std::vector<int16_t> tmp16(static_cast<size_t>(kDecodeChunkFrames) * fmt.Channels);
        std::vector<float> tmpF32(static_cast<size_t>(kDecodeChunkFrames) * fmt.Channels);

        if (fmt.TotalSamples > 0 && fmt.TotalSamples <= kMaxDecodeFrames)
        {
            const size_t reserveCount = static_cast<size_t>(fmt.TotalSamples) * fmt.Channels;
            if (isFloat_)
                f32_.reserve(reserveCount);
            else
                s16_.reserve(reserveCount);
        }

        tjs_uint64 totalDecoded = 0;
        for (;;)
        {
            tjs_uint rendered = 0;
            const bool more = decoder->Render(raw.data(), kDecodeChunkFrames, rendered);
            if (rendered > 0)
            {
                if (rendered > kDecodeChunkFrames)
                    rendered = kDecodeChunkFrames;
                if (totalDecoded + rendered > kMaxDecodeFrames)
                    break;
                const size_t samples = static_cast<size_t>(rendered) * fmt.Channels;
                if (isFloat_)
                {
                    TVPConvertPCMToFloat(tmpF32.data(), raw.data(), fmt,
                                         static_cast<tjs_int>(rendered));
                    f32_.insert(f32_.end(), tmpF32.begin(), tmpF32.begin() + samples);
                }
                else
                {
                    TVPConvertPCMTo16bits(tmp16.data(), raw.data(), fmt,
                                          static_cast<tjs_int>(rendered), false);
                    s16_.insert(s16_.end(), tmp16.begin(), tmp16.begin() + samples);
                }
                totalDecoded += rendered;
            }
            if (!more || rendered == 0)
                break;
        }

        channels_ = fmt.Channels;
        frequency_ = fmt.SamplesPerSec;
        return true;
    }

    void close() { clearSamples(); }
    void finalize() { clearSamples(); }

    tjs_int getChannels() const { return static_cast<tjs_int>(channels_); }
    tjs_int getFrequency() const { return static_cast<tjs_int>(frequency_); }
    tjs_int64 getSamples() const { return static_cast<tjs_int64>(frameCount()); }
    double getTotalTime() const
    {
        if (frequency_ == 0)
            return 0.0;
        return static_cast<double>(frameCount()) * 1000.0 / static_cast<double>(frequency_);
    }
    tjs_int64 getFormat() const
    {
        return (static_cast<tjs_int64>(channels_) << 24) | (isFloat_ ? 0x10020LL : 0x10LL);
    }
    tjs_int64 getRawData() const
    {
        const void* ptr = isFloat_ ? static_cast<const void*>(f32_.data())
                                   : static_cast<const void*>(s16_.data());
        return reinterpret_cast<tjs_int64>(ptr);
    }

    static tjs_error getSampleRaw(tTJSVariant* result,
                                  tjs_int numparams,
                                  tTJSVariant** param,
                                  WaveSoundDataBase* self)
    {
        if (!self || !result)
            return TJS_S_OK;
        if (numparams < 1 || !param[0])
        {
            result->Clear();
            return TJS_S_OK;
        }
        const tjs_int64 frame = param[0]->AsInteger();
        const tjs_int64 ch = (numparams >= 2 && param[1] && param[1]->Type() != tvtVoid)
                                 ? param[1]->AsInteger()
                                 : 0;
        const size_t frames = self->frameCount();
        if (frame < 0 || static_cast<uint64_t>(frame) >= frames || ch < 0 ||
            static_cast<uint64_t>(ch) >= self->channels_)
        {
            result->Clear();
            return TJS_S_OK;
        }
        const size_t idx = static_cast<size_t>(frame) * self->channels_ + static_cast<size_t>(ch);
        if (self->isFloat_)
            *result = static_cast<double>(self->f32_[idx]);
        else
            *result = static_cast<tjs_int>(self->s16_[idx]);
        return TJS_S_OK;
    }

    static tjs_error setSampleRaw(tTJSVariant* result,
                                  tjs_int numparams,
                                  tTJSVariant** param,
                                  WaveSoundDataBase* self)
    {
        if (!self)
            return TJS_S_OK;
        if (numparams < 2 || !param[0])
            return TJS_E_BADPARAMCOUNT;
        const tjs_int64 frame = param[0]->AsInteger();
        const tjs_int64 ch = (numparams >= 3 && param[2] && param[2]->Type() != tvtVoid)
                                 ? param[2]->AsInteger()
                                 : 0;
        const size_t frames = self->frameCount();
        if (frame < 0 || static_cast<uint64_t>(frame) >= frames || ch < 0 ||
            static_cast<uint64_t>(ch) >= self->channels_)
        {
            if (result)
                result->Clear();
            return TJS_S_OK;
        }
        const size_t idx = static_cast<size_t>(frame) * self->channels_ + static_cast<size_t>(ch);
        if (self->isFloat_)
        {
            const float prev = self->f32_[idx];
            const float next = (param[1] && param[1]->Type() != tvtVoid)
                                   ? static_cast<float>(param[1]->AsReal())
                                   : 0.0f;
            self->f32_[idx] = next;
            if (result)
                *result = static_cast<double>(prev);
        }
        else
        {
            const int16_t prev = self->s16_[idx];
            const tjs_int64 raw =
                (param[1] && param[1]->Type() != tvtVoid) ? param[1]->AsInteger() : 0;
            self->s16_[idx] = static_cast<int16_t>(std::max<tjs_int64>(-32768, std::min<tjs_int64>(32767, raw)));
            if (result)
                *result = static_cast<tjs_int>(prev);
        }
        return TJS_S_OK;
    }

    static tjs_error getLipSyncRaw(tTJSVariant* result,
                                   tjs_int numparams,
                                   tTJSVariant** param,
                                   WaveSoundDataBase* self)
    {
        if (!self)
            return TJS_S_OK;
        if (numparams < 2 || !param[0] || param[0]->Type() != tvtObject)
        {
            if (result)
                *result = 0;
            return TJS_S_OK;
        }
        const tjs_uint ch = self->channels_;
        const size_t frames = self->frameCount();
        if (ch == 0 || frames == 0)
        {
            if (result)
                *result = 0;
            return TJS_S_OK;
        }
        tTJSVariantClosure func = param[0]->AsObjectClosureNoAddRef();
        if (!func.Object)
        {
            if (result)
                *result = 0;
            return TJS_S_OK;
        }
        const tjs_int64 step = param[1] ? param[1]->AsInteger() : 0;
        size_t start = 0;
        size_t count = 0;
        self->computeRange(numparams, param, 2, frames, start, count);

        // Snapshot peak values before invoking JS/TJS callbacks to avoid re-entrancy UAF/OOB.
        const size_t end = (start + count) * ch;
        size_t at = start * ch;
        std::vector<double> peaks;
        while (at < end)
        {
            size_t stop = at;
            if (step > 0)
            {
                const size_t remainFrames = (end - at) / ch;
                const size_t chunkFrames =
                    static_cast<uint64_t>(step) < remainFrames ? static_cast<size_t>(step) : remainFrames;
                stop = at + chunkFrames * ch;
            }
            double peakSq = 0.0;
            for (size_t i = at; i < stop; ++i)
            {
                const double s = self->isFloat_
                                     ? static_cast<double>(self->f32_[i])
                                     : static_cast<double>(self->s16_[i]);
                const double sq = s * s;
                if (sq > peakSq)
                    peakSq = sq;
            }
            at = (stop > at) ? stop : end;
            peaks.push_back(peakSq);
        }
        tjs_int64 calls = 0;
        for (double peakSq : peaks)
        {
            tTJSVariant vPeak(peakSq);
            tTJSVariant vIdx(calls);
            tTJSVariant* args[2] = {&vPeak, &vIdx};
            func.FuncCall(0, nullptr, nullptr, nullptr, 2, args, nullptr);
            ++calls;
        }
        if (result)
            *result = calls;
        return TJS_S_OK;
    }

    static tjs_error foreachRaw(tTJSVariant* result,
                                tjs_int numparams,
                                tTJSVariant** param,
                                WaveSoundDataBase* self)
    {
        if (!self || numparams < 1 || !param[0] || param[0]->Type() != tvtObject)
            return TJS_S_OK;
        const tjs_uint ch = self->channels_;
        const size_t frames = self->frameCount();
        if (ch == 0 || frames == 0)
            return TJS_S_OK;
        tTJSVariantClosure func = param[0]->AsObjectClosureNoAddRef();
        if (!func.Object)
            return TJS_S_OK;

        size_t start = 0;
        size_t count = 0;
        self->computeRange(numparams, param, 1, frames, start, count);
        for (size_t f = start; f < start + count; ++f)
        {
            for (tjs_uint c = 0; c < ch; ++c)
            {
                if (self->channels_ != ch || f >= self->frameCount())
                {
                    if (result)
                        result->Clear();
                    return TJS_S_OK;
                }
                const size_t idx = f * ch + c;
                tTJSVariant vVal = self->isFloat_
                                       ? tTJSVariant(static_cast<double>(self->f32_[idx]))
                                       : tTJSVariant(static_cast<tjs_int>(self->s16_[idx]));
                tTJSVariant vFrame(static_cast<tjs_int64>(f));
                tTJSVariant vCh(static_cast<tjs_int>(c));
                tTJSVariant ret;
                tTJSVariant* args[3] = {&vVal, &vFrame, &vCh};
                if (TJS_SUCCEEDED(func.FuncCall(0, nullptr, nullptr, &ret, 3, args, nullptr)) &&
                    (ret.Type() == tvtInteger || ret.Type() == tvtReal))
                {
                    if (self->channels_ != ch || f >= self->frameCount())
                    {
                        if (result)
                            result->Clear();
                        return TJS_S_OK;
                    }
                    if (self->isFloat_)
                        self->f32_[idx] = static_cast<float>(ret.AsReal());
                    else
                        self->s16_[idx] = static_cast<int16_t>(
                            std::max<tjs_int64>(-32768, std::min<tjs_int64>(32767, ret.AsInteger())));
                }
            }
        }
        if (result)
            result->Clear();
        return TJS_S_OK;
    }

    static tjs_error makeThumbnailRaw(tTJSVariant* result,
                                      tjs_int numparams,
                                      tTJSVariant** param,
                                      WaveSoundDataBase* self)
    {
        if (!self || numparams < 2 || !param[0] || param[0]->Type() != tvtObject)
            return TJS_S_OK;
        tTJSNI_BaseLayer* layer = nullptr;
        iTJSDispatch2* obj = param[0]->AsObjectNoAddRef();
        if (!obj || TJS_FAILED(obj->NativeInstanceSupport(
                        TJS_NIS_GETINSTANCE, tTJSNC_Layer::ClassID,
                        reinterpret_cast<iTJSNativeInstance**>(&layer))) ||
            !layer)
            return TJS_S_OK;
        tTVPBaseTexture* img = layer->GetMainImage();
        if (!img || !img->Is32BPP() || self->channels_ == 0 || self->frameCount() == 0)
            return TJS_S_OK;

        const tjs_uint w = img->GetWidth();
        const tjs_uint h = img->GetHeight();
        if (w == 0 || h == 0)
            return TJS_S_OK;

        const tjs_uint32 argb = static_cast<tjs_uint32>(param[1]->AsInteger());
        // Engine framebuffer uses 0xAABBGGRR.
        const tjs_uint32 px = (argb & 0xFF00FF00u) | ((argb & 0x00FF0000u) >> 16) |
                              ((argb & 0x000000FFu) << 16);
        tjs_int channel = (numparams >= 3 && param[2] && param[2]->Type() != tvtVoid)
                              ? static_cast<tjs_int>(param[2]->AsInteger())
                              : -1;
        if (channel >= static_cast<tjs_int>(self->channels_))
            channel = -1;

        size_t start = 0;
        size_t count = 0;
        self->computeRange(numparams, param, 3, self->frameCount(), start, count);
        if (count == 0)
            return TJS_S_OK;

        const tjs_int pitch = img->GetPitchBytes();
        tjs_uint8* base = static_cast<tjs_uint8*>(img->GetScanLineForWrite(0));
        if (!base)
            return TJS_S_OK;

        const size_t cols = std::min<size_t>(count, w);
        tjs_int64 acc = static_cast<tjs_int64>(count >> 1);
        size_t x = 0;
        float lo = 0.0f;
        float hi = 0.0f;
        for (size_t f = start; f < start + count; ++f)
        {
            const tjs_uint cStart = channel >= 0 ? static_cast<tjs_uint>(channel) : 0;
            const tjs_uint cEnd = channel >= 0 ? static_cast<tjs_uint>(channel + 1) : self->channels_;
            for (tjs_uint c = cStart; c < cEnd; ++c)
            {
                const size_t idx = f * self->channels_ + c;
                const float v = self->isFloat_ ? self->f32_[idx] : (self->s16_[idx] / 32768.0f);
                if (std::isfinite(v))
                {
                    if (v < lo) lo = v;
                    if (v > hi) hi = v;
                }
            }
            acc -= static_cast<tjs_int64>(cols);
            if (acc < 0)
            {
                acc += static_cast<tjs_int64>(count);
                if (x < w)
                {
                    const double yLo = std::max(0.0, std::min(static_cast<double>(h - 1), (lo * 0.5 + 0.5) * h));
                    const double yHi = std::max(0.0, std::min(static_cast<double>(h - 1), (hi * 0.5 + 0.5) * h));
                    tjs_int y0 = static_cast<tjs_int>(std::llround(yLo));
                    tjs_int y1 = static_cast<tjs_int>(std::llround(yHi));
                    for (tjs_int y = y0; y <= y1; ++y)
                        reinterpret_cast<tjs_uint32*>(base + static_cast<ptrdiff_t>(y) * pitch)[x] = px;
                }
                ++x;
                lo = 0.0f;
                hi = 0.0f;
            }
        }
        layer->SetImageModified(true);
        layer->Update(tTVPRect(0, 0, static_cast<tjs_int>(w), static_cast<tjs_int>(h)));
        if (result)
            result->Clear();
        return TJS_S_OK;
    }

    static tjs_error saveRaw(tTJSVariant* result,
                             tjs_int numparams,
                             tTJSVariant** param,
                             WaveSoundDataBase* self)
    {
        if (!self || numparams < 1 || !param[0])
            return TJS_E_BADPARAMCOUNT;
        const ttstr name(*param[0]);
        bool asFloat = false;
        if (numparams >= 2 && param[1] && param[1]->Type() != tvtVoid)
        {
            if (param[1]->Type() == tvtString)
            {
                const ttstr fmt(*param[1]);
                if (fmt == TJS_N("F32"))
                    asFloat = true;
                else if (fmt != TJS_N("S16"))
                    TVPThrowExceptionMessage(TJS_N("invalid save format: %1"), fmt);
            }
            else
            {
                asFloat = param[1]->operator bool();
            }
        }
        if (self->channels_ == 0 || self->frequency_ == 0)
            TVPThrowExceptionMessage(TJS_N("save failure: %1"), name);

        const uint64_t totalSamples64 =
            static_cast<uint64_t>(self->frameCount()) * static_cast<uint64_t>(self->channels_);
        const uint32_t bytesPer = asFloat ? 4u : 2u;
        if (totalSamples64 > (0xFFFFFFFFULL - 44ULL) / bytesPer)
            TVPThrowExceptionMessage(TJS_N("save failure: %1"), name);
        const size_t totalSamples = static_cast<size_t>(totalSamples64);
        const uint32_t dataBytes = static_cast<uint32_t>(totalSamples64 * bytesPer);
        const uint64_t byteRate64 =
            static_cast<uint64_t>(self->frequency_) * self->channels_ * bytesPer;
        if (byteRate64 > 0xFFFFFFFFULL)
            TVPThrowExceptionMessage(TJS_N("save failure: %1"), name);

        std::vector<tjs_uint8> wav;
        wav.reserve(44 + dataBytes);
        wav.insert(wav.end(), {'R', 'I', 'F', 'F'});
        WriteLe32(wav, 36u + dataBytes);
        wav.insert(wav.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
        WriteLe32(wav, 16u);
        WriteLe16(wav, asFloat ? 3u : 1u);
        WriteLe16(wav, static_cast<uint16_t>(self->channels_));
        WriteLe32(wav, static_cast<uint32_t>(self->frequency_));
        WriteLe32(wav, static_cast<uint32_t>(byteRate64));
        WriteLe16(wav, static_cast<uint16_t>(self->channels_ * bytesPer));
        WriteLe16(wav, static_cast<uint16_t>(bytesPer * 8u));
        wav.insert(wav.end(), {'d', 'a', 't', 'a'});
        WriteLe32(wav, dataBytes);

        for (size_t i = 0; i < totalSamples; ++i)
        {
            const float rawF = self->isFloat_ ? self->f32_[i] : (self->s16_[i] / 32768.0f);
            const float f = std::isfinite(rawF) ? rawF : 0.0f;
            if (asFloat)
            {
                uint32_t bits = 0;
                std::memcpy(&bits, &f, sizeof(bits));
                WriteLe32(wav, bits);
            }
            else
            {
                const double scaled = std::max(-32768.0, std::min(32767.0, static_cast<double>(f) * 32768.0));
                const int16_t s = static_cast<int16_t>(std::llround(scaled));
                WriteLe16(wav, static_cast<uint16_t>(s));
            }
        }

        std::unique_ptr<tTJSBinaryStream> stream(TVPCreateStream(name, TJS_BS_WRITE));
        if (!stream)
            TVPThrowExceptionMessage(TJS_N("save failure: %1"), name);
        stream->WriteBuffer(wav.data(), static_cast<tjs_uint>(wav.size()));
        if (result)
            *result = 1;
        return TJS_S_OK;
    }
};

class WaveSoundData : public WaveSoundDataBase
{
public:
    WaveSoundData() : WaveSoundDataBase(false) {}
    static tjs_error factory(WaveSoundData** result, tjs_int numparams, tTJSVariant** param, iTJSDispatch2*)
    {
        auto* inst = new WaveSoundData();
        if (numparams >= 1 && param && param[0] && param[0]->Type() != tvtVoid)
        {
            try
            {
                inst->open(ttstr(*param[0]));
            }
            catch (...)
            {
                delete inst;
                throw;
            }
        }
        *result = inst;
        return TJS_S_OK;
    }
};

class WaveSoundDataF32 : public WaveSoundDataBase
{
public:
    WaveSoundDataF32() : WaveSoundDataBase(true) {}
    static tjs_error factory(WaveSoundDataF32** result, tjs_int numparams, tTJSVariant** param, iTJSDispatch2*)
    {
        auto* inst = new WaveSoundDataF32();
        if (numparams >= 1 && param && param[0] && param[0]->Type() != tvtVoid)
        {
            try
            {
                inst->open(ttstr(*param[0]));
            }
            catch (...)
            {
                delete inst;
                throw;
            }
        }
        *result = inst;
        return TJS_S_OK;
    }
};

class WaveSoundDataS16 : public WaveSoundDataBase
{
public:
    WaveSoundDataS16() : WaveSoundDataBase(false) {}
    static tjs_error factory(WaveSoundDataS16** result, tjs_int numparams, tTJSVariant** param, iTJSDispatch2*)
    {
        auto* inst = new WaveSoundDataS16();
        if (numparams >= 1 && param && param[0] && param[0]->Type() != tvtVoid)
        {
            try
            {
                inst->open(ttstr(*param[0]));
            }
            catch (...)
            {
                delete inst;
                throw;
            }
        }
        *result = inst;
        return TJS_S_OK;
    }
};

template<typename T>
struct WaveRawForward
{
    static tjs_error getSample(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::getSampleRaw(r, n, p, s); }
    static tjs_error setSample(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::setSampleRaw(r, n, p, s); }
    static tjs_error getLipSync(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::getLipSyncRaw(r, n, p, s); }
    static tjs_error foreach(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::foreachRaw(r, n, p, s); }
    static tjs_error makeThumbnail(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::makeThumbnailRaw(r, n, p, s); }
    static tjs_error save(tTJSVariant* r, tjs_int n, tTJSVariant** p, T* s) { return WaveSoundDataBase::saveRaw(r, n, p, s); }
};

void PreRegist_WvDecoder()
{
    try
    {
        ncbAutoRegister::LoadModule(TJS_N("wuopus.dll"));
        ncbAutoRegister::LoadModule(TJS_N("wuvorbis.dll"));
    }
    catch (...)
    {
    }
}

void PostRegist_WvDecoder()
{
    iTJSDispatch2* global = TVPGetScriptDispatch();
    if (!global)
        return;
    tTJSVariant ownerVar;
    if (TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("WaveSoundData"), nullptr,
                                      &ownerVar, global)) &&
        ownerVar.Type() == tvtObject)
    {
        iTJSDispatch2* owner = ownerVar.AsObjectNoAddRef();
        const tjs_char* subs[][2] = {
            {TJS_N("WaveSoundDataF32"), TJS_N("F32")},
            {TJS_N("WaveSoundDataS16"), TJS_N("S16")},
        };
        for (const auto& entry : subs)
        {
            tTJSVariant clsVar;
            if (TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, entry[0], nullptr, &clsVar,
                                              global)) &&
                clsVar.Type() == tvtObject)
            {
                owner->PropSet(TJS_MEMBERENSURE, entry[1], nullptr, &clsVar, owner);
            }
        }
    }
    global->Release();
}
} // namespace

NCB_PRE_REGIST_CALLBACK(PreRegist_WvDecoder);

#define REGISTER_WAVE_SOUND_DATA_MEMBERS(CLS) \
    Factory(&CLS::factory); \
    NCB_METHOD(open); \
    NCB_METHOD(close); \
    NCB_METHOD_DIFFER(clear, close); \
    NCB_METHOD(finalize); \
    NCB_METHOD_RAW_CALLBACK(getSample, &WaveRawForward<CLS>::getSample, 0); \
    NCB_METHOD_RAW_CALLBACK(setSample, &WaveRawForward<CLS>::setSample, 0); \
    NCB_METHOD_RAW_CALLBACK(getLipSync, &WaveRawForward<CLS>::getLipSync, 0); \
    NCB_METHOD_RAW_CALLBACK(foreach, &WaveRawForward<CLS>::foreach, 0); \
    NCB_METHOD_RAW_CALLBACK(makeThumbnail, &WaveRawForward<CLS>::makeThumbnail, 0); \
    NCB_METHOD_RAW_CALLBACK(save, &WaveRawForward<CLS>::save, 0); \
    NCB_PROPERTY_RO(channels, getChannels); \
    NCB_PROPERTY_RO(frequency, getFrequency); \
    NCB_PROPERTY_RO(sampleRate, getFrequency); \
    NCB_PROPERTY_RO(samples, getSamples); \
    NCB_PROPERTY_RO(totalSamples, getSamples); \
    NCB_PROPERTY_RO(totalTime, getTotalTime); \
    NCB_PROPERTY_RO(format, getFormat); \
    NCB_PROPERTY_RO(rawdata, getRawData)

NCB_REGISTER_CLASS(WaveSoundData) { REGISTER_WAVE_SOUND_DATA_MEMBERS(WaveSoundData); }
NCB_REGISTER_CLASS(WaveSoundDataF32) { REGISTER_WAVE_SOUND_DATA_MEMBERS(WaveSoundDataF32); }
NCB_REGISTER_CLASS(WaveSoundDataS16) { REGISTER_WAVE_SOUND_DATA_MEMBERS(WaveSoundDataS16); }

NCB_POST_REGIST_CALLBACK(PostRegist_WvDecoder);
