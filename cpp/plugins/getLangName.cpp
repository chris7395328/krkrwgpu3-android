// getLangName.cpp
// Exposes System.getCurrentUILangName(), System.getCurrentLocaleName(), and
// System.getLangName() using CLI overrides, SteamConfig.ini / ds.ini, or
// platform locale.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "Platform.h"
#include "TVPSettings.h"
#include "TVPStorage.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>

#define NCB_MODULE_NAME TJS_N("getLangName.dll")

namespace
{
std::string ToLowerAscii(std::string s)
{
    for (char& ch : s)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

std::string TrimAscii(const std::string& s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
        --end;
    return s.substr(start, end - start);
}

std::string MapSteamLangToLocale(const std::string& steamLang)
{
    const std::string l = ToLowerAscii(TrimAscii(steamLang));
    if (l == "schinese" || l == "zh-cn" || l == "zh_cn")
        return "zh-CN";
    if (l == "tchinese" || l == "zh-tw" || l == "zh_tw" || l == "zh-hk" || l == "zh_hk")
        return "zh-TW";
    if (l == "japanese" || l == "ja" || l == "ja-jp" || l == "ja_jp")
        return "ja-JP";
    if (l == "koreana" || l == "korean" || l == "ko" || l == "ko-kr" || l == "ko_kr")
        return "ko-KR";
    if (l == "english" || l == "en" || l == "en-us" || l == "en_us")
        return "en-US";
    if (l == "german" || l == "de")
        return "de-DE";
    if (l == "french" || l == "fr")
        return "fr-FR";
    if (l == "spanish" || l == "es")
        return "es-ES";
    if (l == "russian" || l == "ru")
        return "ru-RU";
    if (l == "italian" || l == "it")
        return "it-IT";
    if (l == "brazilian" || l == "pt-br" || l == "pt_br")
        return "pt-BR";
    if (l == "portuguese" || l == "pt" || l == "pt-pt" || l == "pt_pt")
        return "pt-PT";
    if (l == "latam" || l == "es-419")
        return "es-419";
    if (l == "thai" || l == "th")
        return "th-TH";
    if (l == "polish" || l == "pl")
        return "pl-PL";
    if (l == "turkish" || l == "tr")
        return "tr-TR";
    if (l == "ukrainian" || l == "uk")
        return "uk-UA";
    if (l == "vietnamese" || l == "vi")
        return "vi-VN";
    return {};
}

std::string NormalizeLocaleTag(const std::string& raw)
{
    std::string s = TrimAscii(raw);
    const size_t dot = s.find('.');
    if (dot != std::string::npos)
        s.resize(dot);
    const size_t at = s.find('@');
    if (at != std::string::npos)
        s.resize(at);
    if (s.empty() || ToLowerAscii(s) == "c" || ToLowerAscii(s) == "posix")
        return {};
    std::replace(s.begin(), s.end(), '_', '-');
    const size_t dash = s.find('-');
    if (dash == std::string::npos)
    {
        s = ToLowerAscii(s);
        return s;
    }
    std::string lang = ToLowerAscii(s.substr(0, dash));
    std::string sub = s.substr(dash + 1);
    const size_t dash2 = sub.find('-');
    if (dash2 != std::string::npos)
        sub.resize(dash2);
    if (lang.size() < 2 || lang.size() > 3)
        return {};
    if (sub.size() == 2 && std::isalpha(static_cast<unsigned char>(sub[0])) &&
        std::isalpha(static_cast<unsigned char>(sub[1])))
    {
        sub[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(sub[0])));
        sub[1] = static_cast<char>(std::toupper(static_cast<unsigned char>(sub[1])));
        return lang + "-" + sub;
    }
    if (sub.size() == 4)
    {
        sub = ToLowerAscii(sub);
        sub[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(sub[0])));
        return lang + "-" + sub;
    }
    if (!sub.empty())
        return lang + "-" + ToLowerAscii(sub);
    return lang;
}

