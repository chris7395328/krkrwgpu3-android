// mojibake.cpp
// Attaches Scripts.makeMojibake(text[, modeOrRatio, seed]) to produce
// deterministic mojibake strings safely in valid UTF-8.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "TVPScript.h"
#include "tjsUtils.h"
#include "u2e.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

extern "C" int gbk_mbtowc(unsigned short* wc, const unsigned char* s);

#define NCB_MODULE_NAME TJS_N("mojibake.dll")

namespace
{
void AppendUtf8(std::string& out, uint32_t cp)
{
    if (cp <= 0x7Fu)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp <= 0x7FFu)
    {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0xFFFFu)
    {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
    else if (cp <= 0x10FFFFu)
    {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

void EncodeEucToSjis(uint16_t euc, std::vector<unsigned char>& out)
{
    if (euc < 0x80u)
    {
        out.push_back(static_cast<unsigned char>(euc));
        return;
    }
    unsigned char hi = static_cast<unsigned char>((euc >> 8) & 0xFFu);
    unsigned char lo = static_cast<unsigned char>(euc & 0xFFu);
    if (hi == 0x8Eu && lo >= 0xA1u && lo <= 0xDFu)
    {
        out.push_back(lo);
        return;
    }
    if (hi >= 0xA1u && hi <= 0xFEu && lo >= 0xA1u && lo <= 0xFEu)
    {
        unsigned int j1 = hi - 0x80u;
        unsigned int j2 = lo - 0x80u;
        unsigned char s1 = static_cast<unsigned char>(((j1 + 1u) >> 1) + (j1 <= 0x5Eu ? 0x70u : 0xB0u));
        unsigned char s2 = static_cast<unsigned char>(j2 + ((j1 & 1u) ? (j2 <= 0x5Fu ? 0x1Fu : 0x20u) : 0x7Eu));
        out.push_back(s1);
        out.push_back(s2);
        return;
    }
    out.push_back(hi);
    out.push_back(lo);
}

std::string DecodeAsGbkUtf8(const std::vector<unsigned char>& bytes)
{
    std::string out;
    out.reserve(bytes.size() * 2);
    size_t i = 0;
    while (i < bytes.size())
    {
        unsigned char b = bytes[i];
        if (b < 0x80u)
        {
            out.push_back(static_cast<char>(b));
            ++i;
            continue;
        }
        unsigned short wc = 0;
        if (i + 1 < bytes.size())
        {
            int n = gbk_mbtowc(&wc, &bytes[i]);
            if (n == 2 && wc != 0 && !(wc >= 0xD800u && wc <= 0xDFFFu))
            {
                AppendUtf8(out, wc);
                i += 2;
                continue;
            }
        }
        // Deterministic printable fallback for unmapped trailing/single lead bytes.
        static const uint16_t kFallback[] = {
            0xFF66, 0xFF70, 0xFF9C, 0xFF9D, 0xFF9E, 0xFF9F, 0x25A1, 0x25C6,
            0x00A7, 0x00B6, 0x00D7, 0x00F7, 0x203B, 0x2588, 0x2592, 0x2593,
        };
        AppendUtf8(out, kFallback[b & 0x0Fu]);
        ++i;
    }
    return out;
}

uint32_t NextRng(uint32_t& state)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

tjs_error MakeMojibakeCallback(tTJSVariant* result,
                               tjs_int numparams,
                               tTJSVariant** param,
                               iTJSDispatch2* /*objthis*/)
{
    if (!result)
        return TJS_S_OK;
    if (numparams < 1 || !param[0] || param[0]->Type() == tvtVoid || param[0]->Type() == tvtObject)
    {
        *result = TJS_N("");
        return TJS_S_OK;
    }

    const ttstr input(*param[0]);
    if (input.IsEmpty())
    {
        *result = TJS_N("");
        return TJS_S_OK;
    }

    double ratio = 1.0;
    uint32_t seed = 0x5A3C9E17u;
    if (numparams >= 2 && param[1] && param[1]->Type() != tvtVoid)
    {
        if (param[1]->Type() == tvtReal || param[1]->Type() == tvtInteger)
        {
            const double v = param[1]->AsReal();
            if (std::isfinite(v))
                ratio = std::max(0.0, std::min(1.0, v));
        }
    }
    if (numparams >= 3 && param[2] && param[2]->Type() != tvtVoid)
    {
        seed = static_cast<uint32_t>(param[2]->AsInteger());
        if (seed == 0)
            seed = 0x5A3C9E17u;
    }

    const std::string utf8 = input.AsStdString();
    std::vector<unsigned char> rawBytes;
    rawBytes.reserve(utf8.size() * 2);

    const tjs_int64 wlen = TVPUtf8ToWideCharString(input.c_str(), nullptr);
    if (wlen <= 0)
    {
        *result = input;
        return TJS_S_OK;
    }
    std::vector<tjs_wchar> wide(static_cast<size_t>(wlen) + 1, 0);
    TVPUtf8ToWideCharString(input.c_str(), wide.data());

    std::string output;
    if (ratio >= 1.0)
    {
        for (tjs_int64 i = 0; i < wlen; ++i)
        {
            const uint16_t ch = static_cast<uint16_t>(wide[static_cast<size_t>(i)]);
            if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ')
            {
                rawBytes.push_back(static_cast<unsigned char>(ch));
                continue;
            }
            const uint16_t euc = u2e_tbl[ch];
            if (euc != 0)
            {
                EncodeEucToSjis(euc, rawBytes);
            }
            else if (ch < 0x80u)
            {
                rawBytes.push_back(static_cast<unsigned char>(ch));
            }
            else
            {
                // Preserve deterministic multi-byte corruption for chars absent from JIS.
                rawBytes.push_back(static_cast<unsigned char>(0x81u + ((ch >> 8) & 0x3Eu)));
                rawBytes.push_back(static_cast<unsigned char>(0x40u + (ch & 0x3Eu)));
            }
        }
        output = DecodeAsGbkUtf8(rawBytes);
    }
    else
    {
        for (tjs_int64 i = 0; i < wlen; ++i)
        {
            const uint16_t ch = static_cast<uint16_t>(wide[static_cast<size_t>(i)]);
            if (ch == '\r' || ch == '\n' || ch == '\t' || ch == ' ' || ratio <= 0.0 ||
                (static_cast<double>(NextRng(seed) & 0xFFFFu) / 65536.0) >= ratio)
            {
                AppendUtf8(output, ch);
                continue;
            }
            std::vector<unsigned char> one;
            const uint16_t euc = u2e_tbl[ch];
            if (euc != 0)
            {
                EncodeEucToSjis(euc, one);
            }
            else if (ch < 0x80u)
            {
                one.push_back(static_cast<unsigned char>(ch));
            }
            else
            {
                one.push_back(static_cast<unsigned char>(0x81u + ((ch >> 8) & 0x3Eu)));
                one.push_back(static_cast<unsigned char>(0x40u + (ch & 0x3Eu)));
            }
            output += DecodeAsGbkUtf8(one);
        }
    }

    *result = ttstr(output);
    return TJS_S_OK;
}

void PostRegist_Mojibake()
{
    iTJSDispatch2* global = TVPGetScriptDispatch();
    if (!global)
        return;
    tTJSVariant scriptsVar;
    tTJSVariant fnVar;
    if (TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("Scripts"), nullptr, &scriptsVar,
                                      global)) &&
        scriptsVar.Type() == tvtObject &&
        TJS_SUCCEEDED(scriptsVar.AsObjectNoAddRef()->PropGet(
            TJS_MEMBERMUSTEXIST, TJS_N("makeMojibake"), nullptr, &fnVar,
            scriptsVar.AsObjectNoAddRef())))
    {
        global->PropSet(TJS_MEMBERENSURE, TJS_N("makeMojibake"), nullptr, &fnVar, global);
    }
    global->Release();
}
} // namespace

NCB_ATTACH_FUNCTION(makeMojibake, Scripts, MakeMojibakeCallback);
NCB_POST_REGIST_CALLBACK(PostRegist_Mojibake);
