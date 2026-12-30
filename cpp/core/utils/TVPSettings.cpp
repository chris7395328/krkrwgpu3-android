#include "tjsCommHead.h"
#include "TVPSettings.h"

#include "WindowIntf.h"

#include "TVPSystem.h"
#include "TVPStorage.h"
#include "TVPScript.h"
#include "TVPDebug.h"
#include "TVPMsg.h"
#include "Platform.h"
#include "PlatformView.h"
#include "PlatformFile.h"
#include "Hxv4.h"
#include "Hxv4Runtime.h"

#include <sys/stat.h>
#include <algorithm>
#include <cctype>

TVPGlobalSettings TVPSettings;
static std::vector<ttstr> TVPProgramArguments;
static ttstr TVPDiscoveredProjectExe;
static int TVPDiscoveredExeBits =
#ifdef TJS_64BIT_OS
    64;
#else
    32;
#endif

ttstr TVPGetDiscoveredProjectExe()
{
    return TVPDiscoveredProjectExe;
}

int TVPGetDiscoveredExeBits()
{
    return TVPDiscoveredExeBits;
}

namespace
{
std::string SettingsToLowerAscii(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool SettingsEndsWithLower(const std::string& s, const std::string& suf)
{
    return s.size() >= suf.size() &&
           SettingsToLowerAscii(s.substr(s.size() - suf.size())) == SettingsToLowerAscii(suf);
}

std::string SettingsStem(const std::string& filename)
{
    size_t dot = filename.rfind('.');
    return dot == std::string::npos ? filename : filename.substr(0, dot);
}

bool SettingsIsAuxExe(const std::string& nameLower)
{
    static const char* const kSkip[] = {"unins", "setup", "config", "crash", "unitycrash",
                                        "vc_redist", "directx"};
    for (const char* tok : kSkip)
    {
        if (nameLower.find(tok) != std::string::npos)
            return true;
    }
    return false;
}

bool SettingsIsValidOptionKey(const std::string& k)
{
    if (k.empty())
        return false;
    for (char ch : k)
    {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-'))
            return false;
    }
    return true;
}

void SettingsApplyOptionPairs(const std::vector<krkr::hxv4::PeOptionPair>& pairs)
{
    for (const auto& opt : pairs)
    {
        const std::string k = SettingsToLowerAscii(opt.name);
        if (!SettingsIsValidOptionKey(k) || k == "datapath" || k == "savedir" ||
            k == "save-dir" || k == "render" || k == "arcdelim" || k == "startup")
            continue;
        const ttstr flag = ttstr(TJS_N("-")) + ttstr(k.c_str());
        if (!TVPGetCommandLine(flag.c_str(), nullptr))
            TVPSetCommandLine(flag.c_str(), ttstr(opt.value.c_str()));
    }
}

void TVPDiscoverProjectExeAndOptions(const ttstr& explicitExeLocal)
{
    std::string dir = TVPNativeProjectDir.AsStdString();
    if (dir.empty() || !TVPCheckExistentLocalFolder(TVPNativeProjectDir))
        return;
    if (dir.back() != '/' && dir.back() != '\\')
        dir.push_back('/');

    std::vector<std::string> exeFiles;
    std::vector<std::string> cfFiles;
    TVPListDir(dir,
               [&](const std::string& name, int mode)
               {
                   if (mode & S_IFDIR)
                       return;
                   if (SettingsEndsWithLower(name, ".exe"))
                       exeFiles.push_back(name);
                   else if (SettingsEndsWithLower(name, ".cf"))
                       cfFiles.push_back(name);
               });

    const std::string explicitName =
        explicitExeLocal.IsEmpty() ? std::string()
                                   : TVPExtractStorageName(explicitExeLocal).AsStdString();

    std::sort(exeFiles.begin(), exeFiles.end(),
              [&](const std::string& a, const std::string& b)
              {
                  auto rank = [&](const std::string& name)
                  {
                      const std::string lower = SettingsToLowerAscii(name);
                      const bool notExplicit =
                          explicitName.empty() || SettingsToLowerAscii(explicitName) != lower;
                      const bool aux = SettingsIsAuxExe(lower);
                      const std::string stemLower = SettingsToLowerAscii(SettingsStem(name));
                      bool hasCf = false;
                      for (const auto& cf : cfFiles)
                      {
                          if (SettingsToLowerAscii(SettingsStem(cf)) == stemLower)
                          {
                              hasCf = true;
                              break;
                          }
                      }
                      return std::make_tuple(notExplicit, aux, !hasCf, lower);
                  };
                  return rank(a) < rank(b);
              });

    std::string chosenStemLower;
    std::vector<krkr::hxv4::PeOptionPair> chosenPeOptions;
    if (!exeFiles.empty())
    {
        for (const auto& name : exeFiles)
        {
            const std::string full = dir + name;
            krkr::hxv4::Bytes bytes;
            if (!krkr::hxv4::ReadLocalFileBytes(full, bytes))
                continue;
            const auto pe = krkr::hxv4::InspectPeBytes(bytes.data(), bytes.size());
            if (!pe.valid)
                continue;
            if (TVPDiscoveredProjectExe.IsEmpty())
            {
                TVPDiscoveredProjectExe = TVPNormalizeStorageName(ttstr(full.c_str()));
                TVPDiscoveredExeBits = pe.exeBits;
                chosenStemLower = SettingsToLowerAscii(SettingsStem(name));
                chosenPeOptions =
                    krkr::hxv4::ExtractPeEmbeddedOptions(bytes.data(), bytes.size());
            }
            if (Hxv4ProbeProjectExeBytes(ttstr(full.c_str()), TVPNativeProjectDir, bytes))
            {
                TVPDiscoveredProjectExe = TVPNormalizeStorageName(ttstr(full.c_str()));
                TVPDiscoveredExeBits = pe.exeBits;
                chosenStemLower = SettingsToLowerAscii(SettingsStem(name));
                chosenPeOptions =
                    krkr::hxv4::ExtractPeEmbeddedOptions(bytes.data(), bytes.size());
                break;
            }
        }
    }
    if (!chosenPeOptions.empty())
        SettingsApplyOptionPairs(chosenPeOptions);

    // Read matching <stem>.cf (or sole *.cf in game dir) without overriding explicit CLI flags.
    std::string cfPath;
    if (!chosenStemLower.empty())
    {
        for (const auto& cf : cfFiles)
        {
            if (SettingsToLowerAscii(SettingsStem(cf)) == chosenStemLower)
            {
                cfPath = dir + cf;
                break;
            }
        }
    }
    if (cfPath.empty() && cfFiles.size() == 1)
        cfPath = dir + cfFiles.front();
    if (!cfPath.empty())
    {
        krkr::hxv4::Bytes cfBytes;
        if (krkr::hxv4::ReadLocalFileBytes(cfPath, cfBytes, 256u * 1024u))
            SettingsApplyOptionPairs(
                krkr::hxv4::ParseConfigOptionBytes(cfBytes.data(), cfBytes.size()));
    }
}
} // namespace

static void TVPDumpOptions()
{
    std::vector<ttstr>::const_iterator i;
    ttstr options("(info) Specified option :");
    if (TVPProgramArguments.size())
    {
        for (i = TVPProgramArguments.begin(); i != TVPProgramArguments.end(); i++)
        {
            options += TJS_N(" ");
            options += *i;
        }
    }
    else
    {
        options += (const tjs_char*)TVPNone;
    }
    TVPAddImportantLog(options);
}
static ttstr TVPParseCommandLineOne(const ttstr& i)
{
    // value is specified
    const tjs_char *p, *o;
    p = o = i.c_str();
    p = TJS_strchr(p, '=');

    if (p == NULL)
    {
        return i + TJS_N("=yes");
    }

    p++;

    ttstr optname(o, (int)(p - o));
    // as a string
    return optname + p;
}
static bool TVPIsOptionName(const ttstr& arg)
{
    return arg.GetLen() > 0 && arg[0] == TJS_N('-');
}
static ttstr TVPNormalizeOptionName(const ttstr& name)
{
    if (name.GetLen() > 2 && name[0] == TJS_N('-') && name[1] == TJS_N('-'))
        return ttstr(TJS_N("-")) + ttstr(name.c_str() + 2);
    return name;
}
static void TVPInitProgramArguments(int tvp_argc, char* tvp_argv[])
{
    // find options from self executable image
    bool argument_stopped = false;
    int file_argument_count = 0;
    ttstr pending_option;
    for (tjs_int i = 1; i < tvp_argc; i++)
    {
        if (argument_stopped)
        {
            ttstr arg_name_and_value =
                TJS_N("-arg") + ttstr(file_argument_count) + TJS_N("=") + ttstr(tvp_argv[i]);
            file_argument_count++;
            TVPProgramArguments.push_back(arg_name_and_value);
        }
        else
        {
            ttstr value(tvp_argv[i]);
            if (!pending_option.IsEmpty())
            {
                if (!TVPIsOptionName(value))
                {
                    TVPProgramArguments.push_back(pending_option + TJS_N("=") + value);
                    pending_option.Clear();
                    continue;
                }
                TVPProgramArguments.push_back(pending_option + TJS_N("=yes"));
                pending_option.Clear();
            }

            if (TVPIsOptionName(value))
            {
                if (tvp_argv[i][1] == TJS_N('-') && tvp_argv[i][2] == 0)
                {
                    // argument stopper
                    argument_stopped = true;
                }
                else
                {
                    value = TVPNormalizeOptionName(value);
                    if (!TJS_strchr(value.c_str(), TJS_N('=')))
                    {
                        pending_option = value;
                        continue;
                    }
                    TVPProgramArguments.push_back(TVPParseCommandLineOne(value));
                }
            }
        }
    }
    if (!pending_option.IsEmpty())
        TVPProgramArguments.push_back(pending_option + TJS_N("=yes"));
}

bool TVPParseArguments(int argc, char* argv[])
{
    TVPProgramArguments.clear();
    TVPDiscoveredProjectExe.Clear();
#ifdef TJS_64BIT_OS
    TVPDiscoveredExeBits = 64;
#else
    TVPDiscoveredExeBits = 32;
#endif
    Hxv4Shutdown();

    // exeName
    TVPNativeExeName = argv[0];
    TVPNativeExeDir = TVPExtractStoragePath(TVPNativeExeName);
    TVPAddImportantLog(TVPFormatMessage("(info) Exe path : %1", TVPNativeExeName));
    TVPInitProgramArguments(argc, argv);
    // datas
    ttstr explicitExeLocal;
    TVPNativeProjectData = argv[1];
    if (TVPCheckExistentLocalFolder(TVPNativeProjectData))
    {
        TVPNativeProjectDir = TVPNativeProjectData;
    }
    else if (TVPCheckExistentLocalFile(TVPNativeProjectData))
    {
        TVPNativeProjectDir = TVPExtractStoragePath(TVPNativeProjectData);
        // 直接传入非归档文件（如 startup.tjs）时：若它不是合法归档，
        // 则将其视为启动脚本、其所在目录作为项目目录，让引擎自行按文件名定位，
        // 避免依赖外部传入精确的 xp3 路径。但 .exe 并非 TJS 启动脚本，仅记录为显式宿主 exe。
        if (TVPCheckArchive(TVPNativeProjectData) == 0)
        {
            if (SettingsEndsWithLower(TVPNativeProjectData.AsStdString(), ".exe"))
            {
                explicitExeLocal = TVPNativeProjectData;
                TVPStartupScriptName = TJS_N("startup.tjs");
            }
            else
            {
                TVPStartupScriptName = TVPExtractStorageName(TVPNativeProjectData);
            }
        }
    }
    else
    {
        TVPAddImportantLog(TVPFormatMessage("%1 not found.", TVPNativeProjectData));
        return false;
    }
    // TVPNormalizeStorageName->file://
    TVPProjectData = TVPNormalizeStorageName(TVPNativeProjectData);
    TVPProjectDir = TVPNormalizeStorageName(TVPNativeProjectDir);
    TVPAddImportantLog(TVPFormatMessage("(info) Game path : %1", TVPProjectData));

    // savedata path
    tTJSVariant save_dir_opt;
    if (TVPGetCommandLine(TJS_N("-savedir"), &save_dir_opt) ||
        TVPGetCommandLine(TJS_N("-save-dir"), &save_dir_opt))
    {
        ttstr native_save_dir(save_dir_opt);
        if (!native_save_dir.IsEmpty() && native_save_dir != TJS_N("yes"))
        {
            if (native_save_dir[native_save_dir.GetLen() - 1] != TJS_N('/'))
                native_save_dir += TJS_N("/");
            TVPDataPath = TVPNormalizeStorageName(native_save_dir);
        }
        else
        {
            TVPDataPath = TVPProjectDir + TJS_N("savedata/");
        }
    }
    else
    {
        TVPDataPath = TVPProjectDir + TJS_N("savedata/");
    }
    TVPNativeDataPath = TVPGetLocallyAccessibleName(TVPDataPath);
    TVPAddImportantLog(TVPFormatMessage("(info) Savedata path : %1", TVPDataPath));

    // Discover sibling game .exe, embedded PE/cf options, and activate Hxv4 bres:// if present.
    TVPDiscoverProjectExeAndOptions(explicitExeLocal);

    // set log output directory
    TVPSetLogLocation(TVPNativeDataPath);

    // args
    TVPDumpOptions();

    // check CPU type
    TVPDetectCPU();

    // 渲染器由 TVPSelectRenderer() 在启动参数解析后确定；原生宿主只开放 wgpu/software。
    TVPSettings.renderer = "software";

    // 其他设置
    TVPSettings.ogl_accurate_render = false;
    TVPSettings.default_font = "";
    TVPSettings.force_default_font = false;
    TVPSettings.software_draw_thread = 0;

    return true;
}

void TVPSelectRenderer()
{
    tTJSVariant opt;
    bool has_render = false;
#ifdef KR_ENABLE_VULKAN
    // Experimental SDL_GPU build keeps its comparison contract.
    std::vector<std::string> backends = TVPListAllRenderBackend();
    TVPSettings.renderer = "software"; // 软渲染保底
    has_render = TVPGetCommandLine(TJS_N("-render"), &opt);
    if (has_render)
    {
        ttstr str(opt);
        if (str == TJS_N("opengl") || str == TJS_N("gl") || str == TJS_N("gpu"))
        {
            if (std::find(backends.begin(), backends.end(), "opengl") != backends.end())
                TVPSettings.renderer = "opengl";
            else if (std::find(backends.begin(), backends.end(), "opengles2") != backends.end())
                TVPSettings.renderer = "opengl";
        }
        else if (str == TJS_N("vulkan"))
            TVPSettings.renderer = "vulkan";
        else if (str == TJS_N("software") || str == TJS_N("sw"))
            TVPSettings.renderer = "software";
        else
            TVPAddImportantLog(ttstr(TJS_N("Unknown renderer '")) + str +
                               TJS_N("', using default '") + ttstr(TVPSettings.renderer) +
                               TJS_N("'"));
    }
    else // 看看能不能opengl渲染
    {
        if (std::find(backends.begin(), backends.end(), "opengl") != backends.end())
            TVPSettings.renderer = "opengl";
        else if (std::find(backends.begin(), backends.end(), "opengles2") != backends.end())
            TVPSettings.renderer = "opengl";
    }
#else
    // Host-facing contract: only wgpu (when compiled in) and software are offered.
#if defined(KR_ENABLE_WGPU)
    static const char* const default_renderer = "wgpu";
#else
    static const char* const default_renderer = "software";
#endif
    TVPSettings.renderer = default_renderer;
    has_render = TVPGetCommandLine(TJS_N("-render"), &opt);
    if (has_render)
    {
        ttstr str(opt);
        if (str == TJS_N("software") || str == TJS_N("sw"))
            TVPSettings.renderer = "software";
#if defined(KR_ENABLE_WGPU)
        else if (str == TJS_N("wgpu"))
            TVPSettings.renderer = "wgpu";
#endif
        else
            TVPAddImportantLog(ttstr(TJS_N("Unsupported renderer '")) + str +
                               TJS_N("', using default '") + ttstr(default_renderer) +
                               TJS_N("'"));
    }
#endif
    ttstr requested_text(TJS_N("(none)"));
    if (has_render)
        requested_text = ttstr(opt);
    TVPAddImportantLog(ttstr(TJS_N("Render selection: requested=")) + requested_text +
                       TJS_N(" effective=") + TVPSettings.renderer);
    TVPAddImportantLog(ttstr("Selected Render: ") + TVPSettings.renderer);
}
bool TVPGetCommandLine(const tjs_char* name, tTJSVariant* value)
{
    tjs_int namelen = (tjs_int)TJS_strlen(name);
    std::vector<ttstr>::const_iterator i;
    for (i = TVPProgramArguments.begin(); i != TVPProgramArguments.end(); i++)
    {
        if (!TJS_strncmp(i->c_str(), name, namelen))
        {
            if (i->c_str()[namelen] == TJS_N('='))
            {
                // value is specified
                const tjs_char* p = i->c_str() + namelen + 1;
                if (value)
                    *value = p;
                return true;
            }
            else if (i->c_str()[namelen] == 0)
            {
                // value is not specified
                if (value)
                    *value = TJS_N("yes");
                return true;
            }
        }
    }
    return false;
}
void TVPSetCommandLine(const tjs_char* name, const ttstr& value)
{
    tjs_int namelen = (tjs_int)TJS_strlen(name);
    std::vector<ttstr>::iterator i;
    for (i = TVPProgramArguments.begin(); i != TVPProgramArguments.end(); i++)
    {
        if (!TJS_strncmp(i->c_str(), name, namelen))
        {
            if (i->c_str()[namelen] == TJS_N('=') || i->c_str()[namelen] == 0)
            {
                // value found
                *i = ttstr(i->c_str(), namelen) + TJS_N("=") + value;
                return;
            }
        }
    }

    // value not found; insert argument into front
    TVPProgramArguments.insert(TVPProgramArguments.begin(), ttstr(name) + TJS_N("=") + value);
}
