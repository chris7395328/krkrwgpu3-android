// krkrsteam.cpp
// Offline Steam class compatibility layer plus steam:// and steamfile:// storage
// media backed by TVPDataPath + "steam/".

#include "tjsCommHead.h"
#include "ncbind/ncbind.hpp"
#include "Platform.h"
#include "PlatformFile.h"
#include "TVPMsg.h"
#include "TVPSettings.h"
#include "TVPStorage.h"
#include "tjsDictionary.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>

#define NCB_MODULE_NAME TJS_N("krkrsteam.dll")

namespace
{
bool g_cloudEnabled = true;
bool g_mediaRegistered = false;
iTVPStorageMedia* g_steamMedia = nullptr;
iTVPStorageMedia* g_steamFileMedia = nullptr;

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

std::string ReadSmallTextFile(const ttstr& path)
{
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
        std::string content(static_cast<size_t>(size), '\0');
        stream->ReadBuffer(&content[0], static_cast<tjs_uint>(size));
        return content;
    }
    catch (...)
    {
        return {};
    }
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
    const std::string raw = ReadSmallTextFile(TVPProjectDir + ttstr(filename));
    if (raw.empty())
        return {};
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
                return ToLowerAscii(value);
        }
    }
    return {};
}

std::string ResolveSteamLanguage()
{
    tTJSVariant opt;
    if (TVPGetCommandLine(TJS_N("-steamlang"), &opt))
    {
        std::string val = TrimAscii(ttstr(opt).AsStdString());
        if (val.size() >= 2 &&
            ((val.front() == '"' && val.back() == '"') ||
             (val.front() == '\'' && val.back() == '\'')))
        {
            val = TrimAscii(val.substr(1, val.size() - 2));
        }
        val = ToLowerAscii(val);
        if (!val.empty())
            return val;
    }
    for (const char* ini : {"SteamConfig.ini", "ds.ini"})
    {
        const std::string val = ReadLanguageFromIni(ini);
        if (!val.empty())
            return val;
    }
    std::string locale = ToLowerAscii(TVPGetCurrentLanguage());
    std::replace(locale.begin(), locale.end(), '_', '-');
    if (locale.rfind("zh-tw", 0) == 0 || locale.rfind("zh-hk", 0) == 0 ||
        locale.rfind("zh-mo", 0) == 0 || locale.rfind("zh-hant", 0) == 0)
        return "tchinese";
    if (locale.rfind("zh", 0) == 0)
        return "schinese";
    if (locale.rfind("ja", 0) == 0)
        return "japanese";
    if (locale.rfind("ko", 0) == 0)
        return "koreana";
    if (locale.rfind("en", 0) == 0)
        return "english";
    return "schinese";
}

tjs_int ResolveSteamAppId()
{
    if (TVPProjectDir.IsEmpty())
        return 0;
    const std::string content = ReadSmallTextFile(TVPProjectDir + TJS_N("steam_appid.txt"));
    const std::string trimmed = TrimAscii(content);
    if (trimmed.empty())
        return 0;
    tjs_int64 value = 0;
    for (char ch : trimmed)
    {
        if (ch < '0' || ch > '9')
            break;
        value = value * 10 + (ch - '0');
        if (value > 0x7FFFFFFF)
            break;
    }
    return static_cast<tjs_int>(value);
}

ttstr SteamCloudRoot()
{
    ttstr root = TVPDataPath;
    if (root.IsEmpty())
        root = TVPProjectDir + TJS_N("savedata/");
    if (root.GetLastChar() != TJS_N('/'))
        root += TJS_N('/');
    root += TJS_N("steam/");
    return root;
}

