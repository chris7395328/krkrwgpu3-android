#include "Hxv4.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <zlib.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace krkr::hxv4
{
namespace
{
constexpr size_t kResourceSaltLen = 0x2000;
constexpr uint32_t kSteamStub31HeaderSize = 0xF0;
constexpr uint32_t kSteamStub31Signature = 0xC0DEC0DFu;
constexpr uint16_t kPeMachineI386 = 0x014Cu;
constexpr uint16_t kPeMachineAmd64 = 0x8664u;
constexpr uint16_t kPeMachineArm64 = 0xAA64u;
constexpr uint16_t kPe32Magic = 0x010Bu;
constexpr uint16_t kPe64Magic = 0x020Bu;
constexpr uint32_t kImageScnMemExecute = 0x20000000u;
constexpr uint32_t kRtRcData = 10u;
constexpr uint32_t kKnownArchiveSeedRva = 0x81758u;
constexpr std::array<uint8_t, 8> kDefaultArchiveSeed = {0xCE, 0xEA, 0xAF, 0x2C,
                                                        0xEF, 0xBE, 0xAD, 0xDE};

constexpr uint8_t kXoptMarker[24] = {
    0x2D, 0x00, 0x2D, 0x00, 0x78, 0x00, 0x6F, 0x00, 0x70, 0x00, 0x74, 0x00,
    0x2D, 0x00, 0x2D, 0x00, 0x6E, 0x00, 0x6F, 0x00, 0x00, 0x00, 0x00, 0x00,
};

constexpr uint8_t kSteamStubV3Entry[] = {
    0xE8, 0x00, 0x00, 0x00, 0x00, 0x50, 0x53, 0x51, 0x52, 0x56, 0x57, 0x55, 0x8B, 0x44, 0x24,
    0x1C, 0x2D, 0x05, 0x00, 0x00, 0x00, 0x8B, 0xCC, 0x83, 0xE4, 0xF0, 0x51, 0x51, 0x51, 0x50,
};

inline void SetError(std::string* error, const std::string& msg)
{
    if (error)
        *error = msg;
}

inline uint16_t ReadLe16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t ReadLe32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t ReadLe64(const uint8_t* p)
{
    return static_cast<uint64_t>(ReadLe32(p)) | (static_cast<uint64_t>(ReadLe32(p + 4)) << 32);
}

inline uint16_t ReadBe16(const uint8_t* p)
{
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

inline uint32_t ReadBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

inline uint64_t ReadBe64(const uint8_t* p)
{
    return (static_cast<uint64_t>(ReadBe32(p)) << 32) | static_cast<uint64_t>(ReadBe32(p + 4));
}

inline void WriteLe32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void WriteLe64(uint8_t* p, uint64_t v)
{
    WriteLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    WriteLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

inline void WriteBe64(uint8_t* p, uint64_t v)
{
    for (int i = 7; i >= 0; --i)
    {
        p[i] = static_cast<uint8_t>(v & 0xFFu);
        v >>= 8;
    }
}

inline uint32_t RotL32(uint32_t v, unsigned n)
{
    return (v << n) | (v >> (32 - n));
}

inline uint32_t RotR32(uint32_t v, unsigned n)
{
    return (v >> n) | (v << (32 - n));
}

inline uint64_t RotL64(uint64_t v, unsigned n)
{
    return (v << n) | (v >> (64 - n));
}

inline uint64_t RotR64(uint64_t v, unsigned n)
{
    return (v >> n) | (v << (64 - n));
}

inline bool CheckedAdd(size_t a, size_t b, size_t& out)
{
    if (a > std::numeric_limits<size_t>::max() - b)
        return false;
    out = a + b;
    return true;
}

inline bool ContainsBytes(const uint8_t* hay, size_t hayLen, const uint8_t* needle, size_t nLen)
{
    if (nLen == 0 || nLen > hayLen)
        return false;
    return std::search(hay, hay + hayLen, needle, needle + nLen) != hay + hayLen;
}

inline bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

inline std::string ToLowerAscii(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string TrimAscii(const std::string& s)
{
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' ||
                                s[start] == '\n'))
        ++start;
    size_t end = s.size();
    while (end > start &&
           (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        --end;
    return s.substr(start, end - start);
}

inline bool StartsWith(const std::string& s, const std::string& prefix)
{
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

inline bool EndsWith(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline bool IsValidPermutation(const uint8_t* data, size_t n)
{
    if (n > 16)
        return false;
    bool seen[16] = {};
    for (size_t i = 0; i < n; ++i)
    {
        if (data[i] >= n || seen[data[i]])
            return false;
        seen[data[i]] = true;
    }
    return true;
}

inline bool IsValidParams(const uint8_t* data, size_t len)
{
    return len >= 0x16 && IsValidPermutation(data + 14, 3) && IsValidPermutation(data + 8, 6) &&
           IsValidPermutation(data, 8);
}

// ============================================================================
// PE layout & resource parser
// ============================================================================
struct PeSection
{
    std::string name;
    uint32_t virtualSize = 0;
    uint32_t virtualAddress = 0;
    uint32_t rawSize = 0;
    uint32_t rawOffset = 0;
    uint32_t characteristics = 0;

    bool ContainsRva(uint32_t rva) const
    {
        uint64_t span = std::max(virtualSize, rawSize);
        return rva >= virtualAddress && static_cast<uint64_t>(rva) < virtualAddress + span;
    }

    bool IsExecutable() const { return (characteristics & kImageScnMemExecute) != 0; }
};

struct PeLayout
{
    bool valid = false;
    size_t peOffset = 0;
    size_t optionalOffset = 0;
    size_t optionalSize = 0;
    uint16_t machine = 0;
    uint16_t magic = 0;
    uint64_t imageBase = 0;
    uint32_t entryRva = 0;
    uint32_t resourceDirRva = 0;
    uint32_t resourceDirSize = 0;
    std::vector<PeSection> sections;
};

bool ParsePeLayout(const uint8_t* data, size_t size, PeLayout& out)
{
    out = {};
    if (!data || size < 0x80 || data[0] != 'M' || data[1] != 'Z')
        return false;
    uint32_t peOff = ReadLe32(data + 0x3C);
    size_t peEnd = 0;
    if (peOff > 0x200000 || !CheckedAdd(peOff, 24, peEnd) || peEnd > size)
        return false;
    if (std::memcmp(data + peOff, "PE\0\0", 4) != 0)
        return false;

    size_t coff = peOff + 4;
    uint16_t machine = ReadLe16(data + coff);
    uint16_t numSections = ReadLe16(data + coff + 2);
    uint16_t optSize = ReadLe16(data + coff + 16);
    if (numSections == 0 || numSections > 96)
        return false;

    size_t optOff = coff + 20;
    size_t secTable = 0;
    size_t secTableEnd = 0;
    if (!CheckedAdd(optOff, optSize, secTable) ||
        !CheckedAdd(secTable, static_cast<size_t>(numSections) * 40, secTableEnd) ||
        secTableEnd > size || optSize < 0x60)
        return false;

    uint16_t magic = ReadLe16(data + optOff);
    uint64_t imageBase = 0;
    uint32_t numDataDirs = 0;
    size_t dataDirsOff = 0;
    if (magic == kPe32Magic)
    {
        imageBase = ReadLe32(data + optOff + 28);
        if (optSize >= 96)
        {
            numDataDirs = ReadLe32(data + optOff + 92);
            dataDirsOff = optOff + 96;
        }
    }
    else if (magic == kPe64Magic)
    {
        if (optSize < 0x70)
            return false;
        imageBase = ReadLe64(data + optOff + 24);
        if (optSize >= 112)
        {
            numDataDirs = ReadLe32(data + optOff + 108);
            dataDirsOff = optOff + 112;
        }
    }
    else
    {
        return false;
    }

    out.valid = true;
    out.peOffset = peOff;
    out.optionalOffset = optOff;
    out.optionalSize = optSize;
    out.machine = machine;
    out.magic = magic;
    out.imageBase = imageBase;
    out.entryRva = ReadLe32(data + optOff + 16);

    if (numDataDirs > 2 && dataDirsOff + 24 <= optOff + optSize)
    {
        out.resourceDirRva = ReadLe32(data + dataDirsOff + 2 * 8);
        out.resourceDirSize = ReadLe32(data + dataDirsOff + 2 * 8 + 4);
    }

    out.sections.reserve(numSections);
    for (uint16_t i = 0; i < numSections; ++i)
    {
        size_t at = secTable + static_cast<size_t>(i) * 40;
        char rawName[9] = {};
        std::memcpy(rawName, data + at, 8);
        PeSection sec;
        sec.name = std::string(rawName);
        sec.virtualSize = ReadLe32(data + at + 8);
        sec.virtualAddress = ReadLe32(data + at + 12);
        sec.rawSize = ReadLe32(data + at + 16);
        sec.rawOffset = ReadLe32(data + at + 20);
        sec.characteristics = ReadLe32(data + at + 36);
        out.sections.push_back(std::move(sec));
    }
    return true;
}

bool RvaToFileOffset(const PeLayout& pe, uint32_t rva, size_t fileLen, size_t& outOff)
{
    for (const auto& sec : pe.sections)
    {
        if (!sec.ContainsRva(rva))
            continue;
        uint32_t delta = rva - sec.virtualAddress;
        if (delta >= sec.rawSize)
            return false;
        size_t off = 0;
        if (!CheckedAdd(sec.rawOffset, delta, off) || off >= fileLen)
            return false;
        outOff = off;
        return true;
    }
    return false;
}

bool RvaSlice(const PeLayout& pe,
              const uint8_t* data,
              size_t fileLen,
              uint32_t rva,
              size_t len,
              size_t& outOff)
{
    for (const auto& sec : pe.sections)
    {
        if (!sec.ContainsRva(rva))
            continue;
        uint32_t delta = rva - sec.virtualAddress;
        if (static_cast<uint64_t>(delta) + len > sec.rawSize)
            return false;
        size_t off = 0;
        size_t end = 0;
        if (!CheckedAdd(sec.rawOffset, delta, off) || !CheckedAdd(off, len, end) || end > fileLen)
            return false;
        (void)data;
        outOff = off;
        return true;
    }
    return false;
}

struct ResKey
{
    bool isName = false;
    uint32_t id = 0;
    std::string name;
};

bool MatchResDirEntry(const uint8_t* resBase,
                      size_t resAvail,
                      uint32_t entryNameField,
                      const ResKey& key)
{
    bool entryIsName = (entryNameField & 0x80000000u) != 0;
    if (entryIsName != key.isName)
        return false;
    if (!entryIsName)
        return (entryNameField & 0xFFFFu) == key.id;

    size_t strOff = static_cast<size_t>(entryNameField & 0x7FFFFFFFu);
    size_t strHdrEnd = 0;
    if (!CheckedAdd(strOff, size_t{2}, strHdrEnd) || strHdrEnd > resAvail)
        return false;
    uint16_t chars = ReadLe16(resBase + strOff);
    size_t byteLen = static_cast<size_t>(chars) * 2;
    size_t strEnd = 0;
    if (!CheckedAdd(strHdrEnd, byteLen, strEnd) || strEnd > resAvail)
        return false;
    std::string entryName;
    if (!DecodeUtf16LeStrict(resBase + strHdrEnd, byteLen, entryName))
        return false;
    return EqualsIgnoreCaseAscii(entryName, key.name);
}

bool FindPeResource(const PeLayout& pe,
                    const uint8_t* image,
                    size_t imageSize,
                    const ResKey& typeKey,
                    const ResKey& nameKey,
                    const uint8_t*& outPtr,
                    size_t& outSize)
{
    outPtr = nullptr;
    outSize = 0;
    if (pe.resourceDirRva == 0 || pe.resourceDirSize == 0)
        return false;
    size_t resOff = 0;
    if (!RvaToFileOffset(pe, pe.resourceDirRva, imageSize, resOff))
        return false;
    const uint8_t* resBase = image + resOff;
    size_t resAvail = imageSize - resOff;

    auto lookupDir = [&](uint32_t dirOff, const ResKey& key, uint32_t& outOffsetField) -> bool
    {
        size_t hdrEnd = 0;
        if (!CheckedAdd(dirOff, 16, hdrEnd) || hdrEnd > resAvail)
            return false;
        uint16_t numNamed = ReadLe16(resBase + dirOff + 12);
        uint16_t numId = ReadLe16(resBase + dirOff + 14);
        size_t total = static_cast<size_t>(numNamed) + numId;
        if (total > 65536)
            return false;
        size_t entriesEnd = 0;
        if (!CheckedAdd(hdrEnd, total * 8, entriesEnd) || entriesEnd > resAvail)
            return false;
        for (size_t i = 0; i < total; ++i)
        {
            size_t at = hdrEnd + i * 8;
            uint32_t nameField = ReadLe32(resBase + at);
            uint32_t offsetField = ReadLe32(resBase + at + 4);
            if (MatchResDirEntry(resBase, resAvail, nameField, key))
            {
                outOffsetField = offsetField;
                return true;
            }
        }
        return false;
    };

    uint32_t typeOff = 0;
    if (!lookupDir(0, typeKey, typeOff) || (typeOff & 0x80000000u) == 0)
        return false;
    uint32_t nameOff = 0;
    if (!lookupDir(typeOff & 0x7FFFFFFFu, nameKey, nameOff) || (nameOff & 0x80000000u) == 0)
        return false;

    // Language level: take first data entry.
    uint32_t langDir = nameOff & 0x7FFFFFFFu;
    size_t langHdrEnd = 0;
    if (!CheckedAdd(langDir, 16, langHdrEnd) || langHdrEnd > resAvail)
        return false;
    uint16_t langNamed = ReadLe16(resBase + langDir + 12);
    uint16_t langId = ReadLe16(resBase + langDir + 14);
    size_t langTotal = static_cast<size_t>(langNamed) + langId;
    if (langTotal == 0)
        return false;
    size_t langEntryEnd = 0;
    if (!CheckedAdd(langHdrEnd, 8, langEntryEnd) || langEntryEnd > resAvail)
        return false;
    uint32_t dataEntryOff = ReadLe32(resBase + langHdrEnd + 4);
    if ((dataEntryOff & 0x80000000u) != 0)
        return false;
    size_t deEnd = 0;
    if (!CheckedAdd(dataEntryOff, 16, deEnd) || deEnd > resAvail)
        return false;
    uint32_t dataRva = ReadLe32(resBase + dataEntryOff);
    uint32_t dataSize = ReadLe32(resBase + dataEntryOff + 4);
    size_t dataFileOff = 0;
    if (!RvaSlice(pe, image, imageSize, dataRva, dataSize, dataFileOff))
        return false;
    outPtr = image + dataFileOff;
    outSize = dataSize;
    return true;
}

// ============================================================================
// AES-256-CBC decrypt (FIPS 197, compact table-based)
// ============================================================================
static const uint8_t kAesSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t kAesInvSbox[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

inline uint8_t GfMul(uint8_t a, uint8_t b)
{
    uint8_t p = 0;
    for (int i = 0; i < 8; ++i)
    {
        if (b & 1)
            p ^= a;
        uint8_t hi = a & 0x80;
        a <<= 1;
        if (hi)
            a ^= 0x1B;
        b >>= 1;
    }
    return p;
}

void Aes256KeyExpand(const uint8_t key[32], uint8_t roundKeys[240])
{
    std::memcpy(roundKeys, key, 32);
    uint8_t rcon = 1;
    size_t i = 32;
    uint8_t temp[4];
    while (i < 240)
    {
        std::memcpy(temp, roundKeys + i - 4, 4);
        if (i % 32 == 0)
        {
            uint8_t t = temp[0];
            temp[0] = kAesSbox[temp[1]] ^ rcon;
            temp[1] = kAesSbox[temp[2]];
            temp[2] = kAesSbox[temp[3]];
            temp[3] = kAesSbox[t];
            rcon = static_cast<uint8_t>((rcon << 1) ^ ((rcon & 0x80) ? 0x1B : 0));
        }
        else if (i % 32 == 16)
        {
            for (int k = 0; k < 4; ++k)
                temp[k] = kAesSbox[temp[k]];
        }
        for (int k = 0; k < 4; ++k)
        {
            roundKeys[i] = roundKeys[i - 32] ^ temp[k];
            ++i;
        }
    }
}

void Aes256DecryptBlock(const uint8_t roundKeys[240], uint8_t s[16])
{
    auto addRoundKey = [&](int round)
    {
        const uint8_t* rk = roundKeys + round * 16;
        for (int i = 0; i < 16; ++i)
            s[i] ^= rk[i];
    };
    auto invShiftRows = [&]()
    {
        uint8_t t[16];
        std::memcpy(t, s, 16);
        s[1] = t[13];
        s[5] = t[1];
        s[9] = t[5];
        s[13] = t[9];
        s[2] = t[10];
        s[6] = t[14];
        s[10] = t[2];
        s[14] = t[6];
        s[3] = t[7];
        s[7] = t[11];
        s[11] = t[15];
        s[15] = t[3];
    };
    auto invSubBytes = [&]()
    {
        for (int i = 0; i < 16; ++i)
            s[i] = kAesInvSbox[s[i]];
    };
    auto invMixColumns = [&]()
    {
        for (int c = 0; c < 4; ++c)
        {
            uint8_t* col = s + c * 4;
            uint8_t a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
            col[0] = GfMul(a0, 14) ^ GfMul(a1, 11) ^ GfMul(a2, 13) ^ GfMul(a3, 9);
            col[1] = GfMul(a0, 9) ^ GfMul(a1, 14) ^ GfMul(a2, 11) ^ GfMul(a3, 13);
            col[2] = GfMul(a0, 13) ^ GfMul(a1, 9) ^ GfMul(a2, 14) ^ GfMul(a3, 11);
            col[3] = GfMul(a0, 11) ^ GfMul(a1, 13) ^ GfMul(a2, 9) ^ GfMul(a3, 14);
        }
    };

    addRoundKey(14);
    for (int r = 13; r >= 1; --r)
    {
        invShiftRows();
        invSubBytes();
        addRoundKey(r);
        invMixColumns();
    }
    invShiftRows();
    invSubBytes();
    addRoundKey(0);
}

bool Aes256CbcDecryptInPlace(uint8_t* data, size_t len, const uint8_t key[32], const uint8_t iv[16])
{
    if (len % 16 != 0)
        return false;
    uint8_t roundKeys[240];
    Aes256KeyExpand(key, roundKeys);
    uint8_t prev[16];
    std::memcpy(prev, iv, 16);
    for (size_t off = 0; off < len; off += 16)
    {
        uint8_t enc[16];
        std::memcpy(enc, data + off, 16);
        Aes256DecryptBlock(roundKeys, data + off);
        for (int i = 0; i < 16; ++i)
            data[off + i] ^= prev[i];
        std::memcpy(prev, enc, 16);
    }
    return true;
}

bool FindMaskedPattern(const uint8_t* hay,
                       size_t hayLen,
                       const uint8_t* pat,
                       const uint8_t* mask,
                       size_t patLen,
                       size_t& outPos)
{
    if (patLen == 0 || patLen > hayLen)
        return false;
    for (size_t i = 0; i + patLen <= hayLen; ++i)
    {
        bool match = true;
        for (size_t j = 0; j < patLen; ++j)
        {
            if ((hay[i + j] & mask[j]) != (pat[j] & mask[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            outPos = i;
            return true;
        }
    }
    return false;
}

uint32_t SteamStub31HeaderSizeFromBind(const uint8_t* bind, size_t bindLen)
{
    static const uint8_t kP1[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0, 0, 0,
                                  0,    0x53, 0,    0,    0,    0, 0, 0x68};
    static const uint8_t kM1[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0,
                                  0,    0xFF, 0,    0,    0,    0, 0, 0xFF};
    static const uint8_t kP2[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0,    0,    0,   0,
                                  0x53, 0,    0,    0,    0,    0,    0x8D, 0x83};
    static const uint8_t kM2[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0,    0,    0,   0,
                                  0xFF, 0,    0,    0,    0,    0,    0xFF, 0xFF};
    static const uint8_t kP3[] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0, 0, 0, 0, 0x56, 0,
                                  0,    0,    0,    0,    0,    0, 0, 0, 0, 0x8D};
    static const uint8_t kM3[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0xFF, 0,
                                  0,    0,    0,    0,    0,    0, 0, 0, 0, 0xFF};

    struct PatSpec
    {
        const uint8_t* p;
        const uint8_t* m;
        size_t len;
        size_t sizeOff;
    };
    const PatSpec specs[] = {
        {kP1, kM1, sizeof(kP1), 0x10},
        {kP2, kM2, sizeof(kP2), 0x16},
        {kP3, kM3, sizeof(kP3), 0x10},
    };
    for (const auto& s : specs)
    {
        size_t at = 0;
        if (!FindMaskedPattern(bind, bindLen, s.p, s.m, s.len, at))
            continue;
        if (at + s.sizeOff + 4 <= bindLen)
        {
            uint32_t sz = ReadLe32(bind + at + s.sizeOff);
            if (sz != 0)
                return sz;
        }
    }
    return 0;
}

// ============================================================================
// BLAKE2s & BLAKE2b (RFC 7693)
// ============================================================================
static const uint32_t kBlake2sIv[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u,
};

static const uint64_t kBlake2bIv[8] = {
    0x6A09E667F3BCC908ULL, 0xBB67AE8584CAA73BULL, 0x3C6EF372FE94F82BULL, 0xA54FF53A5F1D36F1ULL,
    0x510E527FADE682D1ULL, 0x9B05688C2B3E6C1FULL, 0x1F83D9ABFB41BD6BULL, 0x5BE0CD19137E2179ULL,
};

static const uint8_t kBlake2Sigma[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
};

inline void Blake2sG(uint32_t v[16], int a, int b, int c, int d, uint32_t x, uint32_t y)
{
    v[a] = v[a] + v[b] + x;
    v[d] = RotR32(v[d] ^ v[a], 16);
    v[c] = v[c] + v[d];
    v[b] = RotR32(v[b] ^ v[c], 12);
    v[a] = v[a] + v[b] + y;
    v[d] = RotR32(v[d] ^ v[a], 8);
    v[c] = v[c] + v[d];
    v[b] = RotR32(v[b] ^ v[c], 7);
}

void Blake2sCompress(uint32_t h[8], const uint8_t block[64], uint64_t t, bool last)
{
    uint32_t m[16];
    for (int i = 0; i < 16; ++i)
        m[i] = ReadLe32(block + i * 4);
    uint32_t v[16];
    std::memcpy(v, h, 32);
    std::memcpy(v + 8, kBlake2sIv, 32);
    v[12] ^= static_cast<uint32_t>(t);
    v[13] ^= static_cast<uint32_t>(t >> 32);
    if (last)
        v[14] = ~v[14];
    for (int r = 0; r < 10; ++r)
    {
        const uint8_t* s = kBlake2Sigma[r];
        Blake2sG(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
        Blake2sG(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
        Blake2sG(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
        Blake2sG(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
        Blake2sG(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
        Blake2sG(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
        Blake2sG(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
        Blake2sG(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i)
        h[i] ^= v[i] ^ v[i + 8];
}

inline void Blake2bG(uint64_t v[16], int a, int b, int c, int d, uint64_t x, uint64_t y)
{
    v[a] = v[a] + v[b] + x;
    v[d] = RotR64(v[d] ^ v[a], 32);
    v[c] = v[c] + v[d];
    v[b] = RotR64(v[b] ^ v[c], 24);
    v[a] = v[a] + v[b] + y;
    v[d] = RotR64(v[d] ^ v[a], 16);
    v[c] = v[c] + v[d];
    v[b] = RotR64(v[b] ^ v[c], 63);
}

void Blake2bCompress(uint64_t h[8], const uint8_t block[128], uint64_t t, bool last)
{
    uint64_t m[16];
    for (int i = 0; i < 16; ++i)
        m[i] = ReadLe64(block + i * 8);
    uint64_t v[16];
    std::memcpy(v, h, 64);
    std::memcpy(v + 8, kBlake2bIv, 64);
    v[12] ^= t;
    if (last)
        v[14] = ~v[14];
    for (int r = 0; r < 12; ++r)
    {
        const uint8_t* s = kBlake2Sigma[r];
        Blake2bG(v, 0, 4, 8, 12, m[s[0]], m[s[1]]);
        Blake2bG(v, 1, 5, 9, 13, m[s[2]], m[s[3]]);
        Blake2bG(v, 2, 6, 10, 14, m[s[4]], m[s[5]]);
        Blake2bG(v, 3, 7, 11, 15, m[s[6]], m[s[7]]);
        Blake2bG(v, 0, 5, 10, 15, m[s[8]], m[s[9]]);
        Blake2bG(v, 1, 6, 11, 12, m[s[10]], m[s[11]]);
        Blake2bG(v, 2, 7, 8, 13, m[s[12]], m[s[13]]);
        Blake2bG(v, 3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i)
        h[i] ^= v[i] ^ v[i + 8];
}

// ============================================================================
// Argon2i v1.3 (RFC 9106)
// ============================================================================
struct ArgonBlock
{
    uint64_t v[128]{};
};

inline uint64_t FMul(uint64_t x, uint64_t y)
{
    uint64_t xLo = x & 0xFFFFFFFFULL;
    uint64_t yLo = y & 0xFFFFFFFFULL;
    return x + y + 2ULL * (xLo * yLo);
}

inline void ArgonGb(uint64_t& a, uint64_t& b, uint64_t& c, uint64_t& d)
{
    a = FMul(a, b);
    d = RotR64(d ^ a, 32);
    c = FMul(c, d);
    b = RotR64(b ^ c, 24);
    a = FMul(a, b);
    d = RotR64(d ^ a, 16);
    c = FMul(c, d);
    b = RotR64(b ^ c, 63);
}

inline void ArgonP(uint64_t& v0,
                   uint64_t& v1,
                   uint64_t& v2,
                   uint64_t& v3,
                   uint64_t& v4,
                   uint64_t& v5,
                   uint64_t& v6,
                   uint64_t& v7,
                   uint64_t& v8,
                   uint64_t& v9,
                   uint64_t& v10,
                   uint64_t& v11,
                   uint64_t& v12,
                   uint64_t& v13,
                   uint64_t& v14,
                   uint64_t& v15)
{
    ArgonGb(v0, v4, v8, v12);
    ArgonGb(v1, v5, v9, v13);
    ArgonGb(v2, v6, v10, v14);
    ArgonGb(v3, v7, v11, v15);
    ArgonGb(v0, v5, v10, v15);
    ArgonGb(v1, v6, v11, v12);
    ArgonGb(v2, v7, v8, v13);
    ArgonGb(v3, v4, v9, v14);
}

void ArgonG(const ArgonBlock& x, const ArgonBlock& y, ArgonBlock& out, bool xorOut)
{
    ArgonBlock r;
    for (int i = 0; i < 128; ++i)
        r.v[i] = x.v[i] ^ y.v[i];
    ArgonBlock z = r;
    for (int row = 0; row < 8; ++row)
    {
        uint64_t* q = z.v + row * 16;
        ArgonP(q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7], q[8], q[9], q[10], q[11], q[12],
               q[13], q[14], q[15]);
    }
    for (int col = 0; col < 8; ++col)
    {
        size_t b = static_cast<size_t>(col) * 2;
        ArgonP(z.v[b], z.v[b + 1], z.v[b + 16], z.v[b + 17], z.v[b + 32], z.v[b + 33], z.v[b + 48],
               z.v[b + 49], z.v[b + 64], z.v[b + 65], z.v[b + 80], z.v[b + 81], z.v[b + 96],
               z.v[b + 97], z.v[b + 112], z.v[b + 113]);
    }
    if (xorOut)
    {
        for (int i = 0; i < 128; ++i)
            out.v[i] ^= r.v[i] ^ z.v[i];
    }
    else
    {
        for (int i = 0; i < 128; ++i)
            out.v[i] = r.v[i] ^ z.v[i];
    }
}

void ArgonHPrime(const uint8_t* in, size_t inLen, uint8_t* out, size_t outLen)
{
    Bytes buf(4 + inLen);
    WriteLe32(buf.data(), static_cast<uint32_t>(outLen));
    if (inLen > 0)
        std::memcpy(buf.data() + 4, in, inLen);

    if (outLen <= 64)
    {
        Blake2bVar(buf.data(), buf.size(), out, outLen);
        return;
    }
    uint8_t v[64];
    Blake2bVar(buf.data(), buf.size(), v, 64);
    std::memcpy(out, v, 32);
    size_t produced = 32;
    while (outLen - produced > 64)
    {
        uint8_t next[64];
        Blake2bVar(v, 64, next, 64);
        std::memcpy(v, next, 64);
        std::memcpy(out + produced, v, 32);
        produced += 32;
    }
    Blake2bVar(v, 64, out + produced, outLen - produced);
}

void ArgonGenAddresses(uint32_t pass,
                       uint32_t lane,
                       uint32_t slice,
                       uint32_t memBlocks,
                       uint32_t tCost,
                       uint32_t counter,
                       ArgonBlock& out)
{
    ArgonBlock in;
    in.v[0] = pass;
    in.v[1] = lane;
    in.v[2] = slice;
    in.v[3] = memBlocks;
    in.v[4] = tCost;
    in.v[5] = 1; // Argon2i type = 1
    in.v[6] = counter;
    ArgonBlock zero;
    ArgonBlock tmp;
    ArgonG(zero, in, tmp, false);
    ArgonG(zero, tmp, out, false);
}

uint32_t ArgonIndexAlpha(uint32_t pass,
                         uint32_t slice,
                         uint32_t laneLen,
                         uint32_t segLen,
                         uint32_t idxInSeg,
                         uint32_t pseudoRand,
                         bool sameLane)
{
    uint32_t refAreaSize = 0;
    if (pass == 0)
    {
        if (slice == 0)
            refAreaSize = idxInSeg - 1;
        else if (sameLane)
            refAreaSize = slice * segLen + idxInSeg - 1;
        else
            refAreaSize = slice * segLen - (idxInSeg == 0 ? 1 : 0);
    }
    else
    {
        if (sameLane)
            refAreaSize = laneLen - segLen + idxInSeg - 1;
        else
            refAreaSize = laneLen - segLen - (idxInSeg == 0 ? 1 : 0);
    }

    uint64_t relPos = pseudoRand;
    relPos = (relPos * relPos) >> 32;
    relPos = refAreaSize - 1 - ((refAreaSize * relPos) >> 32);

    uint32_t startPos = 0;
    if (pass != 0)
        startPos = (slice == 3) ? 0 : (slice + 1) * segLen;
    return static_cast<uint32_t>((startPos + relPos) % laneLen);
}

// ============================================================================
// ChaCha / HChaCha / Poly1305 / XChaCha20-Poly1305
// ============================================================================
inline void ChaChaQuarter(uint32_t x[16], int a, int b, int c, int d)
{
    x[a] += x[b];
    x[d] = RotL32(x[d] ^ x[a], 16);
    x[c] += x[d];
    x[b] = RotL32(x[b] ^ x[c], 12);
    x[a] += x[b];
    x[d] = RotL32(x[d] ^ x[a], 8);
    x[c] += x[d];
    x[b] = RotL32(x[b] ^ x[c], 7);
}

void ChaChaRounds(uint32_t x[16], int doubleRounds)
{
    for (int i = 0; i < doubleRounds; ++i)
    {
        ChaChaQuarter(x, 0, 4, 8, 12);
        ChaChaQuarter(x, 1, 5, 9, 13);
        ChaChaQuarter(x, 2, 6, 10, 14);
        ChaChaQuarter(x, 3, 7, 11, 15);
        ChaChaQuarter(x, 0, 5, 10, 15);
        ChaChaQuarter(x, 1, 6, 11, 12);
        ChaChaQuarter(x, 2, 7, 8, 13);
        ChaChaQuarter(x, 3, 4, 9, 14);
    }
}

void ChaCha20Block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t init[16] = {
        0x61707865u, 0x3320646Eu, 0x79622D32u, 0x6B206574u,
        ReadLe32(key + 0), ReadLe32(key + 4), ReadLe32(key + 8), ReadLe32(key + 12),
        ReadLe32(key + 16), ReadLe32(key + 20), ReadLe32(key + 24), ReadLe32(key + 28),
        counter, ReadLe32(nonce + 0), ReadLe32(nonce + 4), ReadLe32(nonce + 8),
    };
    uint32_t work[16];
    std::memcpy(work, init, sizeof(work));
    ChaChaRounds(work, 10);
    for (int i = 0; i < 16; ++i)
        WriteLe32(out + i * 4, work[i] + init[i]);
}

void HChaCha20(const uint8_t key[32], const uint8_t nonce16[16], uint8_t subkey[32])
{
    uint32_t x[16] = {
        0x61707865u, 0x3320646Eu, 0x79622D32u, 0x6B206574u,
        ReadLe32(key + 0), ReadLe32(key + 4), ReadLe32(key + 8), ReadLe32(key + 12),
        ReadLe32(key + 16), ReadLe32(key + 20), ReadLe32(key + 24), ReadLe32(key + 28),
        ReadLe32(nonce16 + 0), ReadLe32(nonce16 + 4), ReadLe32(nonce16 + 8), ReadLe32(nonce16 + 12),
    };
    ChaChaRounds(x, 10);
    for (int i = 0; i < 4; ++i)
        WriteLe32(subkey + i * 4, x[i]);
    for (int i = 0; i < 4; ++i)
        WriteLe32(subkey + (4 + i) * 4, x[12 + i]);
}

void DeriveXChaChaSubkey(const uint8_t key[32],
                         const uint8_t nonce24[24],
                         uint8_t subkey[32],
                         uint8_t subnonce[12])
{
    HChaCha20(key, nonce24, subkey);
    subnonce[0] = 0;
    subnonce[1] = 0;
    subnonce[2] = 0;
    subnonce[3] = 0;
    std::memcpy(subnonce + 4, nonce24 + 16, 8);
}

// Poly1305 (RFC 8439, 5x26-bit limbs)
struct Poly1305State
{
    uint32_t r[5]{};
    uint32_t h[5]{};
    uint32_t pad[4]{};
    uint8_t buf[16]{};
    size_t bufUsed = 0;

    explicit Poly1305State(const uint8_t key[32])
    {
        r[0] = (ReadLe32(key + 0)) & 0x3FFFFFFu;
        r[1] = (ReadLe32(key + 3) >> 2) & 0x3FFFF03u;
        r[2] = (ReadLe32(key + 6) >> 4) & 0x3FFC0FFu;
        r[3] = (ReadLe32(key + 9) >> 6) & 0x3F03FFFu;
        r[4] = (ReadLe32(key + 12) >> 8) & 0x00FFFFFu;
        pad[0] = ReadLe32(key + 16);
        pad[1] = ReadLe32(key + 20);
        pad[2] = ReadLe32(key + 24);
        pad[3] = ReadLe32(key + 28);
    }

    void ProcessBlock(const uint8_t m[16], bool partial)
    {
        uint32_t hibit = partial ? 0u : (1u << 24);
        uint32_t r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3], r4 = r[4];
        uint32_t s1 = r1 * 5, s2 = r2 * 5, s3 = r3 * 5, s4 = r4 * 5;

        uint32_t h0 = h[0] + (ReadLe32(m + 0) & 0x3FFFFFFu);
        uint32_t h1 = h[1] + ((ReadLe32(m + 3) >> 2) & 0x3FFFFFFu);
        uint32_t h2 = h[2] + ((ReadLe32(m + 6) >> 4) & 0x3FFFFFFu);
        uint32_t h3 = h[3] + ((ReadLe32(m + 9) >> 6) & 0x3FFFFFFu);
        uint32_t h4 = h[4] + ((ReadLe32(m + 12) >> 8) | hibit);

        uint64_t d0 = static_cast<uint64_t>(h0) * r0 + static_cast<uint64_t>(h1) * s4 +
                      static_cast<uint64_t>(h2) * s3 + static_cast<uint64_t>(h3) * s2 +
                      static_cast<uint64_t>(h4) * s1;
        uint64_t d1 = static_cast<uint64_t>(h0) * r1 + static_cast<uint64_t>(h1) * r0 +
                      static_cast<uint64_t>(h2) * s4 + static_cast<uint64_t>(h3) * s3 +
                      static_cast<uint64_t>(h4) * s2;
        uint64_t d2 = static_cast<uint64_t>(h0) * r2 + static_cast<uint64_t>(h1) * r1 +
                      static_cast<uint64_t>(h2) * r0 + static_cast<uint64_t>(h3) * s4 +
                      static_cast<uint64_t>(h4) * s3;
        uint64_t d3 = static_cast<uint64_t>(h0) * r3 + static_cast<uint64_t>(h1) * r2 +
                      static_cast<uint64_t>(h2) * r1 + static_cast<uint64_t>(h3) * r0 +
                      static_cast<uint64_t>(h4) * s4;
        uint64_t d4 = static_cast<uint64_t>(h0) * r4 + static_cast<uint64_t>(h1) * r3 +
                      static_cast<uint64_t>(h2) * r2 + static_cast<uint64_t>(h3) * r1 +
                      static_cast<uint64_t>(h4) * r0;

        uint64_t c;
        c = d0 >> 26;
        h0 = static_cast<uint32_t>(d0) & 0x3FFFFFFu;
        d1 += c;
        c = d1 >> 26;
        h1 = static_cast<uint32_t>(d1) & 0x3FFFFFFu;
        d2 += c;
        c = d2 >> 26;
        h2 = static_cast<uint32_t>(d2) & 0x3FFFFFFu;
        d3 += c;
        c = d3 >> 26;
        h3 = static_cast<uint32_t>(d3) & 0x3FFFFFFu;
        d4 += c;
        c = d4 >> 26;
        h4 = static_cast<uint32_t>(d4) & 0x3FFFFFFu;
        h0 += static_cast<uint32_t>(c) * 5;
        c = h0 >> 26;
        h0 &= 0x3FFFFFFu;
        h1 += static_cast<uint32_t>(c);

        h[0] = h0;
        h[1] = h1;
        h[2] = h2;
        h[3] = h3;
        h[4] = h4;
    }

    void Update(const uint8_t* data, size_t len)
    {
        if (!data || len == 0)
            return;
        size_t off = 0;
        if (bufUsed > 0)
        {
            size_t want = std::min(16 - bufUsed, len);
            std::memcpy(buf + bufUsed, data, want);
            bufUsed += want;
            off += want;
            if (bufUsed == 16)
            {
                ProcessBlock(buf, false);
                bufUsed = 0;
            }
        }
        while (len - off >= 16)
        {
            ProcessBlock(data + off, false);
            off += 16;
        }
        if (off < len)
        {
            size_t rem = len - off;
            std::memcpy(buf, data + off, rem);
            bufUsed = rem;
        }
    }

    void Finalize(uint8_t mac[16])
    {
        if (bufUsed > 0)
        {
            std::memset(buf + bufUsed, 0, 16 - bufUsed);
            buf[bufUsed] = 1;
            ProcessBlock(buf, true);
            bufUsed = 0;
        }
        uint32_t h0 = h[0], h1 = h[1], h2 = h[2], h3 = h[3], h4 = h[4];
        uint32_t c;
        c = h1 >> 26;
        h1 &= 0x3FFFFFFu;
        h2 += c;
        c = h2 >> 26;
        h2 &= 0x3FFFFFFu;
        h3 += c;
        c = h3 >> 26;
        h3 &= 0x3FFFFFFu;
        h4 += c;
        c = h4 >> 26;
        h4 &= 0x3FFFFFFu;
        h0 += c * 5;
        c = h0 >> 26;
        h0 &= 0x3FFFFFFu;
        h1 += c;

        uint32_t g0 = h0 + 5;
        c = g0 >> 26;
        g0 &= 0x3FFFFFFu;
        uint32_t g1 = h1 + c;
        c = g1 >> 26;
        g1 &= 0x3FFFFFFu;
        uint32_t g2 = h2 + c;
        c = g2 >> 26;
        g2 &= 0x3FFFFFFu;
        uint32_t g3 = h3 + c;
        c = g3 >> 26;
        g3 &= 0x3FFFFFFu;
        uint32_t g4 = h4 + c - (1u << 26);

        uint32_t mask = (g4 >> 31) - 1;
        g0 &= mask;
        g1 &= mask;
        g2 &= mask;
        g3 &= mask;
        g4 &= mask;
        mask = ~mask;
        h0 = (h0 & mask) | g0;
        h1 = (h1 & mask) | g1;
        h2 = (h2 & mask) | g2;
        h3 = (h3 & mask) | g3;
        h4 = (h4 & mask) | g4;

        h0 = (h0 | (h1 << 26)) & 0xFFFFFFFFu;
        h1 = ((h1 >> 6) | (h2 << 20)) & 0xFFFFFFFFu;
        h2 = ((h2 >> 12) | (h3 << 14)) & 0xFFFFFFFFu;
        h3 = ((h3 >> 18) | (h4 << 8)) & 0xFFFFFFFFu;

        uint64_t f = static_cast<uint64_t>(h0) + pad[0];
        h0 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(h1) + pad[1] + (f >> 32);
        h1 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(h2) + pad[2] + (f >> 32);
        h2 = static_cast<uint32_t>(f);
        f = static_cast<uint64_t>(h3) + pad[3] + (f >> 32);
        h3 = static_cast<uint32_t>(f);

        WriteLe32(mac + 0, h0);
        WriteLe32(mac + 4, h1);
        WriteLe32(mac + 8, h2);
        WriteLe32(mac + 12, h3);
    }
};

void ComputeAeadTagEmptyAad(const uint8_t polyKey[32],
                            const uint8_t* ciphertext,
                            size_t ctLen,
                            uint8_t tag[16])
{
    Poly1305State st(polyKey);
    if (ctLen > 0)
    {
        st.Update(ciphertext, ctLen);
        size_t rem = ctLen % 16;
        if (rem != 0)
        {
            uint8_t zeros[16] = {};
            st.Update(zeros, 16 - rem);
        }
    }
    uint8_t lens[16] = {};
    WriteLe64(lens, 0); // AAD length = 0
    WriteLe64(lens + 8, static_cast<uint64_t>(ctLen));
    st.Update(lens, 16);
    st.Finalize(tag);
}

void ChaCha20Xor(const uint8_t key[32],
                 const uint8_t nonce[12],
                 uint32_t initialCounter,
                 const uint8_t* in,
                 uint8_t* out,
                 size_t len)
{
    uint32_t counter = initialCounter;
    size_t off = 0;
    uint8_t block[64];
    while (off < len)
    {
        ChaCha20Block(key, counter++, nonce, block);
        size_t take = std::min<size_t>(64, len - off);
        for (size_t i = 0; i < take; ++i)
            out[off + i] = in[off + i] ^ block[i];
        off += take;
    }
}

// ============================================================================
// DripValue generator RNG & VM builder
// ============================================================================
uint64_t SplitMix64Final(uint64_t v)
{
    v = (v ^ (v >> 30)) * 0xBF58476D1CE4E5B9ULL;
    v = (v ^ (v >> 27)) * 0x94D049BB133111EBULL;
    return v ^ (v >> 31);
}

struct DripRng
{
    uint64_t s0 = 0;
    uint64_t s1 = 0;
    uint8_t randomType = 0;

    static DripRng ForLane(uint32_t lane, uint8_t rtype)
    {
        constexpr uint64_t kGamma = 0x9E3779B97F4A7C15ULL;
        uint64_t base = (static_cast<uint64_t>(~lane) << 32) | static_cast<uint64_t>(lane);
        DripRng r;
        r.s0 = SplitMix64Final(base + kGamma);
        r.s1 = SplitMix64Final(base + kGamma * 2ULL);
        r.randomType = rtype;
        return r;
    }

    uint64_t NextU64()
    {
        if (randomType == 0)
        {
            uint64_t res = RotL64(s0 + s1, 17) + s0;
            s1 ^= s0;
            s0 = RotL64(s0, 49) ^ s1 ^ (s1 << 21);
            s1 = RotL64(s1, 28);
            return res;
        }
        uint64_t res = RotL64(s0 * 5ULL, 7) * 9ULL;
        s1 ^= s0;
        s0 = RotL64(s0, 24) ^ s1 ^ (s1 << 16);
        s1 = RotL64(s1, 37);
        return res;
    }

    uint32_t NextU32() { return static_cast<uint32_t>(NextU64()); }
};

Hxv4Boundary BoundaryFromDrip(uint64_t value, bool nullMode)
{
    Hxv4Boundary b;
    b.position0 = (value >> 48) & 0xFFFFu;
    b.position1 = (value >> 32) & 0xFFFFu;
    if (b.position0 == b.position1)
        b.position1 = b.position1 + 1;
    b.xorByte = static_cast<uint8_t>(value & 0xFFu);
    if (b.xorByte == 0 && !nullMode)
        b.xorByte = 0xA5u;
    if (!nullMode)
    {
        b.correction0 = static_cast<uint8_t>((value >> 8) & 0xFFu);
        b.correction1 = static_cast<uint8_t>((value >> 16) & 0xFFu);
    }
    return b;
}

void ApplyBoundaryCorrections(const Hxv4Boundary& b,
                               uint64_t split,
                               bool leftSide,
                               uint64_t start,
                               uint64_t end,
                               uint8_t* data)
{
    const uint64_t positions[2] = {b.position0, b.position1};
    const uint8_t values[2] = {b.correction0, b.correction1};
    for (int i = 0; i < 2; ++i)
    {
        if (values[i] == 0 || positions[i] < start || positions[i] >= end)
            continue;
        if (leftSide && positions[i] >= split)
            continue;
        if (!leftSide && positions[i] < split)
            continue;
        data[static_cast<size_t>(positions[i] - start)] ^= values[i];
    }
}

// ============================================================================
// Hxv4 Table TJS big-endian variant parser
// ============================================================================
struct VariantCursor
{
    const uint8_t* data = nullptr;
    size_t len = 0;
    size_t pos = 0;

    bool Take(size_t n, const uint8_t*& out)
    {
        if (n > len - pos)
            return false;
        out = data + pos;
        pos += n;
        return true;
    }
    size_t Remaining() const { return pos <= len ? (len - pos) : 0; }
    bool ReadU8(uint8_t& out)
    {
        const uint8_t* p = nullptr;
        if (!Take(1, p))
            return false;
        out = p[0];
        return true;
    }
    bool ReadBeI32(int32_t& out)
    {
        const uint8_t* p = nullptr;
        if (!Take(4, p))
            return false;
        out = static_cast<int32_t>(ReadBe32(p));
        return true;
    }
    bool ReadBeI64(int64_t& out)
    {
        const uint8_t* p = nullptr;
        if (!Take(8, p))
            return false;
        out = static_cast<int64_t>(ReadBe64(p));
        return true;
    }
};

struct HxObj
{
    enum class Kind : uint8_t
    {
        Null,
        String,
        Octet,
        Int,
        Float,
        Array,
        Dict
    } kind = Kind::Null;
    int64_t intVal = 0;
    double floatVal = 0.0;
    std::string strVal;
    Bytes bytesVal;
    std::vector<HxObj> arrayVal;
    std::map<std::string, HxObj> dictVal;
};

bool ReadHxString(VariantCursor& c, std::string& out)
{
    int32_t chars = 0;
    if (!c.ReadBeI32(chars) || chars < 0)
        return false;
    size_t byteLen = 0;
    if (static_cast<size_t>(chars) > std::numeric_limits<size_t>::max() / 2)
        return false;
    byteLen = static_cast<size_t>(chars) * 2;
    const uint8_t* raw = nullptr;
    if (!c.Take(byteLen, raw))
        return false;
    std::u16string u16;
    u16.reserve(static_cast<size_t>(chars));
    for (int32_t i = 0; i < chars; ++i)
        u16.push_back(static_cast<char16_t>(ReadBe16(raw + i * 2)));
    out = Utf16ToUtf8(u16);
    return true;
}

bool ReadHxObject(VariantCursor& c, HxObj& out, int depth, size_t& nodeBudget, std::string* error)
{
    if (depth > 128)
    {
        SetError(error, "Hxv4 index nesting limit exceeded");
        return false;
    }
    if (nodeBudget == 0)
    {
        SetError(error, "Hxv4 index node limit exceeded");
        return false;
    }
    --nodeBudget;
    uint8_t tag = 0;
    if (!c.ReadU8(tag))
    {
        SetError(error, "truncated Hxv4 index object tag");
        return false;
    }
    switch (tag)
    {
    case 0x00:
    case 0x01:
        out.kind = HxObj::Kind::Null;
        return true;
    case 0x02:
        out.kind = HxObj::Kind::String;
        if (!ReadHxString(c, out.strVal))
        {
            SetError(error, "truncated Hxv4 string");
            return false;
        }
        return true;
    case 0x03:
    {
        int32_t count = 0;
        if (!c.ReadBeI32(count) || count < 0)
        {
            SetError(error, "invalid Hxv4 octet length");
            return false;
        }
        const uint8_t* p = nullptr;
        if (!c.Take(static_cast<size_t>(count), p))
        {
            SetError(error, "truncated Hxv4 octet");
            return false;
        }
        out.kind = HxObj::Kind::Octet;
        out.bytesVal.assign(p, p + count);
        return true;
    }
    case 0x04:
        out.kind = HxObj::Kind::Int;
        if (!c.ReadBeI64(out.intVal))
        {
            SetError(error, "truncated Hxv4 integer");
            return false;
        }
        return true;
    case 0x05:
    {
        int64_t bits = 0;
        if (!c.ReadBeI64(bits))
        {
            SetError(error, "truncated Hxv4 float");
            return false;
        }
        out.kind = HxObj::Kind::Float;
        std::memcpy(&out.floatVal, &bits, sizeof(double));
        return true;
    }
    case 0x81:
    {
        int32_t count = 0;
        if (!c.ReadBeI32(count) || count < 0 || count > 2000000 ||
            static_cast<size_t>(count) > c.Remaining() ||
            static_cast<size_t>(count) > nodeBudget)
        {
            SetError(error, "invalid Hxv4 array count");
            return false;
        }
        out.kind = HxObj::Kind::Array;
        out.arrayVal.reserve(static_cast<size_t>(count));
        for (int32_t i = 0; i < count; ++i)
        {
            HxObj elem;
            if (!ReadHxObject(c, elem, depth + 1, nodeBudget, error))
                return false;
            out.arrayVal.push_back(std::move(elem));
        }
        return true;
    }
    case 0xC1:
    {
        int32_t count = 0;
        if (!c.ReadBeI32(count) || count < 0 || count > 1000000 ||
            static_cast<size_t>(count) > c.Remaining() / 5 ||
            static_cast<size_t>(count) > nodeBudget)
        {
            SetError(error, "invalid Hxv4 dictionary count");
            return false;
        }
        out.kind = HxObj::Kind::Dict;
        for (int32_t i = 0; i < count; ++i)
        {
            std::string key;
            if (!ReadHxString(c, key))
            {
                SetError(error, "truncated Hxv4 dictionary key");
                return false;
            }
            HxObj val;
            if (!ReadHxObject(c, val, depth + 1, nodeBudget, error))
                return false;
            out.dictVal[std::move(key)] = std::move(val);
        }
        return true;
    }
    default:
        SetError(error, "unknown Hxv4 index object tag");
        return false;
    }
}

bool ZlibInflateExact(const uint8_t* src,
                      size_t srcLen,
                      size_t expectedLen,
                      Bytes& out,
                      std::string* error)
{
    if (expectedLen == 0 || expectedLen > 256u * 1024u * 1024u)
    {
        SetError(error, "unreasonable uncompressed size");
        return false;
    }
    out.resize(expectedLen);
    uLongf destLen = static_cast<uLongf>(expectedLen);
    int rc = uncompress(out.data(), &destLen, src, static_cast<uLong>(srcLen));
    if (rc != Z_OK || static_cast<size_t>(destLen) != expectedLen)
    {
        out.clear();
        SetError(error, "zlib inflate failed");
        return false;
    }
    return true;
}

// ============================================================================
// PE bres salt & BOOTSTRAP helpers
// ============================================================================
const uint8_t* MatchResourceSaltPointerField(const uint8_t* bytes, size_t avail)
{
    if (avail < 33)
        return nullptr;
    if (bytes[0] != 0x83 || bytes[1] != 0x3D || bytes[6] != 0x00 || bytes[7] != 0x0F ||
        bytes[8] != 0x86)
        return nullptr;
    size_t stores = (bytes[13] == 0x8B && bytes[14] == 0x35) ? 19 : 13;
    if (stores + 20 > avail)
        return nullptr;
    const uint8_t* pair = bytes + stores;
    if (pair[0] != 0xC7 || pair[1] != 0x05 || pair[10] != 0xC7 || pair[11] != 0x05)
        return nullptr;
    if (ReadLe32(pair + 16) != static_cast<uint32_t>(kResourceSaltLen))
        return nullptr;
    return pair + 6;
}

bool FindBootstrapItem(const Bytes& dll,
                       const char* name,
                       bool (*validator)(const uint8_t*, size_t),
                       Bytes& out)
{
    size_t nameLen = std::strlen(name);
    Bytes tag(nameLen + 1);
    std::memcpy(tag.data(), name, nameLen);
    tag[nameLen] = 0;

    size_t start = 0;
    while (start + tag.size() <= dll.size())
    {
        auto it = std::search(dll.begin() + static_cast<ptrdiff_t>(start), dll.end(), tag.begin(),
                              tag.end());
        if (it == dll.end())
            break;
        size_t at = static_cast<size_t>(it - dll.begin());
        size_t lenAt = at + tag.size();
        if (lenAt + 2 > dll.size())
            break;
        uint16_t len = ReadLe16(dll.data() + lenAt);
        size_t payloadAt = lenAt + 2;
        if (payloadAt + len <= dll.size() && validator(dll.data() + payloadAt, len))
        {
            out.assign(dll.data() + payloadAt, dll.data() + payloadAt + len);
            return true;
        }
        start = at + 1;
    }
    return false;
}

bool HasUniqueKdfUse(const uint8_t* window, size_t len)
{
    static const uint8_t kPushDwordPtrEsi[] = {0xFF, 0x36};
    auto it = std::search(window, window + len, kPushDwordPtrEsi, kPushDwordPtrEsi + 2);
    if (it == window + len)
        return false;
    const uint8_t* tail = it + 2;
    size_t tailLen = static_cast<size_t>((window + len) - tail);
    static const uint8_t kPush8[] = {0x6A, 0x08};
    bool hasPush8 = std::search(tail, tail + tailLen, kPush8, kPush8 + 2) != tail + tailLen;
    bool hasPushEsi = std::find(tail, tail + tailLen, uint8_t{0x56}) != tail + tailLen;
    bool hasCall = std::find(tail, tail + tailLen, uint8_t{0xE8}) != tail + tailLen;
    return hasPush8 && hasPushEsi && hasCall;
}

std::vector<std::array<uint8_t, 8>> CollectArchiveSeedCandidates(const Bytes& bootstrap)
{
    std::set<std::array<uint8_t, 8>> seeds;
    auto insertNonZero = [&](const uint8_t* p)
    {
        std::array<uint8_t, 8> s{};
        std::memcpy(s.data(), p, 8);
        if (std::any_of(s.begin(), s.end(), [](uint8_t b) { return b != 0; }))
            seeds.insert(s);
    };

    PeLayout pe;
    if (ParsePeLayout(bootstrap.data(), bootstrap.size(), pe))
    {
        size_t seedOff = 0;
        if (RvaSlice(pe, bootstrap.data(), bootstrap.size(), kKnownArchiveSeedRva, 8, seedOff))
            insertNonZero(bootstrap.data() + seedOff);
    }

    auto xoptIt = std::search(bootstrap.begin(), bootstrap.end(), std::begin(kXoptMarker),
                              std::end(kXoptMarker));
    if (xoptIt != bootstrap.end())
    {
        size_t keyAt = static_cast<size_t>(xoptIt - bootstrap.begin()) + sizeof(kXoptMarker);
        if (keyAt + 8 <= bootstrap.size())
            insertNonZero(bootstrap.data() + keyAt);
    }

    for (size_t pos = 0; pos + 0x50 <= bootstrap.size(); ++pos)
    {
        if (bootstrap[pos] == 0xC7 && bootstrap[pos + 1] == 0x45 && bootstrap[pos + 7] == 0xC7 &&
            bootstrap[pos + 8] == 0x45 && bootstrap[pos + 14] == 0x0F &&
            bootstrap[pos + 15] == 0x45 && bootstrap[pos + 16] == 0xF0 &&
            bootstrap[pos + 9] == static_cast<uint8_t>(bootstrap[pos + 2] + 4) &&
            HasUniqueKdfUse(bootstrap.data() + pos + 17, 0x50 - 17))
        {
            uint8_t raw[8];
            std::memcpy(raw, bootstrap.data() + pos + 3, 4);
            std::memcpy(raw + 4, bootstrap.data() + pos + 10, 4);
            insertNonZero(raw);
        }
    }

    seeds.insert(kDefaultArchiveSeed);
    return std::vector<std::array<uint8_t, 8>>(seeds.begin(), seeds.end());
}

bool ValidateWarningItem(const uint8_t* p, size_t len)
{
    if (len == 0)
        return false;
    for (size_t i = 0; i < len; ++i)
    {
        if (p[i] >= 0x80)
            return false;
    }
    std::string s(reinterpret_cast<const char*>(p), len);
    return StartsWith(s, "Warning!") && s.find("author") != std::string::npos;
}

bool ValidateUniqueItem(const uint8_t* p, size_t len)
{
    std::string s;
    if (!DecodeUtf16LeStrict(p, len, s))
        return false;
    return s.size() >= 2 && s.front() == '{' && s.back() == '}';
}

bool ParseBresStorageKey(const std::string& raw, std::string& outKey)
{
    std::string s = raw;
    while (!s.empty() && s.back() == '\0')
        s.pop_back();
    const std::string prefix = "bres://./";
    if (!StartsWith(s, prefix) || s.size() <= prefix.size() + 1 || s.back() != '/')
        return false;
    std::string inner = s.substr(prefix.size(), s.size() - prefix.size() - 1);
    if (inner.empty() || inner.find('/') != std::string::npos ||
        inner.find('\\') != std::string::npos || inner.find('\0') != std::string::npos)
        return false;
    outKey = std::move(inner);
    return true;
}

std::vector<std::string> CollectBootstrapPrefixCandidates(const std::vector<std::string>& constants)
{
    std::set<std::string> uniq;
    for (const auto& raw : constants)
    {
        std::string s = TrimAscii(raw);
        if (s.size() < 4 || s.size() > 1024 || StartsWith(s, "bres://"))
            continue;
        bool hasCtrl = false;
        for (unsigned char ch : s)
        {
            if (ch < 0x20 || ch == 0x7F)
            {
                hasCtrl = true;
                break;
            }
        }
        if (!hasCtrl)
            uniq.insert(std::move(s));
    }
    std::vector<std::string> out(uniq.begin(), uniq.end());
    auto rank = [](const std::string& s)
    {
        std::string lower = ToLowerAscii(s);
        bool noRights = lower.find("rights reserved") == std::string::npos;
        bool noCopyright =
            lower.find("copyright") == std::string::npos && lower.find("(c)") == std::string::npos;
        bool noAll = lower.find("all") == std::string::npos;
        return std::make_tuple(noRights, noCopyright, noAll, s.size(), s);
    };
    std::sort(out.begin(), out.end(),
              [&](const std::string& a, const std::string& b) { return rank(a) < rank(b); });
    return out;
}

int ParseHexDigit(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F')
        return ch - 'A' + 10;
    return -1;
}

bool TryReadCfHexEscape(const std::string& val, size_t xPos, uint16_t& outUnit, size_t& outNextPos)
{
    if (xPos >= val.size() || (val[xPos] != 'x' && val[xPos] != 'X'))
        return false;
    size_t j = xPos + 1;
    uint32_t code = 0;
    int digits = 0;
    while (j < val.size() && digits < 4)
    {
        int d = ParseHexDigit(val[j]);
        if (d < 0)
            break;
        code = (code << 4) | static_cast<uint32_t>(d);
        ++j;
        ++digits;
    }
    if (digits == 0)
        return false;
    outUnit = static_cast<uint16_t>(code);
    outNextPos = j;
    return true;
}

std::string UnescapeCfQuotedValue(const std::string& val)
{
    std::string out;
    out.reserve(val.size());
    for (size_t i = 0; i < val.size(); ++i)
    {
        if (val[i] != '\\')
        {
            out.push_back(val[i]);
            continue;
        }
        if (i + 1 >= val.size())
        {
            out.push_back('\\');
            break;
        }
        char next = val[i + 1];
        switch (next)
        {
        case '\\':
            out.push_back('\\');
            ++i;
            break;
        case '"':
            out.push_back('"');
            ++i;
            break;
        case '\'':
            out.push_back('\'');
            ++i;
            break;
        case 'n':
            out.push_back('\n');
            ++i;
            break;
        case 'r':
            out.push_back('\r');
            ++i;
            break;
        case 't':
            out.push_back('\t');
            ++i;
            break;
        case 'x':
        case 'X':
        {
            uint16_t w = 0;
            size_t nextPos = i;
            if (!TryReadCfHexEscape(val, i + 1, w, nextPos))
            {
                out.push_back('\\');
                out.push_back(next);
                ++i;
                break;
            }
            if (w == 0)
            {
                i = nextPos - 1;
                break;
            }
            if (w >= 0xD800u && w <= 0xDBFFu)
            {
                if (nextPos + 1 < val.size() && val[nextPos] == '\\')
                {
                    uint16_t w2 = 0;
                    size_t nextPos2 = nextPos;
                    if (TryReadCfHexEscape(val, nextPos + 1, w2, nextPos2) && w2 >= 0xDC00u &&
                        w2 <= 0xDFFFu)
                    {
                        std::u16string pair{static_cast<char16_t>(w), static_cast<char16_t>(w2)};
                        out += Utf16ToUtf8(pair);
                        i = nextPos2 - 1;
                        break;
                    }
                }
                out += "\xEF\xBF\xBD";
                i = nextPos - 1;
                break;
            }
            if (w >= 0xDC00u && w <= 0xDFFFu)
            {
                out += "\xEF\xBF\xBD";
                i = nextPos - 1;
                break;
            }
            std::u16string single{static_cast<char16_t>(w)};
            out += Utf16ToUtf8(single);
            i = nextPos - 1;
            break;
        }
        default:
            out.push_back('\\');
            out.push_back(next);
            ++i;
            break;
        }
    }
    return out;
}

void ParseConfigLine(const std::string& rawLine, std::vector<PeOptionPair>& out)
{
    std::string line = TrimAscii(rawLine);
    if (line.empty() || line[0] == ';' || line[0] == '#')
        return;
    while (!line.empty() && line[0] == '-')
        line.erase(line.begin());
    size_t eq = line.find('=');
    if (eq == std::string::npos)
        return;
    std::string key = ToLowerAscii(TrimAscii(line.substr(0, eq)));
    std::string val = TrimAscii(line.substr(eq + 1));
    if (key.empty())
        return;
    if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                            (val.front() == '\'' && val.back() == '\'')))
    {
        val = UnescapeCfQuotedValue(val.substr(1, val.size() - 2));
    }
    out.push_back(PeOptionPair{std::move(key), std::move(val)});
}

} // namespace

// ============================================================================
// UTF-8 / UTF-16 helpers
// ============================================================================
std::u16string Utf8ToUtf16(const std::string& s)
{
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size())
    {
        uint32_t cp = 0;
        uint8_t c0 = static_cast<uint8_t>(s[i]);
        if (c0 < 0x80)
        {
            cp = c0;
            i += 1;
        }
        else if ((c0 & 0xE0) == 0xC0 && i + 1 < s.size())
        {
            cp = ((c0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
            i += 2;
        }
        else if ((c0 & 0xF0) == 0xE0 && i + 2 < s.size())
        {
            cp = ((c0 & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
            i += 3;
        }
        else if ((c0 & 0xF8) == 0xF0 && i + 3 < s.size())
        {
            cp = ((c0 & 0x07u) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6) |
                 (static_cast<uint8_t>(s[i + 3]) & 0x3Fu);
            i += 4;
        }
        else
        {
            cp = 0xFFFDu;
            i += 1;
        }
        if (cp <= 0xFFFFu)
        {
            out.push_back(static_cast<char16_t>(cp));
        }
        else if (cp <= 0x10FFFFu)
        {
            cp -= 0x10000u;
            out.push_back(static_cast<char16_t>(0xD800u + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00u + (cp & 0x3FFu)));
        }
        else
        {
            out.push_back(static_cast<char16_t>(0xFFFDu));
        }
    }
    return out;
}

std::string Utf16ToUtf8(const std::u16string& s)
{
    std::string out;
    out.reserve(s.size());
    auto emit = [&](uint32_t cp)
    {
        if (cp < 0x80)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp < 0x800)
        {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else if (cp < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    };
    for (size_t i = 0; i < s.size(); ++i)
    {
        uint32_t w = static_cast<uint16_t>(s[i]);
        if (w >= 0xD800u && w <= 0xDBFFu && i + 1 < s.size())
        {
            uint32_t w2 = static_cast<uint16_t>(s[i + 1]);
            if (w2 >= 0xDC00u && w2 <= 0xDFFFu)
            {
                emit(0x10000u + (((w - 0xD800u) << 10) | (w2 - 0xDC00u)));
                ++i;
                continue;
            }
        }
        emit(w);
    }
    return out;
}

Bytes Utf16LeBytes(const std::u16string& s)
{
    Bytes out;
    out.reserve(s.size() * 2);
    for (char16_t ch : s)
    {
        uint16_t w = static_cast<uint16_t>(ch);
        out.push_back(static_cast<uint8_t>(w & 0xFFu));
        out.push_back(static_cast<uint8_t>(w >> 8));
    }
    return out;
}

bool DecodeUtf16LeStrict(const uint8_t* data, size_t len, std::string& out)
{
    if ((len & 1u) != 0)
        return false;
    std::u16string u16;
    size_t count = len / 2;
    u16.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
        uint16_t w = ReadLe16(data + i * 2);
        if (w >= 0xD800u && w <= 0xDBFFu)
        {
            if (i + 1 >= count)
                return false;
            uint16_t w2 = ReadLe16(data + (i + 1) * 2);
            if (w2 < 0xDC00u || w2 > 0xDFFFu)
                return false;
            u16.push_back(static_cast<char16_t>(w));
            u16.push_back(static_cast<char16_t>(w2));
            ++i;
        }
        else if (w >= 0xDC00u && w <= 0xDFFFu)
        {
            return false;
        }
        else
        {
            u16.push_back(static_cast<char16_t>(w));
        }
    }
    while (!u16.empty() && u16.back() == 0)
        u16.pop_back();
    out = Utf16ToUtf8(u16);
    return true;
}

// ============================================================================
// Public PE helpers & SteamStub 3.1 normalizer
// ============================================================================
PeInfo InspectPeBytes(const uint8_t* data, size_t size)
{
    PeInfo info;
    PeLayout pe;
    if (!ParsePeLayout(data, size, pe))
        return info;
    info.valid = true;
    info.machine = pe.machine;
    info.peOffset = pe.peOffset;
    if (pe.machine == kPeMachineAmd64 || pe.machine == kPeMachineArm64 || pe.magic == kPe64Magic)
        info.exeBits = 64;
    else
        info.exeBits = 32;
    info.hasResources = (pe.resourceDirRva != 0 && pe.resourceDirSize != 0);
    return info;
}

std::vector<PeOptionPair> ParseConfigOptionBytes(const uint8_t* data, size_t size)
{
    std::vector<PeOptionPair> out;
    if (!data || size == 0)
        return out;

    std::string text;
    if (size >= 2 && data[0] == 0xFF && data[1] == 0xFE)
    {
        size_t evenLen = (size - 2) & ~size_t{1};
        std::u16string u16;
        u16.reserve(evenLen / 2);
        for (size_t i = 0; i < evenLen; i += 2)
            u16.push_back(static_cast<char16_t>(ReadLe16(data + 2 + i)));
        text = Utf16ToUtf8(u16);
    }
    else if (size >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
    {
        text.assign(reinterpret_cast<const char*>(data + 3), size - 3);
    }
    else
    {
        // Heuristic for UTF-16LE without BOM (Kirikiri TEXT/139 & XOPT often omit BOM).
        size_t check = std::min<size_t>(size, 128);
        size_t zeroOdd = 0;
        size_t pairs = check / 2;
        for (size_t i = 0; i < pairs; ++i)
        {
            if (data[i * 2 + 1] == 0)
                ++zeroOdd;
        }
        if ((size & 1u) == 0 && pairs >= 2 && zeroOdd * 2 >= pairs)
        {
            std::u16string u16;
            u16.reserve(size / 2);
            for (size_t i = 0; i < size; i += 2)
                u16.push_back(static_cast<char16_t>(ReadLe16(data + i)));
            text = Utf16ToUtf8(u16);
        }
        else
        {
            text.assign(reinterpret_cast<const char*>(data), size);
        }
    }

    size_t pos = 0;
    while (pos < text.size())
    {
        size_t end = text.find_first_of("\r\n\0", pos, 3);
        if (end == std::string::npos)
            end = text.size();
        ParseConfigLine(text.substr(pos, end - pos), out);
        pos = end + 1;
    }
    return out;
}

std::vector<PeOptionPair> ExtractPeEmbeddedOptions(const uint8_t* data, size_t size)
{
    std::vector<PeOptionPair> out;
    if (!data || size < 0x100)
        return out;

    PeLayout pe;
    if (ParsePeLayout(data, size, pe))
    {
        ResKey textType{true, 0, "TEXT"};
        ResKey res139{false, 139, ""};
        const uint8_t* ptr = nullptr;
        size_t len = 0;
        if (FindPeResource(pe, data, size, textType, res139, ptr, len))
        {
            auto parsed = ParseConfigOptionBytes(ptr, len);
            out.insert(out.end(), parsed.begin(), parsed.end());
        }
    }

    // Kirikiri XOPT_EMBED_AREA_ embedded option block (16-byte marker).
    static const char kXoptArea[] = "XOPT_EMBED_AREA_";
    const uint8_t* needle = reinterpret_cast<const uint8_t*>(kXoptArea);
    auto it = std::search(data, data + size, needle, needle + 16);
    if (it != data + size)
    {
        size_t off = static_cast<size_t>(it - data) + 16;
        if (off < size)
        {
            size_t avail = std::min<size_t>(size - off, 64 * 1024);
            size_t end = avail;
            const bool likelyUtf16Le = (avail >= 2 && data[off + 1] == 0);
            if (likelyUtf16Le)
            {
                for (size_t i = 0; i + 1 < avail; i += 2)
                {
                    if (data[off + i] == 0 && data[off + i + 1] == 0)
                    {
                        end = i;
                        break;
                    }
                }
                end &= ~size_t{1};
            }
            else
            {
                for (size_t i = 0; i + 1 < avail; ++i)
                {
                    if (data[off + i] == 0 && data[off + i + 1] == 0)
                    {
                        end = i;
                        break;
                    }
                }
            }
            if (end > 0)
            {
                auto parsed = ParseConfigOptionBytes(data + off, end);
                out.insert(out.end(), parsed.begin(), parsed.end());
            }
        }
    }
    return out;
}

bool NormalizeSteamStub31X86(const Bytes& input, Bytes& output)
{
    output.clear();
    PeLayout pe;
    if (!ParsePeLayout(input.data(), input.size(), pe) || pe.machine != kPeMachineI386 ||
        pe.magic != kPe32Magic)
        return false;

    const PeSection* bind = nullptr;
    for (const auto& s : pe.sections)
    {
        if (EqualsIgnoreCaseAscii(s.name, ".bind"))
        {
            bind = &s;
            break;
        }
    }
    if (!bind)
        return false;

    size_t bindStart = bind->rawOffset;
    size_t bindLen = bind->rawSize;
    size_t bindEnd = 0;
    if (!CheckedAdd(bindStart, bindLen, bindEnd) || bindEnd > input.size() ||
        bindLen < kSteamStub31HeaderSize)
        return false;

    if (!ContainsBytes(input.data() + bindStart, bindLen, kSteamStubV3Entry,
                       sizeof(kSteamStubV3Entry)))
        return false;
    if (SteamStub31HeaderSizeFromBind(input.data() + bindStart, bindLen) != kSteamStub31HeaderSize)
        return false;

    size_t entryOff = 0;
    if (!RvaToFileOffset(pe, pe.entryRva, input.size(), entryOff) ||
        entryOff < kSteamStub31HeaderSize)
        return false;
    size_t hdrOff = entryOff - kSteamStub31HeaderSize;
    if (hdrOff < bindStart || hdrOff + kSteamStub31HeaderSize > bindEnd)
        return false;

    uint8_t decoded[kSteamStub31HeaderSize];
    std::memcpy(decoded, input.data() + hdrOff, kSteamStub31HeaderSize);
    uint32_t xorKey = ReadLe32(decoded);
    for (size_t off = 4; off < kSteamStub31HeaderSize; off += 4)
    {
        uint32_t enc = ReadLe32(decoded + off);
        WriteLe32(decoded + off, enc ^ xorKey);
        xorKey = enc;
    }
    if (ReadLe32(decoded + 4) != kSteamStub31Signature)
        return false;

    uint64_t imageBase = ReadLe64(decoded + 0x08);
    uint64_t entryAddr = ReadLe64(decoded + 0x10);
    uint32_t bindSecOff = ReadLe32(decoded + 0x18);
    uint64_t oep64 = ReadLe64(decoded + 0x20);
    uint32_t flags = ReadLe32(decoded + 0x3C);
    uint32_t bindVSize = ReadLe32(decoded + 0x40);
    uint64_t codeRva64 = ReadLe64(decoded + 0x48);
    uint64_t codeSize64 = ReadLe64(decoded + 0x50);
    const uint8_t* aesKey = decoded + 0x58;
    const uint8_t* aesIv = decoded + 0x78;
    const uint8_t* stolen = decoded + 0x88;

    if (flags != 0 || imageBase != pe.imageBase || entryAddr != pe.entryRva)
        return false;
    if (pe.entryRva != bind->virtualAddress + bindSecOff)
        return false;
    if (bindVSize == 0 ||
        static_cast<uint64_t>(bindVSize) >
            static_cast<uint64_t>(std::max(bind->virtualSize, bind->rawSize)) + 0x1000ULL)
        return false;
    if (oep64 > 0xFFFFFFFFULL || codeRva64 > 0xFFFFFFFFULL || codeSize64 == 0 ||
        codeSize64 > input.size())
        return false;

    uint32_t oep = static_cast<uint32_t>(oep64);
    uint32_t codeRva = static_cast<uint32_t>(codeRva64);
    size_t codeSize = static_cast<size_t>(codeSize64);

    bool oepExec = false;
    for (const auto& s : pe.sections)
    {
        if (s.IsExecutable() && s.ContainsRva(oep))
            oepExec = true;
    }
    if (!oepExec)
        return false;

    const PeSection* codeSec = nullptr;
    for (const auto& s : pe.sections)
    {
        if (s.ContainsRva(codeRva))
        {
            codeSec = &s;
            break;
        }
    }
    if (!codeSec || !codeSec->IsExecutable())
        return false;
    uint32_t delta = codeRva - codeSec->virtualAddress;
    if (static_cast<uint64_t>(delta) + codeSize > codeSec->rawSize)
        return false;
    size_t codeOff = 0;
    size_t codeEnd = 0;
    if (!CheckedAdd(codeSec->rawOffset, delta, codeOff) || !CheckedAdd(codeOff, codeSize, codeEnd) ||
        codeEnd > input.size())
        return false;
    size_t ctSize = 0;
    if (!CheckedAdd(size_t{16}, codeSize, ctSize) || (ctSize % 16) != 0)
        return false;
    Bytes ct(ctSize);
    std::memcpy(ct.data(), stolen, 16);
    std::memcpy(ct.data() + 16, input.data() + codeOff, codeSize);
    if (!Aes256CbcDecryptInPlace(ct.data(), ct.size(), aesKey, aesIv))
        return false;

    output = input;
    std::memcpy(output.data() + codeOff, ct.data(), codeSize);
    WriteLe32(output.data() + pe.optionalOffset + 16, oep);
    WriteLe32(output.data() + pe.optionalOffset + 64, 0);
    return true;
}

// ============================================================================
// Cryptographic primitives
// ============================================================================
static void KeccakF1600(uint64_t a[25])
{
    static const uint64_t kRc[24] = {
        0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
        0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
        0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
        0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
        0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
        0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
    };
    static const unsigned kRot[25] = {
        0,  1,  62, 28, 27, 36, 44, 6,  55, 20, 3,  10, 43,
        25, 39, 41, 45, 15, 21, 8,  18, 2,  61, 56, 14,
    };
    for (int round = 0; round < 24; ++round)
    {
        uint64_t c[5];
        for (int x = 0; x < 5; ++x)
            c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
        uint64_t d[5];
        for (int x = 0; x < 5; ++x)
            d[x] = c[(x + 4) % 5] ^ RotL64(c[(x + 1) % 5], 1);
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 5; ++x)
                a[x + 5 * y] ^= d[x];
        uint64_t b[25];
        for (int y = 0; y < 5; ++y)
        {
            for (int x = 0; x < 5; ++x)
            {
                int nx = y;
                int ny = (2 * x + 3 * y) % 5;
                unsigned r = kRot[x + 5 * y];
                b[nx + 5 * ny] = (r == 0) ? a[x + 5 * y] : RotL64(a[x + 5 * y], r);
            }
        }
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 5; ++x)
                a[x + 5 * y] = b[x + 5 * y] ^ ((~b[(x + 1) % 5 + 5 * y]) & b[(x + 2) % 5 + 5 * y]);
        a[0] ^= kRc[round];
    }
}

void KeccakSponge(size_t rate,
                  uint8_t domain,
                  const uint8_t* input,
                  size_t inputLen,
                  uint8_t* output,
                  size_t outputLen)
{
    if (rate == 0 || rate > 200)
        return;
    uint64_t state[25] = {};
    size_t pos = 0;
    size_t off = 0;
    while (off < inputLen)
    {
        size_t take = std::min(rate - pos, inputLen - off);
        for (size_t i = 0; i < take; ++i)
        {
            size_t p = pos + i;
            state[p / 8] ^= static_cast<uint64_t>(input[off + i]) << (8 * (p % 8));
        }
        pos += take;
        off += take;
        if (pos == rate)
        {
            KeccakF1600(state);
            pos = 0;
        }
    }
    state[pos / 8] ^= static_cast<uint64_t>(domain) << (8 * (pos % 8));
    size_t last = rate - 1;
    state[last / 8] ^= uint64_t{0x80} << (8 * (last % 8));
    KeccakF1600(state);

    size_t outOff = 0;
    while (outOff < outputLen)
    {
        size_t take = std::min(rate, outputLen - outOff);
        for (size_t i = 0; i < take; ++i)
            output[outOff + i] = static_cast<uint8_t>(state[i / 8] >> (8 * (i % 8)));
        outOff += take;
        if (outOff < outputLen)
            KeccakF1600(state);
    }
}

void Sha3_384(const uint8_t* input, size_t inputLen, uint8_t out[48])
{
    KeccakSponge(104, 0x06, input, inputLen, out, 48);
}

void Blake2sVar(const uint8_t* input, size_t inputLen, uint8_t* output, size_t outputLen)
{
    if (outputLen == 0 || outputLen > 32)
        return;
    uint32_t h[8];
    std::memcpy(h, kBlake2sIv, sizeof(h));
    h[0] ^= 0x01010000u ^ static_cast<uint32_t>(outputLen);

    uint64_t t = 0;
    size_t off = 0;
    while (inputLen - off > 64)
    {
        t += 64;
        Blake2sCompress(h, input + off, t, false);
        off += 64;
    }
    uint8_t lastBlock[64] = {};
    size_t rem = inputLen - off;
    if (rem > 0)
        std::memcpy(lastBlock, input + off, rem);
    t += rem;
    Blake2sCompress(h, lastBlock, t, true);

    uint8_t raw[32];
    for (int i = 0; i < 8; ++i)
        WriteLe32(raw + i * 4, h[i]);
    std::memcpy(output, raw, outputLen);
}

void Blake2bVar(const uint8_t* input, size_t inputLen, uint8_t* output, size_t outputLen)
{
    if (outputLen == 0 || outputLen > 64)
        return;
    uint64_t h[8];
    std::memcpy(h, kBlake2bIv, sizeof(h));
    h[0] ^= 0x01010000ULL ^ static_cast<uint64_t>(outputLen);

    uint64_t t = 0;
    size_t off = 0;
    while (inputLen - off > 128)
    {
        t += 128;
        Blake2bCompress(h, input + off, t, false);
        off += 128;
    }
    uint8_t lastBlock[128] = {};
    size_t rem = inputLen - off;
    if (rem > 0)
        std::memcpy(lastBlock, input + off, rem);
    t += rem;
    Blake2bCompress(h, lastBlock, t, true);

    uint8_t raw[64];
    for (int i = 0; i < 8; ++i)
        WriteLe64(raw + i * 8, h[i]);
    std::memcpy(output, raw, outputLen);
}

void Argon2iV13(const uint8_t* password,
                size_t passwordLen,
                const uint8_t* salt,
                size_t saltLen,
                uint32_t mCostKiB,
                uint32_t tCost,
                uint32_t lanes,
                uint8_t* output,
                size_t outputLen)
{
    if (lanes == 0 || tCost == 0 || outputLen < 4)
        return;
    uint32_t minBlocks = 8u * lanes;
    uint32_t memBlocks = std::max(mCostKiB, minBlocks);
    uint32_t segLen = memBlocks / (lanes * 4u);
    uint32_t laneLen = segLen * 4u;
    memBlocks = laneLen * lanes;

    auto appendU32 = [](Bytes& buf, uint32_t v)
    {
        uint8_t b[4];
        WriteLe32(b, v);
        buf.insert(buf.end(), b, b + 4);
    };
    auto appendBytes = [&](Bytes& buf, const uint8_t* p, size_t n)
    {
        appendU32(buf, static_cast<uint32_t>(n));
        if (n > 0)
            buf.insert(buf.end(), p, p + n);
    };

    Bytes h0In;
    appendU32(h0In, lanes);
    appendU32(h0In, static_cast<uint32_t>(outputLen));
    appendU32(h0In, mCostKiB);
    appendU32(h0In, tCost);
    appendU32(h0In, 0x13u); // version 1.3
    appendU32(h0In, 1u);    // Argon2i
    appendBytes(h0In, password, passwordLen);
    appendBytes(h0In, salt, saltLen);
    appendU32(h0In, 0u); // secret len
    appendU32(h0In, 0u); // associated data len

    uint8_t h0[64];
    Blake2bVar(h0In.data(), h0In.size(), h0, 64);

    std::vector<ArgonBlock> mem(memBlocks);
    for (uint32_t lane = 0; lane < lanes; ++lane)
    {
        for (uint32_t col = 0; col < 2; ++col)
        {
            uint8_t seed[72];
            std::memcpy(seed, h0, 64);
            WriteLe32(seed + 64, col);
            WriteLe32(seed + 68, lane);
            uint8_t rawBlock[1024];
            ArgonHPrime(seed, sizeof(seed), rawBlock, sizeof(rawBlock));
            ArgonBlock& blk = mem[lane * laneLen + col];
            for (int i = 0; i < 128; ++i)
                blk.v[i] = ReadLe64(rawBlock + i * 8);
        }
    }

    for (uint32_t pass = 0; pass < tCost; ++pass)
    {
        for (uint32_t slice = 0; slice < 4; ++slice)
        {
            for (uint32_t lane = 0; lane < lanes; ++lane)
            {
                uint32_t startIdx = (pass == 0 && slice == 0) ? 2u : 0u;
                uint32_t addrCounter = 0;
                ArgonBlock addrBlock;
                for (uint32_t idx = startIdx; idx < segLen; ++idx)
                {
                    if ((idx % 128u) == 0 || (pass == 0 && slice == 0 && idx == 2))
                    {
                        ++addrCounter;
                        ArgonGenAddresses(pass, lane, slice, memBlocks, tCost, addrCounter,
                                          addrBlock);
                    }
                    uint64_t pr = addrBlock.v[idx % 128u];
                    uint32_t j1 = static_cast<uint32_t>(pr & 0xFFFFFFFFULL);
                    uint32_t j2 = static_cast<uint32_t>(pr >> 32);

                    uint32_t refLane = (pass == 0 && slice == 0) ? lane : (j2 % lanes);
                    uint32_t refIdx = ArgonIndexAlpha(pass, slice, laneLen, segLen, idx, j1,
                                                      refLane == lane);

                    uint32_t curOffset = lane * laneLen + slice * segLen + idx;
                    uint32_t prevOffset = (slice == 0 && idx == 0)
                                              ? (lane * laneLen + laneLen - 1)
                                              : (curOffset - 1);
                    const ArgonBlock& prev = mem[prevOffset];
                    const ArgonBlock& ref = mem[refLane * laneLen + refIdx];
                    ArgonG(prev, ref, mem[curOffset], pass != 0);
                }
            }
        }
    }

    ArgonBlock finalBlock = mem[laneLen - 1];
    for (uint32_t lane = 1; lane < lanes; ++lane)
    {
        const ArgonBlock& last = mem[lane * laneLen + laneLen - 1];
        for (int i = 0; i < 128; ++i)
            finalBlock.v[i] ^= last.v[i];
    }
    uint8_t finalBytes[1024];
    for (int i = 0; i < 128; ++i)
        WriteLe64(finalBytes + i * 8, finalBlock.v[i]);
    ArgonHPrime(finalBytes, sizeof(finalBytes), output, outputLen);
}

Bytes DeriveKeyBlock(const uint8_t* input, size_t inputLen, size_t outSize, uint32_t seed)
{
    if (outSize == 0 || outSize > 32 || (outSize % 4) != 0)
        return {};
    size_t wordCount = outSize / 4;
    std::vector<uint32_t> words(wordCount, 0);
    uint32_t state = 0x01000193u * (seed ^ 0x811C9DC5u);
    for (size_t i = 0; i < inputLen; ++i)
    {
        uint32_t v = static_cast<uint32_t>(input[i]) ^ state;
        v ^= v >> 17;
        v *= 0xED5AD4BBu;
        v ^= v >> 11;
        v *= 0xAC4C1B51u;
        v ^= v >> 15;
        v *= 0x31848BABu;
        state = v ^ (v >> 14);
        words[i % wordCount] ^= state;
    }
    Bytes msg;
    msg.reserve(inputLen + outSize);
    if (inputLen > 0)
        msg.insert(msg.end(), input, input + inputLen);
    for (uint32_t w : words)
    {
        uint8_t b[4];
        WriteLe32(b, w);
        msg.insert(msg.end(), b, b + 4);
    }
    Bytes out(outSize);
    Blake2sVar(msg.data(), msg.size(), out.data(), outSize);
    return out;
}

uint64_t SipHash24Zero(const uint8_t* data, size_t len)
{
    uint64_t v0 = 0x736F6D6570736575ULL;
    uint64_t v1 = 0x646F72616E646F6DULL;
    uint64_t v2 = 0x6C7967656E657261ULL;
    uint64_t v3 = 0x7465646279746573ULL;
    auto sipRound = [&]()
    {
        v0 += v1;
        v1 = RotL64(v1, 13) ^ v0;
        v0 = RotL64(v0, 32);
        v2 += v3;
        v3 = RotL64(v3, 16) ^ v2;
        v0 += v3;
        v3 = RotL64(v3, 21) ^ v0;
        v2 += v1;
        v1 = RotL64(v1, 17) ^ v2;
        v2 = RotL64(v2, 32);
    };

    size_t full = (len / 8) * 8;
    for (size_t off = 0; off < full; off += 8)
    {
        uint64_t m = ReadLe64(data + off);
        v3 ^= m;
        sipRound();
        sipRound();
        v0 ^= m;
    }
    uint64_t b = static_cast<uint64_t>(len) << 56;
    for (size_t i = 0; i < len - full; ++i)
        b |= static_cast<uint64_t>(data[full + i]) << (8 * i);
    v3 ^= b;
    sipRound();
    sipRound();
    v0 ^= b;
    v2 ^= 0xFFULL;
    for (int i = 0; i < 4; ++i)
        sipRound();
    return v0 ^ v1 ^ v2 ^ v3;
}

bool XChaCha20Poly1305Decrypt(const uint8_t key[32],
                             const uint8_t nonce[24],
                             const uint8_t* tagAndCiphertext,
                             size_t totalLen,
                             Bytes& plaintext)
{
    plaintext.clear();
    if (!tagAndCiphertext || totalLen < 16)
        return false;
    const uint8_t* tag = tagAndCiphertext;
    const uint8_t* ct = tagAndCiphertext + 16;
    size_t ctLen = totalLen - 16;

    uint8_t subkey[32];
    uint8_t subnonce[12];
    DeriveXChaChaSubkey(key, nonce, subkey, subnonce);

    uint8_t polyBlock[64];
    ChaCha20Block(subkey, 0, subnonce, polyBlock);
    uint8_t computedTag[16];
    ComputeAeadTagEmptyAad(polyBlock, ct, ctLen, computedTag);

    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i)
        diff |= static_cast<uint8_t>(tag[i] ^ computedTag[i]);
    if (diff != 0)
        return false;

    plaintext.resize(ctLen);
    if (ctLen > 0)
        ChaCha20Xor(subkey, subnonce, 1, ct, plaintext.data(), ctLen);
    return true;
}

bool XChaCha20Poly1305EncryptForTest(const uint8_t key[32],
                                    const uint8_t nonce[24],
                                    const uint8_t* plaintext,
                                    size_t len,
                                    Bytes& tagAndCiphertext)
{
    uint8_t subkey[32];
    uint8_t subnonce[12];
    DeriveXChaChaSubkey(key, nonce, subkey, subnonce);

    tagAndCiphertext.resize(16 + len);
    if (len > 0)
        ChaCha20Xor(subkey, subnonce, 1, plaintext, tagAndCiphertext.data() + 16, len);
    uint8_t polyBlock[64];
    ChaCha20Block(subkey, 0, subnonce, polyBlock);
    ComputeAeadTagEmptyAad(polyBlock, tagAndCiphertext.data() + 16, len, tagAndCiphertext.data());
    return true;
}

// ============================================================================
// Bres & Hxv4 derivation
// ============================================================================
Bytes DecryptBresResource(const uint8_t* input,
                          size_t inputLen,
                          const std::string& pathKey,
                          const uint8_t* salt,
                          size_t saltLen)
{
    Bytes hashIn = Utf16LeBytes(Utf8ToUtf16(pathKey));
    if (salt && saltLen > 0)
        hashIn.insert(hashIn.end(), salt, salt + saltLen);
    uint8_t material[48];
    Sha3_384(hashIn.data(), hashIn.size(), material);

    uint32_t qword1Low = ReadLe32(material + 0x28);
    uint32_t qword1High = ReadLe32(material + 0x2C);

    Bytes output(inputLen);
    size_t blocks = (inputLen + 63) / 64;
    for (size_t b = 0; b < blocks; ++b)
    {
        uint32_t init[16] = {
            0x61707865u,
            0x3320646Eu,
            0x79622D32u,
            0x6B206574u,
            ReadLe32(material + 0),
            ReadLe32(material + 4),
            ReadLe32(material + 8),
            ReadLe32(material + 12),
            ReadLe32(material + 16),
            ReadLe32(material + 20),
            ReadLe32(material + 24),
            ReadLe32(material + 28),
            qword1Low ^ static_cast<uint32_t>(b),
            qword1High,
            ReadLe32(material + 0x20),
            ReadLe32(material + 0x24),
        };
        uint32_t work[16];
        std::memcpy(work, init, sizeof(work));
        ChaChaRounds(work, 4); // ChaCha8
        uint8_t stream[64];
        for (int i = 0; i < 16; ++i)
            WriteLe32(stream + i * 4, work[i] + init[i]);
        size_t off = b * 64;
        size_t take = std::min<size_t>(64, inputLen - off);
        for (size_t i = 0; i < take; ++i)
            output[off + i] = input[off + i] ^ stream[i];
    }
    return output;
}

bool DeriveBootstrapShared(const Bytes& params,
                           const std::string& warning,
                           const std::string& prefix,
                           Hxv4SharedDerived& out,
                           std::string* error)
{
    if (!IsValidParams(params.data(), params.size()))
    {
        SetError(error, "invalid Hxv4 PARAMS");
        return false;
    }
    Bytes finalBootstrap = Utf16LeBytes(Utf8ToUtf16(prefix));
    Bytes warnBytes = Utf16LeBytes(Utf8ToUtf16(warning));
    finalBootstrap.insert(finalBootstrap.end(), warnBytes.begin(), warnBytes.end());

    uint8_t salt[16];
    KeccakSponge(0x90, 0x06, params.data(), params.size(), salt, 16);
    Argon2iV13(finalBootstrap.data(), finalBootstrap.size(), salt, 16, 8, 3, 1,
               out.material.data(), out.material.size());

    Bytes keyA = DeriveKeyBlock(finalBootstrap.data(), finalBootstrap.size(), 32, 0);
    Bytes nonce1A = DeriveKeyBlock(params.data(), params.size(), 32, 1);
    if (keyA.size() != 32 || nonce1A.size() != 32)
    {
        SetError(error, "DeriveKeyBlock failed");
        return false;
    }
    for (size_t i = 0; i < 32; ++i)
        out.key[i] = keyA[i] ^ out.material[i];
    for (size_t i = 0; i < 24; ++i)
        out.nonce1[i] = nonce1A[i] ^ out.material[i];
    return true;
}

bool DeriveNonce0(const Bytes& uniqueUtf16le,
                  const std::array<uint8_t, 8>& archiveSeed,
                  std::array<uint8_t, 24>& out)
{
    Bytes unique = DeriveKeyBlock(uniqueUtf16le.data(), uniqueUtf16le.size(), 32, 2);
    uint32_t seed = ReadLe32(archiveSeed.data());
    Bytes modifier = DeriveKeyBlock(archiveSeed.data(), archiveSeed.size(), 32, seed);
    if (unique.size() != 32 || modifier.size() != 32)
        return false;
    for (size_t i = 0; i < 24; ++i)
        out[i] = unique[i] ^ modifier[i];
    return true;
}

bool DeriveFilterManager(const Bytes& params,
                         const std::array<uint8_t, 64>& material,
                         const std::array<uint8_t, 24>& nonce0,
                         DripFilterManager& out,
                         std::string* error)
{
    if (!IsValidParams(params.data(), params.size()))
    {
        SetError(error, "invalid Hxv4 PARAMS for FilterManager");
        return false;
    }
    Bytes shake(0x2000);
    KeccakSponge(136, 0x1F, material.data(), material.size(), shake.data(), shake.size());
    uint8_t mode = static_cast<uint8_t>((params[17] & 1u) + 1u);
    std::array<uint32_t, 1024> table{};
    for (size_t i = 0; i < 1024; ++i)
    {
        size_t at = i * 4;
        uint8_t b[4];
        for (int k = 0; k < 4; ++k)
            b[k] = static_cast<uint8_t>(shake[at + k] ^ (mode == 2 ? shake[0x1000 + at + k] : 0));
        table[i] = ReadLe32(b);
    }
    if (!out.InitFromParamsAndTable(params.data(), params.size(), table, error))
        return false;
    out.SetHolderWords(ReadLe32(nonce0.data()), ReadLe32(nonce0.data() + 4));
    return true;
}

// ============================================================================
// DripFilterManager & Hxv4StreamFilterState
// ============================================================================
void Hxv4StreamFilterState::Apply(uint64_t logicalOffset, uint8_t* data, size_t size) const
{
    if (!valid || !data || size == 0)
        return;
    uint64_t end = (size > std::numeric_limits<uint64_t>::max() - logicalOffset)
                       ? std::numeric_limits<uint64_t>::max()
                       : (logicalOffset + size);

    uint64_t pStart = std::min<uint64_t>(logicalOffset, 16);
    uint64_t pEnd = std::min<uint64_t>(end, 16);
    for (uint64_t pos = pStart; pos < pEnd; ++pos)
        data[static_cast<size_t>(pos - logicalOffset)] ^= prefixXor[static_cast<size_t>(pos)];

    auto xorSpan = [&](uint64_t s, uint64_t e, uint8_t key)
    {
        if (key == 0 || s >= e)
            return;
        size_t from = static_cast<size_t>(s - logicalOffset);
        size_t to = static_cast<size_t>(e - logicalOffset);
        for (size_t i = from; i < to; ++i)
            data[i] ^= key;
    };

    if (logicalOffset < split)
        xorSpan(logicalOffset, std::min(end, split), left.xorByte);
    if (end > split)
        xorSpan(std::max(logicalOffset, split), end, right.xorByte);

    ApplyBoundaryCorrections(left, split, true, logicalOffset, end, data);
    ApplyBoundaryCorrections(right, split, false, logicalOffset, end, data);
}

bool DripFilterManager::InitFromParamsAndTable(const uint8_t* params,
                                               size_t paramsLen,
                                               const std::array<uint32_t, 1024>& table,
                                               std::string* error)
{
    valid_ = false;
    lanes_.clear();
    if (!params || !IsValidParams(params, paramsLen))
    {
        SetError(error, "invalid Hxv4 PARAMS");
        return false;
    }
    controlMode_ = static_cast<uint8_t>((params[17] & 1u) + 1u);
    randomType_ = static_cast<uint8_t>(params[17] >> 7);
    if (randomType_ > 1)
    {
        SetError(error, "unsupported Hxv4 PARAMS random type");
        return false;
    }
    mask_ = ReadLe16(params + 18);
    offset_ = ReadLe16(params + 20);
    table_ = table;

    struct Builder
    {
        const uint8_t* params = nullptr;
        DripRng* rng = nullptr;
        size_t codeLen = 0;
        std::vector<VmInstruction>* insns = nullptr;

        bool AddLen(size_t n)
        {
            if (n > 128 - codeLen)
                return false;
            codeLen += n;
            return true;
        }
        void Emit(VmOp op, uint32_t param = 0) { insns->push_back(VmInstruction{param, op}); }
        bool GenLeaf()
        {
            uint8_t choice = static_cast<uint8_t>(rng->NextU32() % 3u);
            if (choice == params[14])
            {
                if (!AddLen(1))
                    return false;
                uint32_t imm = rng->NextU32();
                if (!AddLen(4))
                    return false;
                Emit(VmOp::LoadImmediate, imm);
                return true;
            }
            if (choice == params[15])
            {
                if (!AddLen(2))
                    return false;
                Emit(VmOp::LoadSeed, 0);
                return true;
            }
            if (choice == params[16])
            {
                if (!AddLen(7))
                    return false;
                uint32_t idx = rng->NextU32() & 0x3FFu;
                if (!AddLen(4))
                    return false;
                Emit(VmOp::LoadTableImmediate, idx);
                return true;
            }
            return false;
        }
        bool GenUnary(uint32_t depth)
        {
            if (depth <= 1)
                return GenLeaf();
            bool ok = (rng->NextU32() & 1u) ? GenBinary(depth - 1) : GenUnary(depth - 1);
            if (!ok)
                return false;
            uint8_t choice = static_cast<uint8_t>(rng->NextU32() & 7u);
            if (choice == params[0])
            {
                if (!AddLen(2))
                    return false;
                Emit(VmOp::Not);
            }
            else if (choice == params[1])
            {
                if (!AddLen(2))
                    return false;
                Emit(VmOp::Neg);
            }
            else if (choice == params[2])
            {
                if (!AddLen(1))
                    return false;
                Emit(VmOp::Inc);
            }
            else if (choice == params[3])
            {
                if (!AddLen(1))
                    return false;
                Emit(VmOp::Dec);
            }
            else if (choice == params[4])
            {
                if (!AddLen(21))
                    return false;
                Emit(VmOp::BitShuffle, 0xAAAAAAAAu);
            }
            else if (choice == params[5])
            {
                if (!AddLen(1))
                    return false;
                uint32_t imm = rng->NextU32();
                if (!AddLen(4))
                    return false;
                Emit(VmOp::XorParam, imm);
            }
            else if (choice == params[6])
            {
                bool add = (rng->NextU32() & 1u) != 0;
                if (!AddLen(1))
                    return false;
                uint32_t imm = rng->NextU32();
                if (!AddLen(4))
                    return false;
                Emit(add ? VmOp::AddParam : VmOp::SubParam, imm);
            }
            else if (choice == params[7])
            {
                if (!AddLen(13))
                    return false;
                Emit(VmOp::LoadTableMasked, 1023u);
            }
            else
            {
                return false;
            }
            return true;
        }
        bool GenBinary(uint32_t depth)
        {
            if (depth <= 1)
                return GenLeaf();
            if (!AddLen(1))
                return false;
            Emit(VmOp::EnterBlock);
            bool firstOk = (rng->NextU32() & 1u) ? GenBinary(depth - 1) : GenUnary(depth - 1);
            if (!firstOk)
                return false;
            if (!AddLen(2))
                return false;
            Emit(VmOp::StoreScratch);
            bool secondOk = (rng->NextU32() & 1u) ? GenBinary(depth - 1) : GenUnary(depth - 1);
            if (!secondOk)
                return false;
            uint8_t choice = static_cast<uint8_t>(rng->NextU32() % 6u);
            VmOp op = VmOp::Stop;
            size_t len = 0;
            if (choice == params[8])
            {
                op = VmOp::AddScratch;
                len = 2;
            }
            else if (choice == params[9])
            {
                op = VmOp::SubScratch;
                len = 2;
            }
            else if (choice == params[10])
            {
                op = VmOp::ScratchMinusResult;
                len = 4;
            }
            else if (choice == params[11])
            {
                op = VmOp::MulScratch;
                len = 3;
            }
            else if (choice == params[12])
            {
                op = VmOp::ShlScratch;
                len = 9;
            }
            else if (choice == params[13])
            {
                op = VmOp::ShrScratch;
                len = 9;
            }
            else
            {
                return false;
            }
            if (!AddLen(len) || !AddLen(1))
                return false;
            Emit(op);
            Emit(VmOp::Stop);
            return true;
        }
    };

    lanes_.reserve(128);
    for (uint32_t lane = 0; lane < 128; ++lane)
    {
        DripRng rng = DripRng::ForLane(lane, randomType_);
        bool built = false;
        std::vector<VmInstruction> program;
        for (uint32_t depth = 5; depth >= 1; --depth)
        {
            program.clear();
            Builder b{params, &rng, 0, &program};
            if (!b.AddLen(9))
                continue;
            if (!b.GenBinary(depth))
                continue;
            if (!b.AddLen(6))
                continue;
            b.Emit(VmOp::Stop);
            built = true;
            break;
        }
        if (!built)
        {
            SetError(error, "DripValue lane exceeded 128-byte budget");
            return false;
        }
        lanes_.push_back(std::move(program));
    }
    valid_ = true;
    return true;
}

void DripFilterManager::SetHolderWords(uint32_t holderLow, uint32_t holderHigh)
{
    holderLow_ = holderLow;
    holderHigh_ = holderHigh;
}

uint32_t DripFilterManager::EvalProgram(const std::vector<VmInstruction>& program,
                                        uint32_t seed) const
{
    size_t pc = 0;
    uint32_t scratch = 0;
    uint32_t result = 0;
    ExecuteUntilStop(program, seed, pc, scratch, result);
    return result;
}

void DripFilterManager::ExecuteUntilStop(const std::vector<VmInstruction>& program,
                                         uint32_t seed,
                                         size_t& pc,
                                         uint32_t& scratch,
                                         uint32_t& result) const
{
    while (pc < program.size())
    {
        const VmInstruction ins = program[pc++];
        switch (ins.op)
        {
        case VmOp::AddParam:
            result += ins.param;
            break;
        case VmOp::EnterBlock:
        {
            uint32_t savedScratch = scratch;
            uint32_t nestedResult = result;
            ExecuteUntilStop(program, seed, pc, scratch, nestedResult);
            result = nestedResult;
            scratch = savedScratch;
            break;
        }
        case VmOp::AddScratch:
            result += scratch;
            break;
        case VmOp::MulScratch:
            result *= scratch;
            break;
        case VmOp::ScratchMinusResult:
            result = scratch - result;
            break;
        case VmOp::ShlScratch:
            result <<= (scratch & 0x0Fu);
            break;
        case VmOp::ShrScratch:
            result >>= (scratch & 0x0Fu);
            break;
        case VmOp::SubScratch:
            result -= scratch;
            break;
        case VmOp::BitShuffle:
        {
            uint32_t m = ins.param;
            result = (2u * (result & ~m)) | ((m >> 1) & (result >> 1));
            break;
        }
        case VmOp::LoadImmediate:
            result = ins.param;
            break;
        case VmOp::LoadSeed:
            result = seed;
            break;
        case VmOp::Dec:
            result -= 1u;
            break;
        case VmOp::Inc:
            result += 1u;
            break;
        case VmOp::Neg:
            result = 0u - result;
            break;
        case VmOp::Not:
            result = ~result;
            break;
        case VmOp::LoadTableImmediate:
            result = table_[ins.param & 1023u];
            break;
        case VmOp::LoadTableMasked:
            result = table_[(ins.param & result) & 1023u];
            break;
        case VmOp::SubParam:
            result -= ins.param;
            break;
        case VmOp::StoreScratch:
            scratch = result;
            break;
        case VmOp::XorParam:
            result ^= ins.param;
            break;
        case VmOp::Stop:
            return;
        }
    }
}

uint64_t DripFilterManager::Drip64(uint32_t value) const
{
    if (!valid_)
        return 0;
    size_t lane = value & 0x7Fu;
    uint32_t seed = value >> 7;
    uint32_t lo = EvalProgram(lanes_[lane], seed);
    uint32_t hi = EvalProgram(lanes_[lane], ~seed);
    return (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
}

Hxv4StreamFilterState DripFilterManager::StateForEntry(uint64_t entryKey, bool openFlag) const
{
    Hxv4StreamFilterState st;
    if (!valid_)
        return st;
    uint32_t lo = static_cast<uint32_t>(entryKey & 0xFFFFFFFFULL);
    uint32_t hi = static_cast<uint32_t>(entryKey >> 32);
    if (!openFlag)
    {
        lo ^= holderLow_;
        hi ^= holderHigh_;
    }
    uint64_t key = (static_cast<uint64_t>(hi) << 32) | static_cast<uint64_t>(lo);
    uint64_t leftDrip = Drip64(lo);
    uint64_t rightDrip = Drip64(hi);
    st.split = offset_ + (mask_ & static_cast<uint32_t>(key >> 16));

    uint64_t cursor = ~key;
    for (int i = 0; i < 2; ++i)
    {
        cursor = ~Drip64(static_cast<uint32_t>(cursor));
        WriteBe64(st.prefixXor.data() + i * 8, cursor);
    }
    st.left = BoundaryFromDrip(leftDrip, false);
    st.right = BoundaryFromDrip(rightDrip, false);
    st.valid = true;
    return st;
}

// ============================================================================
// Hxv4 hashes & XP3 fake-name encoding
// ============================================================================
std::array<uint8_t, 8> ComputePathHash(const std::u16string& pathUtf16,
                                       const std::u16string& mediaNameUtf16)
{
    std::u16string combined;
    if (pathUtf16 != u"/")
        combined = pathUtf16;
    combined += mediaNameUtf16;
    Bytes raw = Utf16LeBytes(combined);
    uint64_t val = SipHash24Zero(raw.data(), raw.size());
    std::array<uint8_t, 8> out{};
    // Verified against live Hxv4 Special table (scn.hxv4.json: 94d4a97c61498621 = LE).
    WriteLe64(out.data(), val);
    return out;
}

std::array<uint8_t, 32> ComputeFileHash(const std::u16string& fileUtf16,
                                        const std::u16string& mediaNameUtf16)
{
    std::u16string combined = fileUtf16;
    combined += mediaNameUtf16;
    Bytes raw = Utf16LeBytes(combined);
    std::array<uint8_t, 32> out{};
    Blake2sVar(raw.data(), raw.size(), out.data(), out.size());
    return out;
}

std::u16string MakeFakeNameUtf16(uint64_t id)
{
    std::u16string out;
    do
    {
        out.push_back(static_cast<char16_t>(0x5000u + static_cast<uint16_t>(id & 0x3FFFu)));
        id >>= 14;
    } while (id != 0);
    return out;
}

std::string MakeFakeNameUtf8(uint64_t id)
{
    return Utf16ToUtf8(MakeFakeNameUtf16(id));
}

// ============================================================================
// Hxv4 table parser
// ============================================================================
bool ParseHxv4TablePayload(const uint8_t* blob,
                           size_t blobLen,
                           const uint8_t key[32],
                           const uint8_t nonce[24],
                           std::vector<Hxv4Record>& outRecords,
                           std::string* error)
{
    outRecords.clear();
    if (!blob || blobLen < 21)
    {
        SetError(error, "Hxv4 table blob too short");
        return false;
    }
    Bytes decrypted;
    if (!XChaCha20Poly1305Decrypt(key, nonce, blob, blobLen, decrypted))
    {
        SetError(error, "Hxv4 XChaCha20-Poly1305 auth failed");
        return false;
    }
    if (decrypted.size() <= 4)
    {
        SetError(error, "Hxv4 decrypted payload truncated");
        return false;
    }
    uint32_t expectedLen = ReadLe32(decrypted.data());
    Bytes inflated;
    if (!ZlibInflateExact(decrypted.data() + 4, decrypted.size() - 4, expectedLen, inflated, error))
        return false;

    try
    {
        VariantCursor cur{inflated.data(), inflated.size(), 0};
        HxObj root;
        size_t nodeBudget = 500000;
        if (!ReadHxObject(cur, root, 0, nodeBudget, error))
            return false;
        if (cur.pos != inflated.size())
        {
            SetError(error, "Hxv4 index has trailing bytes");
            return false;
        }
        if (root.kind != HxObj::Kind::Array || (root.arrayVal.size() & 1u) != 0)
        {
            SetError(error, "Hxv4 root object must be even-length array");
            return false;
        }

        for (size_t i = 0; i < root.arrayVal.size(); i += 2)
        {
            const HxObj& phObj = root.arrayVal[i];
            const HxObj& dirObj = root.arrayVal[i + 1];
            if (phObj.kind != HxObj::Kind::Octet || phObj.bytesVal.size() != 8 ||
                dirObj.kind != HxObj::Kind::Array || (dirObj.arrayVal.size() & 1u) != 0)
            {
                SetError(error, "invalid Hxv4 path group");
                return false;
            }
            std::array<uint8_t, 8> pathHash{};
            std::memcpy(pathHash.data(), phObj.bytesVal.data(), 8);

            for (size_t j = 0; j < dirObj.arrayVal.size(); j += 2)
            {
                const HxObj& fnObj = dirObj.arrayVal[j];
                const HxObj& infoObj = dirObj.arrayVal[j + 1];
                if (fnObj.kind != HxObj::Kind::Octet || fnObj.bytesVal.size() != 32 ||
                    infoObj.kind != HxObj::Kind::Array || infoObj.arrayVal.size() != 2 ||
                    infoObj.arrayVal[0].kind != HxObj::Kind::Int ||
                    infoObj.arrayVal[1].kind != HxObj::Kind::Int)
                {
                    SetError(error, "invalid Hxv4 file record");
                    return false;
                }
                if (infoObj.arrayVal[0].intVal < 0)
                {
                    SetError(error, "negative Hxv4 packed locator");
                    return false;
                }
                uint64_t packed = static_cast<uint64_t>(infoObj.arrayVal[0].intVal);
                uint32_t locatorHi = static_cast<uint32_t>(packed >> 32);

                Hxv4Record rec;
                rec.domainHash = pathHash;
                std::memcpy(rec.fileHash.data(), fnObj.bytesVal.data(), 32);
                rec.id = static_cast<uint32_t>(packed & 0xFFFFFFFFULL);
                rec.archiveSlot = static_cast<uint16_t>(locatorHi >> 16);
                rec.filterFlag = static_cast<uint16_t>(locatorHi & 0xFFFFu);
                rec.entryKey = static_cast<uint64_t>(infoObj.arrayVal[1].intVal);
                outRecords.push_back(rec);
            }
        }
    }
    catch (const std::bad_alloc&)
    {
        outRecords.clear();
        SetError(error, "out of memory parsing Hxv4 index");
        return false;
    }
    if (outRecords.empty())
    {
        SetError(error, "Hxv4 index contains no records");
        return false;
    }
    return true;
}

// ============================================================================
// TJS2100 DATA string constant extractor
// ============================================================================
bool ExtractTjs2StringConstants(const uint8_t* data, size_t len, std::vector<std::string>& out)
{
    out.clear();
    if (!data || len < 28 || std::memcmp(data, "TJS2100\0", 8) != 0)
        return false;
    uint32_t declared = ReadLe32(data + 8);
    if (declared != len || std::memcmp(data + 12, "DATA", 4) != 0)
        return false;
    uint32_t dataSize = ReadLe32(data + 16);
    size_t dataEnd = 0;
    if (dataSize < 8 || !CheckedAdd(12, dataSize, dataEnd) || dataEnd > len)
        return false;

    const uint8_t* payload = data + 20;
    size_t payloadLen = dataEnd - 20;
    size_t pos = 0;

    auto readCount = [&](uint32_t& count) -> bool
    {
        size_t end = 0;
        if (!CheckedAdd(pos, 4, end) || end > payloadLen)
            return false;
        count = ReadLe32(payload + pos);
        pos = end;
        return true;
    };
    auto skip = [&](size_t n) -> bool
    {
        size_t end = 0;
        if (!CheckedAdd(pos, n, end) || end > payloadLen)
            return false;
        pos = end;
        return true;
    };
    auto align4 = [&]() -> bool
    {
        size_t aligned = (pos + 3u) & ~size_t{3};
        if (aligned > payloadLen)
            return false;
        pos = aligned;
        return true;
    };

    uint32_t count = 0;
    if (!readCount(count) || !skip(count) || !align4()) // byte pool
        return false;
    if (!readCount(count) || count > payloadLen / 2 || !skip(static_cast<size_t>(count) * 2) ||
        ((count & 1u) && !skip(2))) // short pool
        return false;
    const size_t numWidths[3] = {4, 8, 8};
    for (size_t w : numWidths)
    {
        if (!readCount(count))
            return false;
        if (count > payloadLen / w || !skip(static_cast<size_t>(count) * w))
            return false;
    }
    uint32_t strCount = 0;
    if (!readCount(strCount) || strCount > payloadLen / 4)
        return false;
    out.reserve(std::min<size_t>(strCount, 65536));
    for (uint32_t i = 0; i < strCount; ++i)
    {
        uint32_t sLen = 0;
        if (!readCount(sLen) || sLen > payloadLen / 2)
            return false;
        size_t byteLen = static_cast<size_t>(sLen) * 2;
        if (pos + byteLen > payloadLen)
            return false;
        std::u16string u16;
        u16.reserve(sLen);
        for (uint32_t j = 0; j < sLen; ++j)
            u16.push_back(static_cast<char16_t>(ReadLe16(payload + pos + j * 2)));
        out.push_back(Utf16ToUtf8(u16));
        pos += byteLen;
        if ((sLen & 1u) && !skip(2))
            return false;
    }
    uint32_t octetCount = 0;
    if (!readCount(octetCount))
        return false;
    for (uint32_t i = 0; i < octetCount; ++i)
    {
        uint32_t oLen = 0;
        if (!readCount(oLen) || !skip(oLen) || !align4())
            return false;
    }
    return pos == payloadLen;
}

// ============================================================================
// Full PE bundle extractor
// ============================================================================
namespace
{
bool TryAnalyzePeImage(const uint8_t* image,
                       size_t imageSize,
                       size_t baseOffset,
                       Hxv4ExeBundle& out,
                       std::string* error)
{
    PeLayout pe;
    if (!ParsePeLayout(image, imageSize, pe))
    {
        SetError(error, "invalid PE layout");
        return false;
    }

    const uint8_t* startupEnc = nullptr;
    size_t startupEncLen = 0;
    if (!FindPeResource(pe, image, imageSize, ResKey{false, kRtRcData, ""},
                        ResKey{true, 0, "STARTUP.TJS"}, startupEnc, startupEncLen))
    {
        SetError(error, "RCDATA/STARTUP.TJS missing");
        return false;
    }

    const uint8_t* text127 = nullptr;
    size_t text127Len = 0;
    if (!FindPeResource(pe, image, imageSize, ResKey{true, 0, "TEXT"}, ResKey{false, 127, ""},
                        text127, text127Len))
    {
        SetError(error, "TEXT/127 missing");
        return false;
    }

    std::string startupKey;
    bool keyParsed = false;
    {
        const uint8_t* u16Ptr = text127;
        size_t u16Len = text127Len;
        if (u16Len >= 2 && u16Ptr[0] == 0xFF && u16Ptr[1] == 0xFE)
        {
            u16Ptr += 2;
            u16Len -= 2;
        }
        std::string text127Utf8;
        if (DecodeUtf16LeStrict(u16Ptr, u16Len, text127Utf8))
            keyParsed = ParseBresStorageKey(TrimAscii(text127Utf8), startupKey);
    }
    if (!keyParsed)
    {
        const uint8_t* u8Ptr = text127;
        size_t u8Len = text127Len;
        if (u8Len >= 3 && u8Ptr[0] == 0xEF && u8Ptr[1] == 0xBB && u8Ptr[2] == 0xBF)
        {
            u8Ptr += 3;
            u8Len -= 3;
        }
        std::string text127Ascii(reinterpret_cast<const char*>(u8Ptr), u8Len);
        while (!text127Ascii.empty() && text127Ascii.back() == '\0')
            text127Ascii.pop_back();
        keyParsed = ParseBresStorageKey(TrimAscii(text127Ascii), startupKey);
    }
    if (!keyParsed)
    {
        SetError(error, "TEXT/127 is not a bres://./<key>/ URI");
        return false;
    }

    // Collect salt offset candidates via x86 pattern first.
    std::vector<size_t> saltOffsets;
    for (size_t pos = 0; pos + 0x28 <= imageSize; ++pos)
    {
        const uint8_t* ptrField = MatchResourceSaltPointerField(image + pos, imageSize - pos);
        if (!ptrField)
            continue;
        uint64_t va = ReadLe32(ptrField);
        if (va < pe.imageBase || va - pe.imageBase > 0xFFFFFFFFULL)
            continue;
        uint32_t rva = static_cast<uint32_t>(va - pe.imageBase);
        size_t fileOff = 0;
        if (RvaSlice(pe, image, imageSize, rva, kResourceSaltLen, fileOff))
            saltOffsets.push_back(fileOff);
    }
    std::sort(saltOffsets.begin(), saltOffsets.end());
    saltOffsets.erase(std::unique(saltOffsets.begin(), saltOffsets.end()), saltOffsets.end());

    size_t selectedSaltOff = 0;
    Bytes startupTjs;
    bool saltFound = false;
    for (size_t off : saltOffsets)
    {
        Bytes cand = DecryptBresResource(startupEnc, startupEncLen, startupKey, image + off,
                                         kResourceSaltLen);
        if (cand.size() >= 8 && std::memcmp(cand.data(), "TJS2100\0", 8) == 0)
        {
            selectedSaltOff = off;
            startupTjs = std::move(cand);
            saltFound = true;
            break;
        }
    }

    // Fallback: scan merged non-executable, non-.rsrc data ranges with a global bounded budget.
    if (!saltFound && startupEncLen >= 8)
    {
        std::vector<std::pair<size_t, size_t>> rawRanges;
        for (const auto& sec : pe.sections)
        {
            if (sec.IsExecutable() || sec.rawSize < kResourceSaltLen)
                continue;
            if (sec.name == ".rsrc")
                continue;
            size_t secEnd = 0;
            if (!CheckedAdd(sec.rawOffset, sec.rawSize, secEnd) || secEnd > imageSize)
                continue;
            rawRanges.emplace_back(sec.rawOffset, secEnd);
        }
        std::sort(rawRanges.begin(), rawRanges.end());
        std::vector<std::pair<size_t, size_t>> mergedRanges;
        for (const auto& r : rawRanges)
        {
            if (mergedRanges.empty() || r.first > mergedRanges.back().second)
                mergedRanges.push_back(r);
            else if (r.second > mergedRanges.back().second)
                mergedRanges.back().second = r.second;
        }

        constexpr size_t kMaxFallbackSaltSteps = 32768;
        size_t totalSteps = 0;
        for (const auto& range : mergedRanges)
        {
            for (size_t off = range.first;
                 off + kResourceSaltLen <= range.second && totalSteps < kMaxFallbackSaltSteps;
                 off += 16, ++totalSteps)
            {
                Bytes probe = DecryptBresResource(startupEnc, std::min<size_t>(startupEncLen, 16),
                                                  startupKey, image + off, kResourceSaltLen);
                if (probe.size() >= 8 && std::memcmp(probe.data(), "TJS2100\0", 8) == 0)
                {
                    Bytes full = DecryptBresResource(startupEnc, startupEncLen, startupKey,
                                                     image + off, kResourceSaltLen);
                    std::vector<std::string> check;
                    if (ExtractTjs2StringConstants(full.data(), full.size(), check))
                    {
                        selectedSaltOff = off;
                        startupTjs = std::move(full);
                        saltFound = true;
                        break;
                    }
                }
            }
            if (saltFound || totalSteps >= kMaxFallbackSaltSteps)
                break;
        }
    }

    if (!saltFound)
    {
        SetError(error, "failed to locate bres salt decrypting STARTUP.TJS");
        return false;
    }

    std::vector<std::string> constants;
    if (!ExtractTjs2StringConstants(startupTjs.data(), startupTjs.size(), constants))
    {
        SetError(error, "STARTUP.TJS constant pool invalid");
        return false;
    }

    std::set<std::string> bootKeys;
    for (const auto& s : constants)
    {
        const std::string p = "bres://./";
        const std::string suf = "/bootstrap";
        if (StartsWith(s, p) && EndsWith(s, suf) && s.size() > p.size() + suf.size())
        {
            std::string k = s.substr(p.size(), s.size() - p.size() - suf.size());
            if (!k.empty() && k.find('/') == std::string::npos && k.find('\\') == std::string::npos)
                bootKeys.insert(std::move(k));
        }
    }
    if (bootKeys.size() != 1)
    {
        SetError(error, bootKeys.empty() ? "bootstrap bres key missing"
                                         : "bootstrap bres key ambiguous");
        return false;
    }
    std::string bootstrapKey = *bootKeys.begin();

    const uint8_t* bootEnc = nullptr;
    size_t bootEncLen = 0;
    if (!FindPeResource(pe, image, imageSize, ResKey{false, kRtRcData, ""},
                        ResKey{true, 0, "BOOTSTRAP"}, bootEnc, bootEncLen))
    {
        SetError(error, "RCDATA/BOOTSTRAP missing");
        return false;
    }

    Bytes bootPacked = DecryptBresResource(bootEnc, bootEncLen, bootstrapKey,
                                           image + selectedSaltOff, kResourceSaltLen);
    if (bootPacked.size() < 8)
    {
        SetError(error, "BOOTSTRAP payload truncated");
        return false;
    }
    uint32_t packedLen = ReadLe32(bootPacked.data());
    uint32_t unpackedLen = ReadLe32(bootPacked.data() + 4);
    if (packedLen != bootPacked.size() - 8)
    {
        SetError(error, "BOOTSTRAP packed size mismatch");
        return false;
    }
    Bytes bootDll;
    if (!ZlibInflateExact(bootPacked.data() + 8, packedLen, unpackedLen, bootDll, error))
        return false;
    if (bootDll.size() < 2 || bootDll[0] != 'M' || bootDll[1] != 'Z')
    {
        SetError(error, "BOOTSTRAP is not a PE image");
        return false;
    }

    Bytes params;
    if (!FindBootstrapItem(bootDll, "PARAMS", IsValidParams, params))
    {
        SetError(error, "BOOTSTRAP PARAMS missing");
        return false;
    }
    Bytes warningBytes;
    if (!FindBootstrapItem(bootDll, "WARNING", ValidateWarningItem, warningBytes))
    {
        SetError(error, "BOOTSTRAP WARNING missing");
        return false;
    }
    Bytes uniqueUtf16le;
    if (!FindBootstrapItem(bootDll, "UNIQUE", ValidateUniqueItem, uniqueUtf16le))
    {
        SetError(error, "BOOTSTRAP UNIQUE missing");
        return false;
    }
    std::string uniqueUtf8;
    if (!DecodeUtf16LeStrict(uniqueUtf16le.data(), uniqueUtf16le.size(), uniqueUtf8))
    {
        SetError(error, "BOOTSTRAP UNIQUE invalid UTF-16LE");
        return false;
    }

    // Optional PLUGIN resource (kept raw/encrypted or decoded when referenced via bres://).
    Bytes pluginRes;
    const uint8_t* pluginPtr = nullptr;
    size_t pluginLen = 0;
    if (FindPeResource(pe, image, imageSize, ResKey{false, kRtRcData, ""},
                       ResKey{true, 0, "PLUGIN"}, pluginPtr, pluginLen))
    {
        pluginRes.assign(pluginPtr, pluginPtr + pluginLen);
    }

    out = {};
    out.valid = true;
    out.exeBits = (pe.machine == kPeMachineAmd64 || pe.machine == kPeMachineArm64 ||
                   pe.magic == kPe64Magic)
                      ? 64
                      : 32;
    out.peOffset = baseOffset;
    out.startupKey = std::move(startupKey);
    out.bootstrapKey = std::move(bootstrapKey);
    out.startupTjs = std::move(startupTjs);
    out.bootstrapDll = std::move(bootDll);
    out.pluginResource = std::move(pluginRes);
    out.bootstrapPrefixCandidates = CollectBootstrapPrefixCandidates(constants);
    out.params = std::move(params);
    out.warning.assign(reinterpret_cast<const char*>(warningBytes.data()), warningBytes.size());
    out.uniqueUtf8 = std::move(uniqueUtf8);
    out.uniqueUtf16le = std::move(uniqueUtf16le);
    out.archiveSeedCandidates = CollectArchiveSeedCandidates(out.bootstrapDll);
    return true;
}
} // namespace

bool AnalyzeKrkrExeBytes(const Bytes& sourceBytes, Hxv4ExeBundle& out, std::string* error)
{
    out = {};
    Bytes normalized;
    const Bytes* work = &sourceBytes;
    if (NormalizeSteamStub31X86(sourceBytes, normalized))
        work = &normalized;

    struct Candidate
    {
        size_t offset = 0;
        bool hasResources = false;
        size_t markers = 0;
    };
    static const char* kMarkers[] = {
        "tTVPXP3Archive", "tTVPCryptoFilter", "Kirikiri Z", "STARTUP.TJS", "BOOTSTRAP",
        "bres://./",
    };

    std::vector<Candidate> candidates;
    size_t pos = 0;
    while (pos + 0x80 <= work->size() && candidates.size() < 8)
    {
        const uint8_t* ptr = work->data() + pos;
        size_t avail = work->size() - pos;
        const uint8_t mz[2] = {'M', 'Z'};
        const uint8_t* found = std::search(ptr, ptr + avail, mz, mz + 2);
        if (found == ptr + avail)
            break;
        size_t at = static_cast<size_t>(found - work->data());
        PeLayout pe;
        if (ParsePeLayout(work->data() + at, work->size() - at, pe))
        {
            Candidate c;
            c.offset = at;
            c.hasResources = (pe.resourceDirRva != 0 && pe.resourceDirSize != 0);
            for (const char* m : kMarkers)
            {
                if (ContainsBytes(work->data() + at, work->size() - at,
                                  reinterpret_cast<const uint8_t*>(m), std::strlen(m)))
                    ++c.markers;
            }
            candidates.push_back(c);
        }
        pos = at + 2;
    }

    if (candidates.empty())
    {
        SetError(error, "no valid PE image found");
        return false;
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b)
              {
                  return std::make_tuple(!a.hasResources, b.markers, a.offset) <
                         std::make_tuple(!b.hasResources, a.markers, b.offset);
              });

    std::string lastErr;
    for (const auto& c : candidates)
    {
        std::string err;
        if (TryAnalyzePeImage(work->data() + c.offset, work->size() - c.offset, c.offset, out,
                              &err))
            return true;
        if (lastErr.empty())
            lastErr = err;
    }
    SetError(error, lastErr.empty() ? "no PE yielded valid Hxv4 bres resources" : lastErr);
    return false;
}

bool ReadLocalFileBytes(const std::string& path, Bytes& out, size_t maxBytes)
{
    out.clear();
#ifndef _WIN32
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || S_ISDIR(st.st_mode))
    {
        ::close(fd);
        return false;
    }
    if (S_ISREG(st.st_mode) && st.st_size > 0)
    {
        if (static_cast<uint64_t>(st.st_size) > maxBytes)
        {
            ::close(fd);
            return false;
        }
        out.reserve(static_cast<size_t>(st.st_size));
    }
    uint8_t chunk[65536];
    for (;;)
    {
        ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            ::close(fd);
            out.clear();
            return false;
        }
        if (n == 0)
            break;
        const size_t got = static_cast<size_t>(n);
        if (got > maxBytes || out.size() > maxBytes - got)
        {
            ::close(fd);
            out.clear();
            return false;
        }
        out.insert(out.end(), chunk, chunk + got);
    }
    ::close(fd);
    return true;
#else
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs)
        return false;
    std::streamsize sz = ifs.tellg();
    if (sz < 0 || static_cast<size_t>(sz) > maxBytes)
        return false;
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (sz > 0 && !ifs.read(reinterpret_cast<char*>(out.data()), sz))
    {
        out.clear();
        return false;
    }
    return true;
#endif
}

} // namespace krkr::hxv4