std::string DecodeIniBytes(const std::string& raw)
{
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF)
    {
        return raw.substr(3);
    }
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFF &&
        static_cast<unsigned char>(raw[1]) == 0xFE)
    {
        std::string out;
        out.reserve(raw.size() / 2);
        for (size_t i = 2; i + 1 < raw.size(); i += 2)
        {
            const uint16_t ch = static_cast<uint16_t>(static_cast<unsigned char>(raw[i])) |
                                (static_cast<uint16_t>(static_cast<unsigned char>(raw[i + 1])) << 8);
            if (ch < 0x80)
                out.push_back(static_cast<char>(ch));
        }
        return out;
    }
    return raw;
}

std::string ReadLanguageFromIni(const char* filename)
{
    if (TVPProjectDir.IsEmpty())
        return {};
    ttstr path = TVPProjectDir + ttstr(filename);
    if (!TVPIsExistentStorageNoSearch(path))
        return {};
    try
    {
        std::unique_ptr<tTJSBinaryStream> stream(TVPCreateStream(path, TJS_BS_READ));
        if (!stream)
            return {};
        const tjs_uint64 size = stream->GetSize();
        if (size == 0 || size > 256 * 1024)
            return {};
        std::string raw(static_cast<size_t>(size), '\0');
        stream->ReadBuffer(&raw[0], static_cast<tjs_uint>(size));
        const std::string content = DecodeIniBytes(raw);
        size_t pos = 0;
        while (pos < content.size())
        {
            size_t eol = content.find_first_of("\r\n", pos);
            if (eol == std::string::npos)
                eol = content.size();
            std::string line = TrimAscii(content.substr(pos, eol - pos));
            pos = eol + 1;
            if (line.empty() || line[0] == ';' || line[0] == '#' || line[0] == '[')
                continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            if (ToLowerAscii(TrimAscii(line.substr(0, eq))) == "language")
            {
                std::string value = TrimAscii(line.substr(eq + 1));
                const size_t comment = value.find_first_of(";#");
                if (comment != std::string::npos)
                    value = TrimAscii(value.substr(0, comment));
                if (value.size() >= 2 &&
                    ((value.front() == '"' && value.back() == '"') ||
                     (value.front() == '\'' && value.back() == '\'')))
                {
                    value = value.substr(1, value.size() - 2);
                }
                if (!value.empty())
                    return value;
            }
        }
    }
    catch (...)
    {
    }
    return {};
}

std::string ResolveLocaleName()
{
    tTJSVariant opt;
    if (TVPGetCommandLine(TJS_N("-uilang"), &opt))
    {
        const std::string tag = NormalizeLocaleTag(ttstr(opt).AsStdString());
        if (!tag.empty())
            return tag;
    }
    if (TVPGetCommandLine(TJS_N("-steamlang"), &opt))
    {
        const std::string mapped = MapSteamLangToLocale(ttstr(opt).AsStdString());
        if (!mapped.empty())
            return mapped;
    }
    for (const char* ini : {"SteamConfig.ini", "ds.ini"})
    {
        const std::string lang = ReadLanguageFromIni(ini);
        if (!lang.empty())
        {
            const std::string mapped = MapSteamLangToLocale(lang);
            if (!mapped.empty())
                return mapped;
        }
    }
    const std::string sys = NormalizeLocaleTag(TVPGetCurrentLanguage());
    if (!sys.empty())
        return sys;
    return "zh-CN";
}

std::string ExtractUiLang(const std::string& locale)
{
    const size_t dash = locale.find('-');
    if (dash != std::string::npos && dash > 0)
        return locale.substr(0, dash);
    return locale.empty() ? "zh" : locale;
}

class SystemLangNameCompat
{
public:
    static ttstr getCurrentLocaleName() { return ttstr(ResolveLocaleName()); }
    static ttstr getCurrentUILangName() { return ttstr(ExtractUiLang(ResolveLocaleName())); }
    static ttstr getLangName() { return ttstr(ResolveLocaleName()); }
};
} // namespace

NCB_ATTACH_FUNCTION(getCurrentLocaleName, System, SystemLangNameCompat::getCurrentLocaleName);
NCB_ATTACH_FUNCTION(getCurrentUILangName, System, SystemLangNameCompat::getCurrentUILangName);
NCB_ATTACH_FUNCTION(getLangName, System, SystemLangNameCompat::getLangName);