bool SanitizeRelativePath(const std::string& input, std::string& out)
{
    if (input.find('\0') != std::string::npos || input.find('>') != std::string::npos ||
        input.find(':') != std::string::npos)
        return false;
    std::string norm = input;
    std::replace(norm.begin(), norm.end(), '\\', '/');
    size_t pos = 0;
    // Strip leading domain prefix like "./" or "/".
    while (pos < norm.size() && norm[pos] == '/')
        ++pos;
    if (pos + 2 <= norm.size() && norm[pos] == '.' && norm[pos + 1] == '/')
        pos += 2;
    while (pos < norm.size() && norm[pos] == '/')
        ++pos;

    std::vector<std::string> parts;
    while (pos <= norm.size())
    {
        size_t slash = norm.find('/', pos);
        if (slash == std::string::npos)
            slash = norm.size();
        const std::string seg = norm.substr(pos, slash - pos);
        if (seg == "..")
            return false;
        if (!seg.empty() && seg != ".")
            parts.push_back(seg);
        if (slash == norm.size())
            break;
        pos = slash + 1;
    }
    out.clear();
    for (size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0)
            out.push_back('/');
        out += parts[i];
    }
    return true;
}

ttstr ResolveCloudStorageUrl(const ttstr& domainAndPath, bool* ok = nullptr)
{
    std::string rel;
    std::string raw = domainAndPath.AsStdString();
    // Strip media domain token (e.g. "./foo" or "domain/foo").
    std::replace(raw.begin(), raw.end(), '\\', '/');
    const size_t slash = raw.find('/');
    if (slash != std::string::npos)
    {
        const std::string domain = raw.substr(0, slash);
        if (domain == "." || domain.empty())
            raw = raw.substr(slash + 1);
        else
            raw = raw.substr(slash + 1);
    }
    else if (raw == ".")
    {
        raw.clear();
    }
    const bool valid = SanitizeRelativePath(raw, rel);
    if (ok)
        *ok = valid;
    if (!valid)
        return {};
    return SteamCloudRoot() + ttstr(rel);
}

std::string NativeCloudDir()
{
    ttstr local = TVPGetLocallyAccessibleName(SteamCloudRoot());
    return local.AsStdString();
}

std::vector<std::pair<std::string, tjs_uint64>> ListCloudFiles()
{
    std::vector<std::pair<std::string, tjs_uint64>> files;
    const std::string dir = NativeCloudDir();
    if (dir.empty())
        return files;
    TVPListDir(dir, [&](const std::string& filename, int mask) {
        if ((mask & S_IFREG) == 0)
            return;
        struct stat st
        {
        };
        std::string full = dir;
        if (!full.empty() && full.back() != '/')
            full.push_back('/');
        full += filename;
        tjs_uint64 sz = 0;
        if (::lstat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0)
            sz = static_cast<tjs_uint64>(st.st_size);
        files.emplace_back(filename, sz);
    });
    std::sort(files.begin(), files.end());
    return files;
}

class SteamCloudStorageMedia : public tTVPStorageMedia
{
    ttstr name_;

public:
    explicit SteamCloudStorageMedia(const tjs_char* name) : name_(name) {}

    void GetName(ttstr& name) override { name = name_; }

    void NormalizeDomainName(ttstr& name) override
    {
        if (name.IsEmpty())
            name = TJS_N(".");
        name.ToLowerCase();
    }

    void NormalizePathName(ttstr& name) override
    {
        std::string s = name.AsStdString();
        std::replace(s.begin(), s.end(), '\\', '/');
        name = ttstr(s);
    }

    bool CheckExistentStorage(const ttstr& name) override
    {
        bool ok = false;
        const ttstr target = ResolveCloudStorageUrl(name, &ok);
        if (!ok || target.IsEmpty())
            return false;
        return TVPIsExistentStorageNoSearch(target);
    }

    tTJSBinaryStream* Open(const ttstr& name, tjs_uint32 flags) override
    {
        bool ok = false;
        const ttstr target = ResolveCloudStorageUrl(name, &ok);
        if (!ok || target.IsEmpty())
            TVPThrowExceptionMessage(TVPCannotOpenStorage, name);
        const tjs_uint32 access = flags & TJS_BS_ACCESS_MASK;
        if (access == TJS_BS_WRITE || access == TJS_BS_APPEND || access == TJS_BS_UPDATE)
        {
            const ttstr localDir = TVPGetLocallyAccessibleName(TVPExtractStoragePath(target));
            if (!localDir.IsEmpty())
                TVPCreateFolders(localDir);
        }
        return TVPCreateStream(target, flags);
    }

