#pragma once

#include "tjsCommHead.h"
#include <cstdint>
#include <string>
#include <vector>

bool Hxv4ProbeProjectExe(const ttstr& localExePath, const ttstr& localProjectDir);
bool Hxv4ProbeProjectExeBytes(const ttstr& localExePath,
                              const ttstr& localProjectDir,
                              const std::vector<uint8_t>& exeBytes);
bool Hxv4IsActive();
bool Hxv4IsCompoundAutoPath(const ttstr& path);
ttstr Hxv4StartupScriptOverride();
bool Hxv4HandleLinkZ(const ttstr& pluginStorageName);
bool Hxv4HasAutoPathCallback();
bool Hxv4InvokeAutoPathCallback(const ttstr& archivePath, const ttstr& domainPath, bool mounting);
bool Hxv4IsArchiveEncrypted(const ttstr& archivePath);
bool Hxv4ResolveProjectCaseInsensitive(const ttstr& normalizedOrLocalPath,
                                       ttstr& outNormalizedPath,
                                       std::string* outLocalPath = nullptr);
void Hxv4Shutdown();
