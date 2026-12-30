// getLangName.cpp
// Exposes System.getCurrentUILangName(), System.getCurrentLocaleName(), and
// System.getLangName() using CLI overrides, SteamConfig.ini / ds.ini, or
// platform locale.

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "Platform.h"
#include "PlatformFile.h"
#include "TVPSettings.h"
#include "TVPStorage.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <sys/stat.h>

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

std::string StripQuotesAndComment(std::string value)
{
    while (!value.empty() && value.back() == '\0')
        value.pop_back();
    if (value.size() >= 3 &&
        static_cast<unsigned char>(value[0]) == 0xEF &&
        static_cast<unsigned char>(value[1]) == 0xBB &&
        static_cast<unsigned char>(value[2]) == 0xBF)
    {
        value.erase(0, 3);
    }
    value = TrimAscii(value);
    const size_t comment = value.find_first_of(";#");
    if (comment != std::string::npos)
        value = TrimAscii(value.substr(0, comment));
    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') ||
         (value.front() == '\'' && value.back() == '\'')))
    {
        value = TrimAscii(value.substr(1, value.size() - 2));
    }
    while (!value.empty() && value.back() == '\0')
        value.pop_back();
    return value;
}

void AppendUtf8Codepoint(std::string& out, uint32_t cp)
{
    if (cp < 0x80)
    {
        out.push_back(static_cast<char>(cp));
    }
    else if (cp < 0x800)
    {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else if (cp < 0x10000)
    {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    else
    {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string DecodeUtf16ToUtf8(const std::string& raw, size_t startOffset, bool bigEndian)
{
    std::string out;
    out.reserve((raw.size() - startOffset) / 2 * 3);
    for (size_t i = startOffset; i + 1 < raw.size(); i += 2)
    {
        const unsigned char b0 = static_cast<unsigned char>(raw[i]);
        const unsigned char b1 = static_cast<unsigned char>(raw[i + 1]);
        uint32_t cp = bigEndian ? ((static_cast<uint32_t>(b0) << 8) | b1)
                                : (static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8));
        if (cp >= 0xD800 && cp <= 0xDBFF)
        {
            if (i + 3 < raw.size())
            {
                const unsigned char b2 = static_cast<unsigned char>(raw[i + 2]);
                const unsigned char b3 = static_cast<unsigned char>(raw[i + 3]);
                const uint32_t lo = bigEndian
                                        ? ((static_cast<uint32_t>(b2) << 8) | b3)
                                        : (static_cast<uint32_t>(b2) | (static_cast<uint32_t>(b3) << 8));
                if (lo >= 0xDC00 && lo <= 0xDFFF)
                {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
                else
                {
                    cp = 0xFFFD;
                }
            }
            else
            {
                cp = 0xFFFD;
            }
        }
        else if (cp >= 0xDC00 && cp <= 0xDFFF)
        {
            cp = 0xFFFD;
        }
        AppendUtf8Codepoint(out, cp);
    }
    while (!out.empty() && out.back() == '\0')
        out.pop_back();
    return out;
}

bool LooksLikeBomlessUtf16Le(const std::string& raw)
{
    if (raw.size() < 4 || (raw.size() % 2) != 0)
        return false;
    size_t effectiveSize = raw.size();
    while (effectiveSize >= 2 &&
           static_cast<unsigned char>(raw[effectiveSize - 2]) == 0x00 &&
           static_cast<unsigned char>(raw[effectiveSize - 1]) == 0x00)
    {
        effectiveSize -= 2;
    }
    if (effectiveSize < 4)
        return false;
    const size_t limit = std::min<size_t>(effectiveSize, 64);
    const size_t pairs = limit / 2;
    size_t evenZeros = 0;
    size_t asciiWidePairs = 0;
    for (size_t i = 0; i + 1 < limit; i += 2)
    {
        const unsigned char lo = static_cast<unsigned char>(raw[i]);
        const unsigned char hi = static_cast<unsigned char>(raw[i + 1]);
        if (lo == 0x00)
            ++evenZeros;
        else if (hi == 0x00 && lo >= 0x09 && lo < 0x80)
            ++asciiWidePairs;
    }
    return evenZeros == 0 && asciiWidePairs >= 2 && asciiWidePairs * 2 >= pairs;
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
        return DecodeUtf16ToUtf8(raw, 2, false);
    }
    if (raw.size() >= 2 &&
        static_cast<unsigned char>(raw[0]) == 0xFE &&
        static_cast<unsigned char>(raw[1]) == 0xFF)
    {
        return DecodeUtf16ToUtf8(raw, 2, true);
    }
    if (LooksLikeBomlessUtf16Le(raw))
    {
        return DecodeUtf16ToUtf8(raw, 0, false);
    }
    return raw;
}

ttstr EnsureTrailingSlash(ttstr dir)
{
    if (!dir.IsEmpty() && dir.GetLastChar() != TJS_N('/') && dir.GetLastChar() != TJS_N('\\'))
        dir += TJS_N('/');
    return dir;
}

ttstr FindEntryCaseInsensitive(const ttstr& dirUrl, const char* targetName, bool wantDir)
{
    if (dirUrl.IsEmpty())
        return {};
    try
    {
        const ttstr normalizedDir = EnsureTrailingSlash(dirUrl);
        const std::string targetLower = ToLowerAscii(targetName);
        const ttstr localDir = TVPGetLocallyAccessibleName(normalizedDir);
        if (!localDir.IsEmpty())
        {
            std::string matched;
            TVPListDir(localDir.AsStdString(), [&](const std::string& name, int mask) {
                if (!matched.empty())
                    return;
                const bool isDir = (mask & S_IFDIR) != 0;
                const bool isFile = (mask & S_IFREG) != 0;
                if (wantDir ? !isDir : !isFile)
                    return;
                if (ToLowerAscii(name) == targetLower)
                    matched = name;
            });
            if (!matched.empty())
                return normalizedDir + ttstr(matched);
        }
        if (!wantDir)
        {
            const ttstr direct = normalizedDir + ttstr(targetName);
            if (TVPIsExistentStorageNoSearch(direct))
                return direct;
        }
    }
    catch (...)
    {
    }
    return {};
}

std::string ReadSmallTextFile(const ttstr& path)
{
    if (path.IsEmpty())
        return {};
    try
    {
        if (!TVPIsExistentStorageNoSearch(path))
            return {};
        std::unique_ptr<tTJSBinaryStream> stream(TVPCreateStream(path, TJS_BS_READ));
        if (!stream)
            return {};
        const tjs_uint64 size = stream->GetSize();
        if (size == 0 || size > 256 * 1024)
            return {};
        std::string raw(static_cast<size_t>(size), '\0');
        stream->ReadBuffer(&raw[0], static_cast<tjs_uint>(size));
        return DecodeIniBytes(raw);
    }
    catch (...)
    {
        return {};
    }
}

std::string ParseLanguageFromIniContent(const std::string& content)
{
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
            std::string value = StripQuotesAndComment(line.substr(eq + 1));
            if (!value.empty())
                return value;
        }
    }
    return {};
}

std::string ParseForceLanguageContent(const std::string& content)
{
    size_t pos = 0;
    while (pos < content.size())
    {
        size_t eol = content.find_first_of("\r\n", pos);
        if (eol == std::string::npos)
            eol = content.size();
        std::string line = TrimAscii(content.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#')
            continue;
        std::string value = StripQuotesAndComment(line);
        if (!value.empty())
            return value;
    }
    return {};
}

std::string ReadLanguageFromDirIni(const ttstr& dirUrl, const char* filename)
{
    const ttstr found = FindEntryCaseInsensitive(dirUrl, filename, false);
    if (found.IsEmpty())
        return {};
    return ParseLanguageFromIniContent(ReadSmallTextFile(found));
}

std::string ReadConfiguredSteamLanguage()
{
    if (TVPProjectDir.IsEmpty())
        return {};
    static constexpr const char* kSteamInis[] = {
        "SteamConfig.ini",
        "steam_emu.ini",
        "tenoke.ini",
        "ALI213.ini",
        "SmartSteamEmu.ini",
    };
    const ttstr rootDir = EnsureTrailingSlash(TVPProjectDir);
    for (const char* ini : kSteamInis)
    {
        const std::string lang = ReadLanguageFromDirIni(rootDir, ini);
        if (!lang.empty())
            return lang;
    }
    const ttstr pluginDir = FindEntryCaseInsensitive(rootDir, "plugin", true);
    if (!pluginDir.IsEmpty())
    {
        for (const char* ini : kSteamInis)
        {
            const std::string lang = ReadLanguageFromDirIni(pluginDir, ini);
            if (!lang.empty())
                return lang;
        }
    }
    const ttstr steamSettingsDir = FindEntryCaseInsensitive(rootDir, "steam_settings", true);
    if (!steamSettingsDir.IsEmpty())
    {
        const ttstr forceLangPath = FindEntryCaseInsensitive(steamSettingsDir, "force_language.txt", false);
        if (!forceLangPath.IsEmpty())
        {
            const std::string lang = ParseForceLanguageContent(ReadSmallTextFile(forceLangPath));
            if (!lang.empty())
                return lang;
        }
        const std::string lang = ReadLanguageFromDirIni(steamSettingsDir, "configs.user.ini");
        if (!lang.empty())
            return lang;
    }
    return ReadLanguageFromDirIni(rootDir, "ds.ini");
}

std::string MapSteamLangToLocale(const std::string& steamLang)
{
    const std::string l = ToLowerAscii(TrimAscii(steamLang));
    if (l == "schinese" || l == "simplified chinese" || l == "chinese (simplified)" ||
        l == "zh-cn" || l == "zh_cn" || l == "zh-hans" || l == "zh_hans" ||
        l == "zh-sg" || l == "zh_sg" || l == "zh" || l == "chs" || l == "sc" || l == "cn" ||
        l == "简体" || l == "简体中文" || l == "中文")
        return "zh-CN";
    if (l == "tchinese" || l == "traditional chinese" || l == "chinese (traditional)" ||
        l == "zh-tw" || l == "zh_tw" || l == "zh-hk" || l == "zh_hk" ||
        l == "zh-mo" || l == "zh_mo" || l == "zh-hant" || l == "zh_hant" ||
        l == "cht" || l == "tc" || l == "tw" || l == "hk" ||
        l == "繁体" || l == "繁體" || l == "繁体中文" || l == "繁體中文")
        return "zh-TW";
    if (l == "japanese" || l == "ja" || l == "ja-jp" || l == "ja_jp" ||
        l == "jp" || l == "jpn" || l == "日本語" || l == "日语")
        return "ja-JP";
    if (l == "koreana" || l == "korean" || l == "ko" || l == "ko-kr" || l == "ko_kr" ||
        l == "kr" || l == "kor")
        return "ko-KR";
    if (l == "english" || l == "en" || l == "en-us" || l == "en_us" ||
        l == "en-gb" || l == "en_gb" || l == "eng" || l == "英文" || l == "英语")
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
    const std::string alias = MapSteamLangToLocale(s);
    if (!alias.empty())
        return alias;
    const size_t dash = s.find('-');
    if (dash == std::string::npos)
    {
        return ToLowerAscii(s);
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
        const std::string mapped = MapSteamLangToLocale(StripQuotesAndComment(ttstr(opt).AsStdString()));
        if (!mapped.empty())
            return mapped;
    }
    const std::string configured = ReadConfiguredSteamLanguage();
    if (!configured.empty())
    {
        const std::string mapped = MapSteamLangToLocale(configured);
        if (!mapped.empty())
            return mapped;
    }
    const std::string sys = NormalizeLocaleTag(TVPGetCurrentLanguage());
    if (!sys.empty())
        return sys;
    return "zh-CN";
}

class SystemLangNameCompat
{
public:
    static ttstr getCurrentLocaleName() { return ttstr(ResolveLocaleName()); }
    static ttstr getCurrentUILangName() { return ttstr(ResolveLocaleName()); }
    static ttstr getLangName() { return ttstr(ResolveLocaleName()); }
};
} // namespace

NCB_ATTACH_FUNCTION(getCurrentLocaleName, System, SystemLangNameCompat::getCurrentLocaleName);
NCB_ATTACH_FUNCTION(getCurrentUILangName, System, SystemLangNameCompat::getCurrentUILangName);
NCB_ATTACH_FUNCTION(getLangName, System, SystemLangNameCompat::getLangName);