    void GetListAt(const ttstr& name, iTVPStorageLister* lister) override
    {
        if (!lister)
            return;
        bool ok = false;
        const ttstr target = ResolveCloudStorageUrl(name, &ok);
        if (!ok || target.IsEmpty())
            return;
        const ttstr localDir = TVPGetLocallyAccessibleName(target);
        if (localDir.IsEmpty())
            return;
        TVPListDir(localDir.AsStdString(), [&](const std::string& filename, int mask) {
            if (mask & S_IFREG)
                lister->Add(ttstr(filename));
        });
    }

    void GetLocallyAccessibleName(ttstr& name) override
    {
        bool ok = false;
        const ttstr target = ResolveCloudStorageUrl(name, &ok);
        if (!ok || target.IsEmpty())
        {
            name.Clear();
            return;
        }
        name = TVPGetLocallyAccessibleName(target);
    }
};

tTJSVariant MakeAchievementDict()
{
    iTJSDispatch2* dict = TJSCreateDictionaryObject();
    tTJSVariant vEmpty(TJS_N(""));
    tTJSVariant vZero(static_cast<tjs_int>(0));
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("ach"), nullptr, &vEmpty, dict);
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("name"), nullptr, &vEmpty, dict);
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("desc"), nullptr, &vEmpty, dict);
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("hidden"), nullptr, &vZero, dict);
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("achieved"), nullptr, &vZero, dict);
    dict->PropSet(TJS_MEMBERENSURE, TJS_N("unlockTime"), nullptr, &vZero, dict);
    tTJSVariant ret(dict, dict);
    dict->Release();
    return ret;
}

class Steam
{
public:
    static tjs_error factory(Steam** /*result*/,
                             tjs_int /*numparams*/,
                             tTJSVariant** /*param*/,
                             iTJSDispatch2* /*objthis*/)
    {
        TVPThrowExceptionMessage(TVPCannotCreateInstance);
        return TJS_E_FAIL;
    }

    static tjs_int requestInitialize() { return 1; }
    static tjs_int getInitialized() { return 1; }
    static tjs_int restartAppIfNecessary(tjs_int /*appId*/) { return 0; }
    static ttstr getLanguage() { return ttstr(ResolveSteamLanguage()); }
    static tjs_int getLoggedOn() { return 1; }
    static ttstr getSteamID() { return ttstr(TJS_N("76561197960287930")); }
    static tjs_int getAccountID() { return 1; }
    static ttstr getPersonaName() { return ttstr(TJS_N("Player")); }
    static tjs_int getAppID() { return ResolveSteamAppId(); }

    static tjs_int getAchievementsCount() { return 0; }
    static tjs_error getAchievementRaw(tTJSVariant* result,
                                       tjs_int /*numparams*/,
                                       tTJSVariant** /*param*/,
                                       iTJSDispatch2* /*objthis*/)
    {
        if (result)
            *result = MakeAchievementDict();
        return TJS_S_OK;
    }
    static tjs_error returnTrueRaw(tTJSVariant* result,
                                   tjs_int /*numparams*/,
                                   tTJSVariant** /*param*/,
                                   iTJSDispatch2* /*objthis*/)
    {
        if (result)
            *result = 1;
        return TJS_S_OK;
    }
    static tjs_error returnFalseRaw(tTJSVariant* result,
                                    tjs_int /*numparams*/,
                                    tTJSVariant** /*param*/,
                                    iTJSDispatch2* /*objthis*/)
    {
        if (result)
            *result = 0;
        return TJS_S_OK;
    }
    static tjs_error returnVoidRaw(tTJSVariant* result,
                                   tjs_int /*numparams*/,
                                   tTJSVariant** /*param*/,
                                   iTJSDispatch2* /*objthis*/)
    {
        if (result)
            result->Clear();
        return TJS_S_OK;
    }

    static bool getCloudEnabled() { return g_cloudEnabled; }
    static void setCloudEnabled(bool v) { g_cloudEnabled = v; }

    static tTJSVariant getCloudQuota()
    {
        iTJSDispatch2* dict = TJSCreateDictionaryObject();
        tTJSVariant quota(static_cast<tjs_int64>(104857600));
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("total"), nullptr, &quota, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("available"), nullptr, &quota, dict);
        tTJSVariant ret(dict, dict);
        dict->Release();
        return ret;
    }

    static tjs_int getCloudFileCount() { return static_cast<tjs_int>(ListCloudFiles().size()); }

    static tjs_error getCloudFileInfoRaw(tTJSVariant* result,
                                         tjs_int numparams,
                                         tTJSVariant** param,
                                         iTJSDispatch2* /*objthis*/)
    {
        if (!result)
            return TJS_S_OK;
        iTJSDispatch2* dict = TJSCreateDictionaryObject();
        std::string fname;
        tjs_int64 fsize = 0;
        tjs_int64 ftime = 0;
        if (numparams >= 1 && param[0] && param[0]->Type() != tvtVoid)
        {
            const auto files = ListCloudFiles();
            if (param[0]->Type() == tvtInteger)
            {
                const tjs_int64 idx = param[0]->AsInteger();
                if (idx >= 0 && static_cast<size_t>(idx) < files.size())
                {
                    fname = files[static_cast<size_t>(idx)].first;
                    fsize = static_cast<tjs_int64>(files[static_cast<size_t>(idx)].second);
                }
            }
            else
            {
                std::string rel;
                if (SanitizeRelativePath(ttstr(*param[0]).AsStdString(), rel) && !rel.empty())
                {
                    const std::string dir = NativeCloudDir();
                    if (!dir.empty())
                    {
                        std::string full = dir;
                        if (full.back() != '/')
                            full.push_back('/');
                        full += rel;
                        struct stat st
                        {
                        };
                        if (::lstat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
                            st.st_size >= 0)
                        {
                            fname = rel;
                            fsize = static_cast<tjs_int64>(st.st_size);
                            ftime = static_cast<tjs_int64>(st.st_mtime);
                        }
                    }
                }
            }
        }
        tTJSVariant vName(ttstr(fname.c_str()));
        tTJSVariant vSize(fsize);
        tTJSVariant vTime(ftime);
        tTJSVariant vDesc(TJS_N(""));
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("filename"), nullptr, &vName, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("size"), nullptr, &vSize, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("time"), nullptr, &vTime, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("desc"), nullptr, &vDesc, dict);
        *result = tTJSVariant(dict, dict);
        dict->Release();
        return TJS_S_OK;
    }

    static tjs_error deleteCloudFileRaw(tTJSVariant* result,
                                        tjs_int numparams,
                                        tTJSVariant** param,
                                        iTJSDispatch2* /*objthis*/)
    {
        bool ok = false;
        if (numparams >= 1 && param[0] && param[0]->Type() != tvtVoid)
        {
            std::string rel;
            if (SanitizeRelativePath(ttstr(*param[0]).AsStdString(), rel) && !rel.empty())
            {
                const std::string dir = NativeCloudDir();
                if (!dir.empty())
                {
                    std::string full = dir;
                    if (full.back() != '/')
                        full.push_back('/');
                    full += rel;
                    struct stat st
                    {
                    };
                    if (::lstat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode))
                        ok = TVPDeleteFile(full);
                }
            }
        }
        if (result)
            *result = ok ? 1 : 0;
        return TJS_S_OK;
    }

    static tjs_error copyCloudFileRaw(tTJSVariant* result,
                                      tjs_int numparams,
                                      tTJSVariant** param,
                                      iTJSDispatch2* /*objthis*/)
    {
        bool ok = false;
        if (g_cloudEnabled && numparams >= 2 && param[0] && param[1])
        {
            try
            {
                std::string srcRel;
                std::string dstRel;
                if (SanitizeRelativePath(ttstr(*param[0]).AsStdString(), srcRel) && !srcRel.empty() &&
                    SanitizeRelativePath(ttstr(*param[1]).AsStdString(), dstRel) && !dstRel.empty())
                {
                    const ttstr srcPath = SteamCloudRoot() + ttstr(srcRel);
                    const ttstr dstPath = SteamCloudRoot() + ttstr(dstRel);
                    const ttstr srcLocal = TVPGetLocallyAccessibleName(srcPath);
                    struct stat st
                    {
                    };
                    if (!srcLocal.IsEmpty() &&
                        ::lstat(srcLocal.AsStdString().c_str(), &st) == 0 &&
                        S_ISREG(st.st_mode))
                    {
                        const ttstr dstLocalDir =
                            TVPGetLocallyAccessibleName(TVPExtractStoragePath(dstPath));
                        if (!dstLocalDir.IsEmpty())
                            TVPCreateFolders(dstLocalDir);
                        std::unique_ptr<tTJSBinaryStream> src(TVPCreateStream(srcPath, TJS_BS_READ));
                        std::unique_ptr<tTJSBinaryStream> dst(TVPCreateStream(dstPath, TJS_BS_WRITE));
                        if (src && dst)
                        {
                            tjs_uint8 buf[16384];
                            tjs_uint n = 0;
                            while ((n = src->Read(buf, sizeof(buf))) > 0)
                                dst->WriteBuffer(buf, n);
                            ok = true;
                        }
                    }
                }
            }
            catch (...)
            {
                ok = false;
            }
        }
        if (result)
            *result = ok ? 1 : 0;
        return TJS_S_OK;
    }

    static tjs_int getDLCCount() { return 0; }
    static tjs_error getDLCDataRaw(tTJSVariant* result,
                                   tjs_int /*numparams*/,
                                   tTJSVariant** /*param*/,
                                   iTJSDispatch2* /*objthis*/)
    {
        if (!result)
            return TJS_S_OK;
        iTJSDispatch2* dict = TJSCreateDictionaryObject();
        tTJSVariant vZero(static_cast<tjs_int>(0));
        tTJSVariant vEmpty(TJS_N(""));
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("appId"), nullptr, &vZero, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("available"), nullptr, &vZero, dict);
        dict->PropSet(TJS_MEMBERENSURE, TJS_N("name"), nullptr, &vEmpty, dict);
        *result = tTJSVariant(dict, dict);
        dict->Release();
        return TJS_S_OK;
    }

    static tjs_error getInitializedRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 1;
        return TJS_S_OK;
    }
    static tjs_error getLanguageRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = ttstr(ResolveSteamLanguage());
        return TJS_S_OK;
    }
    static tjs_error getLoggedOnRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 1;
        return TJS_S_OK;
    }
    static tjs_error getSteamIDRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = TJS_N("76561197960287930");
        return TJS_S_OK;
    }
    static tjs_error getAccountIDRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 1;
        return TJS_S_OK;
    }
    static tjs_error getPersonaNameRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = TJS_N("Player");
        return TJS_S_OK;
    }
    static tjs_error getAppIDRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = ResolveSteamAppId();
        return TJS_S_OK;
    }
    static tjs_error getAchievementsCountRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 0;
        return TJS_S_OK;
    }
    static tjs_error getCloudEnabledRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = g_cloudEnabled ? 1 : 0;
        return TJS_S_OK;
    }
    static tjs_error setCloudEnabledRaw(tTJSVariant*, tjs_int numparams, tTJSVariant** param, iTJSDispatch2*)
    {
        if (numparams >= 1 && param && param[0])
            g_cloudEnabled = param[0]->operator bool();
        return TJS_S_OK;
    }
    static tjs_error getCloudQuotaRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = getCloudQuota();
        return TJS_S_OK;
    }
    static tjs_error getCloudFileCountRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = getCloudFileCount();
        return TJS_S_OK;
    }
    static tjs_error getDLCCountRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 0;
        return TJS_S_OK;
    }
    static tjs_error getIsBroadcastingRaw(tTJSVariant* result, tjs_int, tTJSVariant**, iTJSDispatch2*)
    {
        if (result) *result = 0;
        return TJS_S_OK;
    }
};

void PreRegist_KrkrSteam()
{
    if (g_mediaRegistered)
        return;
    iTVPStorageMedia* steam = new SteamCloudStorageMedia(TJS_N("steam"));
    iTVPStorageMedia* steamFile = new SteamCloudStorageMedia(TJS_N("steamfile"));
    bool steamReg = false;
    try
    {
        TVPRegisterStorageMedia(steam);
        steamReg = true;
        TVPRegisterStorageMedia(steamFile);
    }
    catch (...)
    {
        if (steamReg)
        {
            try
            {
                TVPUnregisterStorageMedia(steam);
            }
            catch (...)
            {
            }
        }
        steam->Release();
        steamFile->Release();
        throw;
    }
    g_steamMedia = steam;
    g_steamFileMedia = steamFile;
    g_mediaRegistered = true;
}

void PostUnregist_KrkrSteam()
{
    if (!g_mediaRegistered)
        return;
    if (g_steamMedia)
    {
        try
        {
            TVPUnregisterStorageMedia(g_steamMedia);
        }
        catch (...)
        {
        }
        g_steamMedia->Release();
        g_steamMedia = nullptr;
    }
    if (g_steamFileMedia)
    {
        try
        {
            TVPUnregisterStorageMedia(g_steamFileMedia);
        }
        catch (...)
        {
        }
        g_steamFileMedia->Release();
        g_steamFileMedia = nullptr;
    }
    g_mediaRegistered = false;
}
} // namespace

NCB_PRE_REGIST_CALLBACK(PreRegist_KrkrSteam);
NCB_POST_UNREGIST_CALLBACK(PostUnregist_KrkrSteam);

NCB_REGISTER_CLASS(Steam)
{
    Factory(&Steam::factory);
    NCB_METHOD_RAW_CALLBACK(requestInitialize, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(initialized, &Steam::getInitializedRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(RestartAppIfNecessary, &Steam::returnFalseRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getLanguage, &Steam::getLanguageRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(loggedOn, &Steam::getLoggedOnRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(steamID, &Steam::getSteamIDRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(accountID, &Steam::getAccountIDRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(personaName, &Steam::getPersonaNameRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(appID, &Steam::getAppIDRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(achievementsCount, &Steam::getAchievementsCountRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getAchievement, &Steam::getAchievementRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(setAchievement, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(clearAchievement, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(clearAchievment, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK(cloudEnabled, &Steam::getCloudEnabledRaw, &Steam::setCloudEnabledRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getCloudQuota, &Steam::getCloudQuotaRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(cloudFileCount, &Steam::getCloudFileCountRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(coundFileCount, &Steam::getCloudFileCountRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getCloudFileInfo, &Steam::getCloudFileInfoRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(deleteCloudFile, &Steam::deleteCloudFileRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(copyCloudFile, &Steam::copyCloudFileRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(triggerScreenshot, &Steam::returnVoidRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(hookScreenshots, &Steam::returnVoidRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(writeScreenshot, &Steam::returnFalseRaw, TJS_STATICMEMBER);
    NCB_PROPERTY_RAW_CALLBACK_RO(isBroadcasting, &Steam::getIsBroadcastingRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(hookBroadcasting, &Steam::returnVoidRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(isIsSubscribedApp, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(isSubscribedApp, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(isDlcInstalled, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(ssDlcInstalled, &Steam::returnTrueRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getDLCCount, &Steam::getDLCCountRaw, TJS_STATICMEMBER);
    NCB_METHOD_RAW_CALLBACK(getDLCData, &Steam::getDLCDataRaw, TJS_STATICMEMBER);
}
