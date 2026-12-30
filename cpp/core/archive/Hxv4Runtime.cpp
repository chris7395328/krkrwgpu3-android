#include "Hxv4Runtime.h"

#include "Hxv4.h"
#include "PlatformFile.h"
#include "TVPDebug.h"
#include "TVPMsg.h"
#include "TVPScript.h"
#include "TVPStorage.h"
#include "XP3Archive.h"
#include "tjsArray.h"

#include <sys/stat.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define HXV4_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "krkrwgpu3-hxv4", __VA_ARGS__)
#define HXV4_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "krkrwgpu3-hxv4", __VA_ARGS__)
#else
#define HXV4_LOGI(...) ((void)0)
#define HXV4_LOGW(...) ((void)0)
#endif

#ifndef TJS_INTF_METHOD
#define TJS_INTF_METHOD
#endif

namespace
{
using krkr::hxv4::Bytes;
using krkr::hxv4::DripFilterManager;
using krkr::hxv4::Hxv4Descriptor;
using krkr::hxv4::Hxv4ExeBundle;
using krkr::hxv4::Hxv4Record;
using krkr::hxv4::Hxv4SharedDerived;
using krkr::hxv4::Hxv4StreamFilterState;

std::string ToLowerAscii(std::string s)
{
    for (char& ch : s)
    {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

std::string NormalizeSlashes(std::string s)
{
    for (char& ch : s)
    {
        if (ch == '\\')
            ch = '/';
    }
    return s;
}

bool EndsWithLower(const std::string& s, const std::string& suf)
{
    if (s.size() < suf.size())
        return false;
    return ToLowerAscii(s.substr(s.size() - suf.size())) == ToLowerAscii(suf);
}

std::string EnsureTrailingSlash(std::string s)
{
    if (!s.empty() && s.back() != '/' && s.back() != '\\')
        s.push_back('/');
    return s;
}

std::string StripTrailingSlash(std::string s)
{
    while (!s.empty() && (s.back() == '/' || s.back() == '\\'))
        s.pop_back();
    return s;
}

bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b)
{
    return ToLowerAscii(a) == ToLowerAscii(b);
}

void Hxv4ImportantLog(const std::string& msg)
{
    TVPAddImportantLog(ttstr(msg.c_str()));
}

bool ReadHxv4Desc(tTJSBinaryStream* st, Hxv4Descriptor& outDesc)
{
    tTVPXP3Hxv4Descriptor raw;
    if (!TVPReadXP3Hxv4Descriptor(st, raw))
        return false;
    outDesc.offset = raw.Offset;
    outDesc.size = raw.Size;
    outDesc.flags = raw.Flags;
    return true;
}

struct ParsedArchive
{
    ttstr resolvedNormPath;
    std::string resolvedLocalPath;
    Hxv4Descriptor desc;
    std::vector<Hxv4Record> records;
};

struct XP3ArchiveReleaser
{
    void operator()(tTVPXP3Archive* p) const
    {
        if (p)
            p->Release();
    }
};

struct MountedDomain
{
    ttstr archiveNormPath;
    std::unique_ptr<tTVPXP3Archive, XP3ArchiveReleaser> xp3;
    std::unordered_map<std::string, tjs_uint> fakeNameToIdx;
    std::vector<Hxv4Record> records;
    Hxv4Descriptor desc;
    bool openFlagResolved = false;
    bool effectiveOpenFlag = false;
    bool rawPassthrough = false;
    bool useRecordFlagBit0 = false;
};

struct DomainKey
{
    std::array<uint8_t, 8> pathHash{};
    std::array<uint8_t, 32> fileHash{};

    bool operator==(const DomainKey& o) const
    {
        return pathHash == o.pathHash && fileHash == o.fileHash;
    }
};

struct DomainKeyHash
{
    size_t operator()(const DomainKey& k) const noexcept
    {
        size_t h = 0;
        std::memcpy(&h, k.pathHash.data(), std::min(sizeof(h), k.pathHash.size()));
        size_t h2 = 0;
        std::memcpy(&h2, k.fileHash.data(), std::min(sizeof(h2), k.fileHash.size()));
        return h ^ (h2 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
    }
};

struct BoundEntry
{
    std::shared_ptr<MountedDomain> domain;
    tjs_uint xp3Idx = 0;
    uint64_t entryKey = 0;
    bool openFlag = false;
    bool rawPassthrough = false;
};

class tTVPHxv4FilteredStream : public tTJSBinaryStream
{
public:
    tTVPHxv4FilteredStream(std::shared_ptr<MountedDomain> domain,
                           tTJSBinaryStream* inner,
                           const Hxv4StreamFilterState& filter,
                           bool hasFilter)
      : domain_(std::move(domain)),
        inner_(inner),
        filter_(filter),
        hasFilter_(hasFilter)
    {
    }
    ~tTVPHxv4FilteredStream() override { delete inner_; }

    tjs_uint64 Seek(tjs_int64 offset, tjs_int whence) override
    {
        return inner_ ? inner_->Seek(offset, whence) : 0;
    }

    tjs_uint Read(void* buffer, tjs_uint read_size) override
    {
        if (!inner_ || !buffer || read_size == 0)
            return 0;
        const uint64_t pos = static_cast<uint64_t>(inner_->GetPosition());
        const tjs_uint got = inner_->Read(buffer, read_size);
        if (hasFilter_ && got > 0)
            filter_.Apply(pos, static_cast<uint8_t*>(buffer), got);
        return got;
    }

    tjs_uint Write(const void*, tjs_uint) override
    {
        TVPThrowExceptionMessage(TVPCannotWriteToArchive);
        return 0;
    }

    bool Flush() override { return false; }

    tjs_uint64 GetSize() override { return inner_ ? inner_->GetSize() : 0; }

    const std::string GetFileName() { return std::string(); }

private:
    std::shared_ptr<MountedDomain> domain_;
    tTJSBinaryStream* inner_;
    Hxv4StreamFilterState filter_;
    bool hasFilter_;
};

class tTVPBresStorageMedia : public tTVPStorageMedia
{
public:
    explicit tTVPBresStorageMedia(Hxv4ExeBundle bundle) : bundle_(std::move(bundle))
    {
        startupEntry_ = "./" + ToLowerAscii(bundle_.startupKey) + "/startup.tjs";
        bootstrapEntry_ = "./" + ToLowerAscii(bundle_.bootstrapKey) + "/bootstrap";
    }

    void GetName(ttstr& name) override { name = TJS_N("bres"); }

    void NormalizeDomainName(ttstr& name) override
    {
        std::string s = ToLowerAscii(name.AsStdString());
        if (s.empty())
            s = ".";
        name = ttstr(s.c_str());
    }

    void NormalizePathName(ttstr& name) override
    {
        name = ttstr(ToLowerAscii(NormalizeSlashes(name.AsStdString())).c_str());
    }

    bool CheckExistentStorage(const ttstr& name) override
    {
        const Bytes* data = ResolvePayload(name);
        return data != nullptr;
    }

    tTJSBinaryStream* Open(const ttstr& name, tjs_uint32 flags) override
    {
        if ((flags & TJS_BS_ACCESS_MASK) != TJS_BS_READ)
            TVPThrowExceptionMessage(TVPCannotWriteToArchive);
        const Bytes* data = ResolvePayload(name);
        if (!data)
            TVPThrowExceptionMessage(TVPCannotOpenStorage, name);
        tTVPMemoryStream* mem = new tTVPMemoryStream();
        if (!data->empty())
        {
            mem->SetSize(static_cast<tjs_uint>(data->size()));
            std::memcpy(mem->GetInternalBuffer(), data->data(), data->size());
            mem->SetPosition(0);
        }
        return mem;
    }

    void GetListAt(const ttstr&, iTVPStorageLister*) override {}

    void GetLocallyAccessibleName(ttstr& name) override { name.Clear(); }

private:
    const Bytes* ResolvePayload(const ttstr& name) const
    {
        std::string key = ToLowerAscii(NormalizeSlashes(name.AsStdString()));
        if (key == startupEntry_)
            return &bundle_.startupTjs;
        if (key == bootstrapEntry_)
            return &bundle_.bootstrapDll;
        if (key == "./plugin")
            return &emptyPluginList_;
        return nullptr;
    }

    Hxv4ExeBundle bundle_;
    std::string startupEntry_;
    std::string bootstrapEntry_;
    Bytes emptyPluginList_;
};

struct Hxv4State
{
    std::mutex mutex;
    bool active = false;
    std::string projectDir;
    Hxv4ExeBundle bundle;
    Hxv4SharedDerived shared;
    std::array<uint8_t, 24> nonce0{};
    bool keyDerived = false;
    bool nonce0Verified = false;
    DripFilterManager filterManager;

    tTJSVariantClosure autoPathCallback{};
    bool hasAutoPathCallback = false;

    int nextArchiveHandle = 1;
    std::unordered_map<int, ParsedArchive> parsedArchives;

    std::unordered_map<std::string, bool> encryptedArchiveCache;

    iTVPStorageMedia* bresMedia = nullptr;
    std::unordered_map<std::string, iTVPStorageMedia*> compoundMedias;
};

Hxv4State& GetState()
{
    static Hxv4State s;
    return s;
}

bool TryReadStreamRange(tTJSBinaryStream* st, uint64_t offset, uint32_t size, Bytes& out)
{
    out.clear();
    if (!st || size == 0 || size > 128u * 1024u * 1024u)
        return false;
    if (offset > st->GetSize() || size > st->GetSize() - offset)
        return false;
    out.resize(size);
    st->SetPosition(offset);
    return st->Read(out.data(), size) == size;
}

bool VerifyAndSelectSeedForBlob(const Hxv4ExeBundle& bundle,
                                const Hxv4SharedDerived& shared,
                                const Bytes& blob,
                                std::array<uint8_t, 24>& outNonce0,
                                std::array<uint8_t, 8>* outSeed = nullptr)
{
    Bytes tmp;
    for (const auto& seed : bundle.archiveSeedCandidates)
    {
        std::array<uint8_t, 24> n0{};
        if (!krkr::hxv4::DeriveNonce0(bundle.uniqueUtf16le, seed, n0))
            continue;
        if (krkr::hxv4::XChaCha20Poly1305Decrypt(shared.key.data(), n0.data(), blob.data(),
                                                 blob.size(), tmp))
        {
            outNonce0 = n0;
            if (outSeed)
                *outSeed = seed;
            return true;
        }
    }
    return false;
}

void SplitCompoundName(const std::string& domainAndPath,
                       std::string& outDomain,
                       std::u16string& outDirWithSlash,
                       std::u16string& outDirNoSlash,
                       std::u16string& outFile)
{
    std::string s = ToLowerAscii(NormalizeSlashes(domainAndPath));
    size_t slash = s.find('/');
    if (slash == std::string::npos)
    {
        outDomain = s.empty() ? "." : s;
        outDirWithSlash.clear();
        outDirNoSlash.clear();
        outFile.clear();
        return;
    }
    outDomain = s.substr(0, slash);
    if (outDomain.empty())
        outDomain = ".";
    std::string rel = s.substr(slash + 1);
    while (!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());

    size_t lastSlash = rel.rfind('/');
    if (lastSlash == std::string::npos)
    {
        outDirWithSlash.clear();
        outDirNoSlash.clear();
        outFile = krkr::hxv4::Utf8ToUtf16(rel);
    }
    else
    {
        outDirWithSlash = krkr::hxv4::Utf8ToUtf16(rel.substr(0, lastSlash + 1));
        outDirNoSlash = krkr::hxv4::Utf8ToUtf16(rel.substr(0, lastSlash));
        outFile = krkr::hxv4::Utf8ToUtf16(rel.substr(lastSlash + 1));
    }
}

class CompoundStorageBackend
{
public:
    CompoundStorageBackend(std::string scheme, std::u16string mediaName)
      : scheme_(std::move(scheme)),
        mediaName_(std::move(mediaName))
    {
    }

    const std::string& Scheme() const { return scheme_; }
    const std::u16string& MediaName() const { return mediaName_; }

    std::array<uint8_t, 8> PathHash(const std::u16string& path) const
    {
        return krkr::hxv4::ComputePathHash(path, mediaName_);
    }

    std::array<uint8_t, 32> FileHash(const std::u16string& file) const
    {
        return krkr::hxv4::ComputeFileHash(file, mediaName_);
    }

    int Mount(const ParsedArchive& parsed)
    {
        std::unique_ptr<tTVPXP3Archive, XP3ArchiveReleaser> xp3;
        try
        {
            xp3.reset(new tTVPXP3Archive(parsed.resolvedNormPath, nullptr, -1, false));
        }
        catch (...)
        {
            HXV4_LOGW("CompoundStorageMedia mount failed opening %s",
                      parsed.resolvedNormPath.AsStdString().c_str());
            Hxv4ImportantLog("Hxv4 mount failed opening archive");
            return -1;
        }

        auto dom = std::make_shared<MountedDomain>();
        dom->archiveNormPath = parsed.resolvedNormPath;
        dom->desc = parsed.desc;
        dom->records = parsed.records;
        dom->effectiveOpenFlag = (parsed.desc.flags & 1u) != 0;
        dom->xp3 = std::move(xp3);

        for (tjs_uint i = 0; i < dom->xp3->ItemVector.size(); ++i)
        {
            dom->fakeNameToIdx.emplace(dom->xp3->ItemVector[i].Name.AsStdString(), i);
        }

        // Auto-verify openFlag / passthrough using Adler32 of a small entry when available.
        DripFilterManager fmCopy;
        bool fmValid = false;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            fmValid = GetState().filterManager.IsValid();
            if (fmValid)
                fmCopy = GetState().filterManager;
        }
        if (fmValid)
            ResolveOpenFlagByAdler(*dom, fmCopy);

        const size_t recCount = dom->records.size();
        const bool effOpen = dom->effectiveOpenFlag;
        [[maybe_unused]] const bool rawPass = dom->rawPassthrough;
        [[maybe_unused]] const bool recBit0 = dom->useRecordFlagBit0;

        int idx = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            idx = nextMountIdx_++;
            domains_[std::to_string(idx)] = std::move(dom);
        }
        HXV4_LOGI("mounted domain %d: %s (%zu records, open=%d, raw=%d, recBit0=%d)", idx,
                  parsed.resolvedNormPath.AsStdString().c_str(), recCount, effOpen ? 1 : 0,
                  rawPass ? 1 : 0, recBit0 ? 1 : 0);
        Hxv4ImportantLog("Hxv4 mounted domain " + std::to_string(idx) + " (" +
                         std::to_string(recCount) + " records, open=" + (effOpen ? "1" : "0") +
                         ")");
        return idx;
    }

    void AssignDomain(const std::string& domainId, const std::string& dstDomainRaw)
    {
        const std::string dstDom = NormalizeDom(dstDomainRaw);
        const std::array<uint8_t, 8> rootHash = PathHash(u"");
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = domains_.find(domainId);
        if (it == domains_.end())
            return;
        auto& dom = it->second;
        auto& vmap = virtualDomains_[dstDom];
        auto& fmap = fallbackFiles_[dstDom];
        for (const auto& rec : dom->records)
        {
            if (rec.archiveSlot != 0)
                continue;
            const std::string fake = krkr::hxv4::MakeFakeNameUtf8(rec.id);
            auto fit = dom->fakeNameToIdx.find(fake);
            if (fit == dom->fakeNameToIdx.end())
                continue;
            BoundEntry be;
            be.domain = dom;
            be.xp3Idx = fit->second;
            be.entryKey = rec.entryKey;
            be.openFlag = dom->useRecordFlagBit0 ? ((rec.filterFlag & 1u) != 0)
                                                 : dom->effectiveOpenFlag;
            be.rawPassthrough = dom->rawPassthrough;
            BindFallback(fmap, rec.fileHash, be, rec.domainHash == rootHash);
            vmap[DomainKey{rec.domainHash, rec.fileHash}] = std::move(be);
        }
    }

    void AssignFiles(const std::string& domainId,
                     const std::array<uint8_t, 8>& srcDomainHash,
                     const std::string& dstDomainRaw,
                     const std::array<uint8_t, 8>& dstPathHash)
    {
        const std::string dstDom = NormalizeDom(dstDomainRaw);
        const std::array<uint8_t, 8> rootHash = PathHash(u"");
        const bool alsoBindSubdirs = (srcDomainHash == rootHash && dstPathHash == rootHash);

        std::lock_guard<std::mutex> lock(mutex_);
        auto it = domains_.find(domainId);
        if (it == domains_.end())
            return;
        auto& dom = it->second;
        auto& vmap = virtualDomains_[dstDom];
        auto& fmap = fallbackFiles_[dstDom];
        for (const auto& rec : dom->records)
        {
            if (rec.archiveSlot != 0)
                continue;
            const std::string fake = krkr::hxv4::MakeFakeNameUtf8(rec.id);
            auto fit = dom->fakeNameToIdx.find(fake);
            if (fit == dom->fakeNameToIdx.end())
                continue;
            BoundEntry be;
            be.domain = dom;
            be.xp3Idx = fit->second;
            be.entryKey = rec.entryKey;
            be.openFlag = dom->useRecordFlagBit0 ? ((rec.filterFlag & 1u) != 0)
                                                 : dom->effectiveOpenFlag;
            be.rawPassthrough = dom->rawPassthrough;

            if (rec.domainHash == srcDomainHash)
            {
                vmap[DomainKey{dstPathHash, rec.fileHash}] = be;
                if (dstPathHash == rootHash)
                    BindFallback(fmap, rec.fileHash, be, true);
            }
            else if (alsoBindSubdirs)
            {
                vmap[DomainKey{rec.domainHash, rec.fileHash}] = be;
                BindFallback(fmap, rec.fileHash, be, false);
            }
        }
    }

    void ClearDomain(const std::string& dstDomainRaw)
    {
        const std::string dstDom = NormalizeDom(dstDomainRaw);
        std::lock_guard<std::mutex> lock(mutex_);
        virtualDomains_.erase(dstDom);
        fallbackFiles_.erase(dstDom);
    }

    bool Lookup(const std::string& domainAndPath, BoundEntry& out)
    {
        std::string vdom;
        std::u16string dirSlash, dirNoSlash, file;
        SplitCompoundName(domainAndPath, vdom, dirSlash, dirNoSlash, file);
        if (file.empty())
            return false;

        const std::array<uint8_t, 32> fHash = FileHash(file);
        const std::array<uint8_t, 8> pHash = PathHash(dirSlash);

        std::lock_guard<std::mutex> lock(mutex_);
        auto dit = virtualDomains_.find(vdom);
        if (dit != virtualDomains_.end())
        {
            auto fit = dit->second.find(DomainKey{pHash, fHash});
            if (fit != dit->second.end())
            {
                out = fit->second;
                return true;
            }
            if (!dirNoSlash.empty() && dirNoSlash != dirSlash)
            {
                const std::array<uint8_t, 8> pHashAlt = PathHash(dirNoSlash);
                fit = dit->second.find(DomainKey{pHashAlt, fHash});
                if (fit != dit->second.end())
                {
                    out = fit->second;
                    return true;
                }
            }
        }
        if (dirSlash.empty())
        {
            auto fdit = fallbackFiles_.find(vdom);
            if (fdit != fallbackFiles_.end())
            {
                auto fit2 = fdit->second.find(fHash);
                if (fit2 != fdit->second.end())
                {
                    out = fit2->second.entry;
                    return true;
                }
            }
        }
        return false;
    }

private:
    struct Array32Hash
    {
        size_t operator()(const std::array<uint8_t, 32>& a) const noexcept
        {
            size_t h = 0;
            std::memcpy(&h, a.data(), std::min(sizeof(h), a.size()));
            size_t h2 = 0;
            std::memcpy(&h2, a.data() + 8, std::min(sizeof(h2), a.size() - 8));
            return h ^ (h2 + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
        }
    };

    struct FallbackEntry
    {
        BoundEntry entry;
        bool isRoot = false;
    };

    static void BindFallback(
        std::unordered_map<std::array<uint8_t, 32>, FallbackEntry, Array32Hash>& fmap,
        const std::array<uint8_t, 32>& fHash,
        const BoundEntry& be,
        bool isRoot)
    {
        if (isRoot)
        {
            fmap[fHash] = FallbackEntry{be, true};
        }
        else if (fmap.find(fHash) == fmap.end())
        {
            fmap[fHash] = FallbackEntry{be, false};
        }
    }

    static std::string NormalizeDom(const std::string& raw)
    {
        std::string d = ToLowerAscii(raw);
        return d.empty() ? "." : d;
    }

    static void ResolveOpenFlagByAdler(MountedDomain& dom, const DripFilterManager& fm)
    {
        constexpr tjs_uint64 kMaxProbeSize = 32u * 1024u * 1024u;
        constexpr tjs_uint64 kTotalProbeBudget = 8u * 1024u * 1024u;
        constexpr size_t kMaxProbeCount = 4;
        struct Candidate
        {
            tjs_uint64 size = 0;
            size_t recIdx = 0;
            tjs_uint xp3Idx = 0;
        };
        std::vector<Candidate> candidates;
        candidates.reserve(dom.records.size());
        for (size_t i = 0; i < dom.records.size(); ++i)
        {
            const auto& rec = dom.records[i];
            if (rec.archiveSlot != 0)
                continue;
            const std::string fake = krkr::hxv4::MakeFakeNameUtf8(rec.id);
            auto fit = dom.fakeNameToIdx.find(fake);
            if (fit == dom.fakeNameToIdx.end())
                continue;
            const auto& item = dom.xp3->ItemVector[fit->second];
            if (item.OrgSize == 0 || item.OrgSize > kMaxProbeSize || item.FileHash == 0)
                continue;
            candidates.push_back(Candidate{item.OrgSize, i, fit->second});
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate& a, const Candidate& b) {
                      if (a.size != b.size)
                          return a.size < b.size;
                      return a.recIdx < b.recIdx;
                  });
        if (candidates.size() > kMaxProbeCount)
            candidates.resize(kMaxProbeCount);

        Bytes raw;
        Bytes buf;
        tjs_uint64 totalBytesRead = 0;
        for (size_t ci = 0; ci < candidates.size(); ++ci)
        {
            const auto& cand = candidates[ci];
            if (ci > 0 && totalBytesRead + cand.size > kTotalProbeBudget)
                break;
            const auto& rec = dom.records[cand.recIdx];
            const auto& item = dom.xp3->ItemVector[cand.xp3Idx];

            try
            {
                std::unique_ptr<tTJSBinaryStream> st(dom.xp3->CreateRawStreamByIndex(cand.xp3Idx));
                if (!st)
                    continue;
                raw.resize(static_cast<size_t>(item.OrgSize));
                if (st->Read(raw.data(), static_cast<tjs_uint>(raw.size())) != raw.size())
                    continue;
                totalBytesRead += cand.size;

                const uint32_t expected = static_cast<uint32_t>(item.FileHash);
                const auto check = [&](const Bytes& data) -> bool
                {
                    return static_cast<uint32_t>(adler32(1L, data.data(), static_cast<uInt>(data.size()))) ==
                           expected;
                };

                const bool descOpen = (dom.desc.flags & 1u) != 0;
                buf.resize(raw.size());
                // Test descriptor openFlag first (per Hxv4 spec).
                std::memcpy(buf.data(), raw.data(), raw.size());
                fm.StateForEntry(rec.entryKey, descOpen).Apply(0, buf.data(), buf.size());
                if (check(buf))
                {
                    dom.effectiveOpenFlag = descOpen;
                    dom.openFlagResolved = true;
                    return;
                }
                // Test flipped openFlag.
                std::memcpy(buf.data(), raw.data(), raw.size());
                fm.StateForEntry(rec.entryKey, !descOpen).Apply(0, buf.data(), buf.size());
                if (check(buf))
                {
                    dom.effectiveOpenFlag = !descOpen;
                    dom.openFlagResolved = true;
                    return;
                }
                // Test per-record filterFlag bit 0.
                std::memcpy(buf.data(), raw.data(), raw.size());
                fm.StateForEntry(rec.entryKey, (rec.filterFlag & 1u) != 0)
                    .Apply(0, buf.data(), buf.size());
                if (check(buf))
                {
                    dom.useRecordFlagBit0 = true;
                    dom.openFlagResolved = true;
                    return;
                }
                // Test unencrypted raw stream.
                if (check(raw))
                {
                    dom.rawPassthrough = true;
                    dom.openFlagResolved = true;
                    return;
                }
            }
            catch (const std::bad_alloc&)
            {
                return;
            }
            catch (...)
            {
                continue;
            }
            // Keep trying another sample if this single entry used an atypical mode.
        }
    }

    std::string scheme_;
    std::u16string mediaName_;
    std::mutex mutex_;
    int nextMountIdx_ = 0;
    std::unordered_map<std::string, std::shared_ptr<MountedDomain>> domains_;
    std::unordered_map<std::string, std::unordered_map<DomainKey, BoundEntry, DomainKeyHash>>
        virtualDomains_;
    std::unordered_map<std::string,
                       std::unordered_map<std::array<uint8_t, 32>, FallbackEntry, Array32Hash>>
        fallbackFiles_;
};

class tTVPHxv4CompoundStorageMedia : public tTVPStorageMedia
{
public:
    explicit tTVPHxv4CompoundStorageMedia(std::shared_ptr<CompoundStorageBackend> backend)
      : backend_(std::move(backend))
    {
    }

    void GetName(ttstr& name) override { name = ttstr(backend_->Scheme().c_str()); }

    void NormalizeDomainName(ttstr& name) override
    {
        std::string s = ToLowerAscii(name.AsStdString());
        if (s.empty())
            s = ".";
        name = ttstr(s.c_str());
    }

    void NormalizePathName(ttstr& name) override
    {
        name = ttstr(ToLowerAscii(NormalizeSlashes(name.AsStdString())).c_str());
    }

    bool CheckExistentStorage(const ttstr& name) override
    {
        BoundEntry be;
        return backend_->Lookup(name.AsStdString(), be);
    }

    tTJSBinaryStream* Open(const ttstr& name, tjs_uint32 flags) override
    {
        if ((flags & TJS_BS_ACCESS_MASK) != TJS_BS_READ)
            TVPThrowExceptionMessage(TVPCannotWriteToArchive);
        BoundEntry be;
        if (!backend_->Lookup(name.AsStdString(), be) || !be.domain || !be.domain->xp3)
            TVPThrowExceptionMessage(TVPCannotOpenStorage, name);

        tTJSBinaryStream* raw = be.domain->xp3->CreateRawStreamByIndex(be.xp3Idx);
        if (be.rawPassthrough)
            return new tTVPHxv4FilteredStream(be.domain, raw, Hxv4StreamFilterState{}, false);

        DripFilterManager fmCopy;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            if (!GetState().filterManager.IsValid())
            {
                delete raw;
                TVPThrowExceptionMessage(TVPCannotOpenStorage, name);
            }
            fmCopy = GetState().filterManager;
        }
        Hxv4StreamFilterState st = fmCopy.StateForEntry(be.entryKey, be.openFlag);
        return new tTVPHxv4FilteredStream(be.domain, raw, st, true);
    }

    void GetListAt(const ttstr&, iTVPStorageLister*) override {}

    void GetLocallyAccessibleName(ttstr& name) override { name.Clear(); }

private:
    std::shared_ptr<CompoundStorageBackend> backend_;
};

class CompoundMediaMethod : public tTJSDispatch
{
public:
    enum class Kind
    {
        PathHash,
        FileHash,
        Mount,
        EntryDomain,
        AssignDomain,
        AssignFiles,
        ClearDomain,
    };

    CompoundMediaMethod(std::shared_ptr<CompoundStorageBackend> backend, Kind kind)
      : backend_(std::move(backend)),
        kind_(kind)
    {
    }

    tjs_error TJS_INTF_METHOD FuncCall(tjs_uint32,
                                       const tjs_char*,
                                       tjs_uint32*,
                                       tTJSVariant* result,
                                       tjs_int numparams,
                                       tTJSVariant** param,
                                       iTJSDispatch2*) override
    {
        switch (kind_)
        {
        case Kind::PathHash:
        {
            if (numparams < 1)
                return TJS_E_BADPARAMCOUNT;
            if (!param || !param[0])
                return TJS_E_INVALIDPARAM;
            const std::u16string p = krkr::hxv4::Utf8ToUtf16(ttstr(*param[0]).AsStdString());
            const auto h = backend_->PathHash(p);
            if (result)
                *result = tTJSVariant(h.data(), static_cast<tjs_uint>(h.size()));
            return TJS_S_OK;
        }
        case Kind::FileHash:
        {
            if (numparams < 1)
                return TJS_E_BADPARAMCOUNT;
            if (!param || !param[0])
                return TJS_E_INVALIDPARAM;
            const std::u16string f = krkr::hxv4::Utf8ToUtf16(ttstr(*param[0]).AsStdString());
            const auto h = backend_->FileHash(f);
            if (result)
                *result = tTJSVariant(h.data(), static_cast<tjs_uint>(h.size()));
            return TJS_S_OK;
        }
        case Kind::Mount:
        {
            if (numparams < 2)
                return TJS_E_BADPARAMCOUNT;
            if (!param || !param[1] || param[1]->Type() != tvtObject)
                return TJS_E_INVALIDPARAM;
            tTJSVariant handleVar;
            iTJSDispatch2* arr = param[1]->AsObjectNoAddRef();
            if (!arr || TJS_FAILED(arr->PropGetByNum(0, 1, &handleVar, arr)) ||
                handleVar.Type() != tvtInteger)
            {
                if (result)
                    *result = (tjs_int)-1;
                return TJS_S_OK;
            }
            const int handle = static_cast<int>(handleVar.AsInteger());
            ParsedArchive parsed;
            {
                std::lock_guard<std::mutex> lock(GetState().mutex);
                auto it = GetState().parsedArchives.find(handle);
                if (it == GetState().parsedArchives.end())
                {
                    if (result)
                        *result = (tjs_int)-1;
                    return TJS_S_OK;
                }
                parsed = it->second;
            }
            const int mountedIdx = backend_->Mount(parsed);
            if (result)
                *result = (tjs_int)mountedIdx;
            return TJS_S_OK;
        }
        case Kind::EntryDomain:
        {
            // Records are indexed during Mount; keep EntryDomain as a valid no-op.
            if (result)
                *result = (tjs_int)1;
            return TJS_S_OK;
        }
        case Kind::AssignDomain:
        {
            if (numparams < 2)
                return TJS_E_BADPARAMCOUNT;
            if (!param || !param[0] || !param[1])
                return TJS_E_INVALIDPARAM;
            const std::string domId = ttstr(*param[0]).AsStdString();
            const std::string dstDom = ttstr(*param[1]).AsStdString();
            backend_->AssignDomain(domId, dstDom);
            if (result)
                *result = (tjs_int)1;
            return TJS_S_OK;
        }
        case Kind::AssignFiles:
        {
            if (numparams < 4)
                return TJS_E_BADPARAMCOUNT;
            if (!param || !param[0] || !param[1] || !param[2] || !param[3] ||
                param[1]->Type() != tvtOctet || param[3]->Type() != tvtOctet)
                return TJS_E_INVALIDPARAM;
            tTJSVariantOctet* srcOct = param[1]->AsOctetNoAddRef();
            tTJSVariantOctet* dstOct = param[3]->AsOctetNoAddRef();
            if (!srcOct || !dstOct || srcOct->GetLength() != 8 || dstOct->GetLength() != 8)
                return TJS_E_INVALIDPARAM;
            std::array<uint8_t, 8> srcHash{};
            std::array<uint8_t, 8> dstHash{};
            std::memcpy(srcHash.data(), srcOct->GetData(), 8);
            std::memcpy(dstHash.data(), dstOct->GetData(), 8);
            backend_->AssignFiles(ttstr(*param[0]).AsStdString(), srcHash,
                                  ttstr(*param[2]).AsStdString(), dstHash);
            if (result)
                *result = (tjs_int)1;
            return TJS_S_OK;
        }
        case Kind::ClearDomain:
        {
            std::string dstDom = ".";
            if (numparams >= 1 && param && param[0] && param[0]->Type() != tvtVoid)
                dstDom = ttstr(*param[0]).AsStdString();
            backend_->ClearDomain(dstDom);
            if (result)
                *result = (tjs_int)1;
            return TJS_S_OK;
        }
        }
        return TJS_E_NOTIMPL;
    }

private:
    std::shared_ptr<CompoundStorageBackend> backend_;
    Kind kind_;
};

class CompoundStorageMediaInstance : public tTJSDispatch
{
public:
    explicit CompoundStorageMediaInstance(std::shared_ptr<CompoundStorageBackend> backend)
      : backend_(std::move(backend))
    {
    }

    tjs_error TJS_INTF_METHOD PropGet(tjs_uint32,
                                      const tjs_char* membername,
                                      tjs_uint32*,
                                      tTJSVariant* result,
                                      iTJSDispatch2*) override
    {
        if (!membername)
            return TJS_E_NOTIMPL;
        CompoundMediaMethod::Kind kind;
        if (!TJS_strcmp(membername, TJS_N("pathHash")))
            kind = CompoundMediaMethod::Kind::PathHash;
        else if (!TJS_strcmp(membername, TJS_N("fileHash")))
            kind = CompoundMediaMethod::Kind::FileHash;
        else if (!TJS_strcmp(membername, TJS_N("mount")))
            kind = CompoundMediaMethod::Kind::Mount;
        else if (!TJS_strcmp(membername, TJS_N("entryDomain")))
            kind = CompoundMediaMethod::Kind::EntryDomain;
        else if (!TJS_strcmp(membername, TJS_N("assignDomain")))
            kind = CompoundMediaMethod::Kind::AssignDomain;
        else if (!TJS_strcmp(membername, TJS_N("assignFiles")))
            kind = CompoundMediaMethod::Kind::AssignFiles;
        else if (!TJS_strcmp(membername, TJS_N("clearDomain")))
            kind = CompoundMediaMethod::Kind::ClearDomain;
        else
            return TJS_E_MEMBERNOTFOUND;

        if (!result)
            return TJS_E_INVALIDPARAM;
        iTJSDispatch2* fn = new CompoundMediaMethod(backend_, kind);
        *result = tTJSVariant(fn, fn);
        fn->Release();
        return TJS_S_OK;
    }

    tjs_error TJS_INTF_METHOD FuncCall(tjs_uint32 flag,
                                       const tjs_char* membername,
                                       tjs_uint32* hint,
                                       tTJSVariant* result,
                                       tjs_int numparams,
                                       tTJSVariant** param,
                                       iTJSDispatch2* objthis) override
    {
        if (!membername)
            return TJS_E_NOTIMPL;
        tTJSVariant fnVar;
        tjs_error er = PropGet(flag, membername, hint, &fnVar, objthis);
        if (TJS_FAILED(er))
            return er;
        return fnVar.AsObjectNoAddRef()->FuncCall(flag, nullptr, nullptr, result, numparams, param,
                                                  objthis);
    }

    tjs_error TJS_INTF_METHOD IsInstanceOf(tjs_uint32,
                                           const tjs_char*,
                                           tjs_uint32*,
                                           const tjs_char* classname,
                                           iTJSDispatch2*) override
    {
        if (classname && (!TJS_strcmp(classname, TJS_N("CompoundStorageMedia")) ||
                          !TJS_strcmp(classname, TJS_N("Object"))))
            return TJS_S_TRUE;
        return TJS_S_FALSE;
    }

private:
    std::shared_ptr<CompoundStorageBackend> backend_;
};

class CompoundStorageMediaClass : public tTJSDispatch
{
public:
    tjs_error TJS_INTF_METHOD CreateNew(tjs_uint32,
                                        const tjs_char*,
                                        tjs_uint32*,
                                        iTJSDispatch2** result,
                                        tjs_int numparams,
                                        tTJSVariant** param,
                                        iTJSDispatch2*) override
    {
        if (!result)
            return TJS_E_INVALIDPARAM;
        if (numparams < 2)
            return TJS_E_BADPARAMCOUNT;
        if (!param || !param[0] || !param[1])
            return TJS_E_INVALIDPARAM;

        std::string scheme = ToLowerAscii(ttstr(*param[0]).AsStdString());
        if (scheme.empty())
            scheme = "arc";
        if (scheme == "file" || scheme == "bres" || scheme == "steam" || scheme == "steamfile")
            return TJS_E_INVALIDPARAM;
        const std::u16string mediaName = krkr::hxv4::Utf8ToUtf16(ttstr(*param[1]).AsStdString());

        auto backend = std::make_shared<CompoundStorageBackend>(scheme, mediaName);
        iTVPStorageMedia* media = new tTVPHxv4CompoundStorageMedia(backend);
        iTVPStorageMedia* prev = nullptr;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            auto it = GetState().compoundMedias.find(scheme);
            if (it != GetState().compoundMedias.end())
            {
                prev = it->second;
                GetState().compoundMedias.erase(it);
            }
        }
        if (prev)
        {
            try
            {
                TVPUnregisterStorageMedia(prev);
            }
            catch (...)
            {
            }
            prev->Release();
        }
        try
        {
            TVPRegisterStorageMedia(media);
        }
        catch (...)
        {
            media->Release();
            throw;
        }
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            auto it = GetState().compoundMedias.find(scheme);
            if (it != GetState().compoundMedias.end())
            {
                iTVPStorageMedia* raced = it->second;
                it->second = media;
                if (raced)
                    raced->Release();
            }
            else
            {
                GetState().compoundMedias.emplace(scheme, media);
            }
        }

        *result = new CompoundStorageMediaInstance(std::move(backend));
        return TJS_S_OK;
    }
};

class SystemBootStrapFunc : public tTJSDispatch
{
public:
    tjs_error TJS_INTF_METHOD FuncCall(tjs_uint32,
                                       const tjs_char*,
                                       tjs_uint32*,
                                       tTJSVariant* result,
                                       tjs_int numparams,
                                       tTJSVariant** param,
                                       iTJSDispatch2*) override
    {
        if (numparams < 2)
            return TJS_E_BADPARAMCOUNT;
        if (!param || !param[0] || !param[1])
            return TJS_E_INVALIDPARAM;

        const std::string prefix = ttstr(*param[0]).AsStdString();
        tTJSVariantClosure cb{};
        if (param[1]->Type() == tvtObject)
            cb = param[1]->AsObjectClosure();
        struct ClosureGuard
        {
            tTJSVariantClosure& c;
            ~ClosureGuard()
            {
                if (c.Object || c.ObjThis)
                {
                    c.Release();
                    c = {};
                }
            }
        } cbGuard{cb};

        Hxv4ExeBundle bundleCopy;
        std::string projDir;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            if (!GetState().active)
                return TJS_E_FAIL;
            bundleCopy = GetState().bundle;
            projDir = GetState().projectDir;
        }

        // Derive shared key/nonce1/material from bootstrapPrefix.
        Hxv4SharedDerived shared;
        std::string err;
        if (!krkr::hxv4::DeriveBootstrapShared(bundleCopy.params, bundleCopy.warning, prefix,
                                                shared, &err))
        {
            HXV4_LOGW("DeriveBootstrapShared failed: %s", err.c_str());
            Hxv4ImportantLog("Hxv4 bootStrap DeriveBootstrapShared failed: " + err);
            return TJS_E_FAIL;
        }

        // Collect a sample Hxv4 blob with flags&1==0 (preferring data.xp3) to verify archive_seed.
        std::array<uint8_t, 24> nonce0{};
        bool nonce0Verified = false;
        std::vector<std::string> candidateArchives;
        candidateArchives.push_back(EnsureTrailingSlash(projDir) + "data.xp3");
        TVPListDir(projDir,
                   [&](const std::string& name, int mode)
                   {
                       if (mode & S_IFDIR)
                           return;
                       if (EndsWithLower(name, ".xp3") && !EqualsIgnoreCaseAscii(name, "data.xp3"))
                           candidateArchives.push_back(EnsureTrailingSlash(projDir) + name);
                   });

        for (const auto& rawPath : candidateArchives)
        {
            ttstr resolvedNorm;
            if (!Hxv4ResolveProjectCaseInsensitive(ttstr(rawPath.c_str()), resolvedNorm))
                continue;
            try
            {
                std::unique_ptr<tTJSBinaryStream> st(TVPCreateStream(resolvedNorm, TJS_BS_READ));
                Hxv4Descriptor desc;
                if (!ReadHxv4Desc(st.get(), desc) || (desc.flags & 1u) != 0)
                    continue;
                Bytes blob;
                if (!TryReadStreamRange(st.get(), desc.offset, desc.size, blob))
                    continue;
                if (VerifyAndSelectSeedForBlob(bundleCopy, shared, blob, nonce0))
                {
                    nonce0Verified = true;
                    break;
                }
                // Try prefix candidates if the passed prefix didn't authenticate.
                for (const auto& altPrefix : bundleCopy.bootstrapPrefixCandidates)
                {
                    if (altPrefix == prefix)
                        continue;
                    Hxv4SharedDerived altShared;
                    if (!krkr::hxv4::DeriveBootstrapShared(bundleCopy.params, bundleCopy.warning,
                                                            altPrefix, altShared))
                        continue;
                    if (VerifyAndSelectSeedForBlob(bundleCopy, altShared, blob, nonce0))
                    {
                        shared = std::move(altShared);
                        nonce0Verified = true;
                        break;
                    }
                }
                if (nonce0Verified)
                    break;
            }
            catch (...)
            {
            }
        }

        if (!nonce0Verified)
        {
            const auto seed = bundleCopy.archiveSeedCandidates.empty()
                                  ? std::array<uint8_t, 8>{0xCE, 0xEA, 0xAF, 0x2C,
                                                           0xEF, 0xBE, 0xAD, 0xDE}
                                  : bundleCopy.archiveSeedCandidates.front();
            krkr::hxv4::DeriveNonce0(bundleCopy.uniqueUtf16le, seed, nonce0);
        }

        DripFilterManager fm;
        if (!krkr::hxv4::DeriveFilterManager(bundleCopy.params, shared.material, nonce0, fm, &err))
        {
            HXV4_LOGW("DeriveFilterManager failed: %s", err.c_str());
            Hxv4ImportantLog("Hxv4 bootStrap DeriveFilterManager failed: " + err);
            return TJS_E_FAIL;
        }

        tTJSVariantClosure oldCb{};
        bool hadOldCb = false;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            if (!GetState().active)
                return TJS_E_FAIL;
            hadOldCb = GetState().hasAutoPathCallback;
            oldCb = GetState().autoPathCallback;
            GetState().autoPathCallback = cb;
            GetState().hasAutoPathCallback = (cb.Object != nullptr || cb.ObjThis != nullptr);
            cb = {};
            GetState().shared = shared;
            GetState().nonce0 = nonce0;
            GetState().keyDerived = true;
            GetState().nonce0Verified = nonce0Verified;
            GetState().filterManager = std::move(fm);
        }
        if (hadOldCb && (oldCb.Object || oldCb.ObjThis))
            oldCb.Release();

        HXV4_LOGI("System.bootStrap initialized (nonce0Verified=%d)", nonce0Verified ? 1 : 0);
        Hxv4ImportantLog(std::string("Hxv4 bootStrap initialized (nonce0Verified=") +
                         (nonce0Verified ? "1" : "0") + ")");
        if (result)
        {
            Bytes ret = krkr::hxv4::DeriveKeyBlock(shared.material.data(), shared.material.size(),
                                                   32, 0xFFFFFFFFu);
            *result = tTJSVariant(ret.data(), static_cast<tjs_uint>(ret.size()));
        }
        return TJS_S_OK;
    }
};

class SystemCheckSignatureFunc : public tTJSDispatch
{
public:
    tjs_error TJS_INTF_METHOD FuncCall(tjs_uint32,
                                       const tjs_char*,
                                       tjs_uint32*,
                                       tTJSVariant* result,
                                       tjs_int,
                                       tTJSVariant**,
                                       iTJSDispatch2*) override
    {
        if (result)
            *result = (tjs_int)1;
        return TJS_S_OK;
    }
};

class StoragesParseArchiveIndexFunc : public tTJSDispatch
{
public:
    tjs_error TJS_INTF_METHOD FuncCall(tjs_uint32,
                                       const tjs_char*,
                                       tjs_uint32*,
                                       tTJSVariant* result,
                                       tjs_int numparams,
                                       tTJSVariant** param,
                                       iTJSDispatch2*) override
    {
        if (numparams < 1)
            return TJS_E_BADPARAMCOUNT;
        if (!param || !param[0])
            return TJS_E_INVALIDPARAM;
        if (result)
            result->Clear();

        ttstr rawPath = *param[0];
        ttstr resolvedNorm;
        std::string resolvedLocal;
        if (!Hxv4ResolveProjectCaseInsensitive(rawPath, resolvedNorm, &resolvedLocal))
            return TJS_S_OK;

        Hxv4Descriptor desc;
        Bytes blob;
        try
        {
            std::unique_ptr<tTJSBinaryStream> st(TVPCreateStream(resolvedNorm, TJS_BS_READ));
            if (!ReadHxv4Desc(st.get(), desc))
                return TJS_S_OK;
            if (!TryReadStreamRange(st.get(), desc.offset, desc.size, blob))
                return TJS_S_OK;
        }
        catch (...)
        {
            return TJS_S_OK;
        }

        Hxv4ExeBundle bundleCopy;
        Hxv4SharedDerived sharedCopy;
        std::array<uint8_t, 24> nonce0Copy{};
        bool keyDerived = false;
        bool nonce0Verified = false;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            bundleCopy = GetState().bundle;
            sharedCopy = GetState().shared;
            nonce0Copy = GetState().nonce0;
            keyDerived = GetState().keyDerived;
            nonce0Verified = GetState().nonce0Verified;
        }
        if (!keyDerived)
            return TJS_S_OK;

        const bool useNonce1 = (desc.flags & 1u) != 0;
        std::vector<Hxv4Record> records;
        std::string err;
        bool parsedOk = false;

        if (useNonce1)
        {
            parsedOk = krkr::hxv4::ParseHxv4TablePayload(
                blob.data(), blob.size(), sharedCopy.key.data(), sharedCopy.nonce1.data(), records,
                &err);
        }
        else
        {
            parsedOk = krkr::hxv4::ParseHxv4TablePayload(
                blob.data(), blob.size(), sharedCopy.key.data(), nonce0Copy.data(), records, &err);
            if (!parsedOk && !nonce0Verified)
            {
                std::array<uint8_t, 24> n0{};
                if (VerifyAndSelectSeedForBlob(bundleCopy, sharedCopy, blob, n0))
                {
                    parsedOk = krkr::hxv4::ParseHxv4TablePayload(blob.data(), blob.size(),
                                                                 sharedCopy.key.data(), n0.data(),
                                                                 records, &err);
                    if (parsedOk)
                    {
                        DripFilterManager fm;
                        if (krkr::hxv4::DeriveFilterManager(bundleCopy.params, sharedCopy.material,
                                                            n0, fm))
                        {
                            std::lock_guard<std::mutex> lock(GetState().mutex);
                            GetState().nonce0 = n0;
                            GetState().nonce0Verified = true;
                            GetState().filterManager = std::move(fm);
                        }
                    }
                }
            }
        }

        if (!parsedOk)
        {
            HXV4_LOGW("parseArchiveIndex failed for %s: %s", resolvedNorm.AsStdString().c_str(),
                      err.c_str());
            Hxv4ImportantLog("Hxv4 parseArchiveIndex failed: " + err);
            return TJS_S_OK;
        }

        int handleId = 0;
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            handleId = GetState().nextArchiveHandle++;
            GetState().parsedArchives.emplace(
                handleId,
                ParsedArchive{resolvedNorm, resolvedLocal, desc, std::move(records)});
        }

        if (result)
        {
            iTJSDispatch2* arr = TJSCreateArrayObject();
            tTJSVariant vPath(resolvedNorm);
            tTJSVariant vHandle(static_cast<tjs_int>(handleId));
            arr->PropSetByNum(TJS_MEMBERENSURE, 0, &vPath, arr);
            arr->PropSetByNum(TJS_MEMBERENSURE, 1, &vHandle, arr);
            *result = tTJSVariant(arr, arr);
            arr->Release();
        }
        return TJS_S_OK;
    }
};

} // namespace

bool Hxv4ProbeProjectExeBytes(const ttstr& localExePath,
                              const ttstr& localProjectDir,
                              const std::vector<uint8_t>& exeBytes)
{
    Hxv4ExeBundle bundle;
    std::string err;
    if (!krkr::hxv4::AnalyzeKrkrExeBytes(exeBytes, bundle, &err))
    {
        const bool nonHxv4Miss =
            (err == "no valid PE image found" || err == "RCDATA/STARTUP.TJS missing" ||
             err == "TEXT/127 missing" || err == "TEXT/127 is not a bres://./<key>/ URI" ||
             err == "no PE yielded valid Hxv4 bres resources");
        if (!nonHxv4Miss)
        {
            HXV4_LOGW("AnalyzeKrkrExeBytes failed for %s: %s", localExePath.AsStdString().c_str(),
                      err.c_str());
            Hxv4ImportantLog("Hxv4 exe probe failed: " + err);
        }
        return false;
    }

    const std::string logStartupKey = bundle.startupKey;
    const std::string logBootstrapKey = bundle.bootstrapKey;
    const size_t logSeedCount = bundle.archiveSeedCandidates.size();

    iTVPStorageMedia* newMedia = new tTVPBresStorageMedia(bundle);
    iTVPStorageMedia* oldMedia = nullptr;
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        oldMedia = GetState().bresMedia;
        GetState().bresMedia = newMedia;
        GetState().active = true;
        GetState().projectDir = localProjectDir.AsStdString();
        GetState().bundle = std::move(bundle);
        GetState().keyDerived = false;
        GetState().nonce0Verified = false;
        GetState().encryptedArchiveCache.clear();
        GetState().parsedArchives.clear();
    }

    if (oldMedia)
    {
        try
        {
            TVPUnregisterStorageMedia(oldMedia);
        }
        catch (...)
        {
        }
        oldMedia->Release();
    }
    try
    {
        TVPRegisterStorageMedia(newMedia);
    }
    catch (...)
    {
        try
        {
            TVPUnregisterStorageMedia(newMedia);
        }
        catch (...)
        {
        }
        try
        {
            TVPRegisterStorageMedia(newMedia);
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(GetState().mutex);
            if (GetState().bresMedia == newMedia)
            {
                GetState().bresMedia = nullptr;
                GetState().active = false;
            }
            newMedia->Release();
            return false;
        }
    }

    HXV4_LOGI("Hxv4 session activated from %s (startupKey=%s, bootstrapKey=%s, seeds=%zu)",
              localExePath.AsStdString().c_str(), logStartupKey.c_str(), logBootstrapKey.c_str(),
              logSeedCount);
    Hxv4ImportantLog(std::string("Hxv4 session activated (startupKey=") +
                     (logStartupKey.empty() ? "0" : "1") +
                     ", bootstrapKey=" + (logBootstrapKey.empty() ? "0" : "1") +
                     ", seeds=" + std::to_string(logSeedCount) + ")");
    return true;
}

bool Hxv4ProbeProjectExe(const ttstr& localExePath, const ttstr& localProjectDir)
{
    Bytes exeBytes;
    if (!krkr::hxv4::ReadLocalFileBytes(localExePath.AsStdString(), exeBytes))
        return false;
    return Hxv4ProbeProjectExeBytes(localExePath, localProjectDir, exeBytes);
}

bool Hxv4IsActive()
{
    std::lock_guard<std::mutex> lock(GetState().mutex);
    return GetState().active;
}

bool Hxv4IsCompoundAutoPath(const ttstr& path)
{
    const std::string lower = ToLowerAscii(path.AsStdString());
    std::lock_guard<std::mutex> lock(GetState().mutex);
    for (const auto& kv : GetState().compoundMedias)
    {
        const std::string prefix = kv.first + "://";
        if (lower.size() >= prefix.size() && lower.compare(0, prefix.size(), prefix) == 0)
            return true;
    }
    return false;
}

ttstr Hxv4StartupScriptOverride()
{
    std::lock_guard<std::mutex> lock(GetState().mutex);
    if (!GetState().active)
        return ttstr();
    std::string uri = "bres://./" + GetState().bundle.startupKey + "/startup.tjs";
    return ttstr(uri.c_str());
}

bool Hxv4HandleLinkZ(const ttstr& pluginStorageName)
{
    std::string uniqueUtf8;
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        if (!GetState().active)
            return false;
        std::string lower = ToLowerAscii(NormalizeSlashes(pluginStorageName.AsStdString()));
        if (lower.rfind("bres://", 0) != 0 && !EndsWithLower(lower, "/bootstrap"))
            return false;
        uniqueUtf8 = GetState().bundle.uniqueUtf8;
    }

    iTJSDispatch2* global = TVPGetScriptDispatch();
    if (!global)
        return false;
    struct DispatchGuard
    {
        iTJSDispatch2* d;
        ~DispatchGuard()
        {
            if (d)
                d->Release();
        }
    } globalGuard{global};

    tTJSVariant sysVar;
    if (TJS_SUCCEEDED(global->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("System"), nullptr, &sysVar, global)) &&
        sysVar.Type() == tvtObject)
    {
        iTJSDispatch2* sys = sysVar.AsObjectNoAddRef();
        iTJSDispatch2* bsFn = new SystemBootStrapFunc();
        tTJSVariant vBs(bsFn, bsFn);
        sys->PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP, TJS_N("bootStrap"), nullptr, &vBs, sys);
        bsFn->Release();

        iTJSDispatch2* csFn = new SystemCheckSignatureFunc();
        tTJSVariant vCs(csFn, csFn);
        sys->PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP, TJS_N("checkSignature"), nullptr, &vCs, sys);
        csFn->Release();
    }

    tTJSVariant storVar;
    if (TJS_SUCCEEDED(
            global->PropGet(TJS_MEMBERMUSTEXIST, TJS_N("Storages"), nullptr, &storVar, global)) &&
        storVar.Type() == tvtObject)
    {
        iTJSDispatch2* stor = storVar.AsObjectNoAddRef();
        tTJSVariant vUnique(ttstr(uniqueUtf8.c_str()));
        stor->PropSet(TJS_MEMBERENSURE, TJS_N("archiveUniqueKey"), nullptr, &vUnique, stor);

        iTJSDispatch2* paFn = new StoragesParseArchiveIndexFunc();
        tTJSVariant vPa(paFn, paFn);
        stor->PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP, TJS_N("parseArchiveIndex"), nullptr, &vPa,
                      stor);
        paFn->Release();

        iTJSDispatch2* csmCls = new CompoundStorageMediaClass();
        tTJSVariant vCsm(csmCls, csmCls);
        stor->PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP, TJS_N("CompoundStorageMedia"), nullptr,
                      &vCsm, stor);
        csmCls->Release();

        tTJSVariant vRootDom(TJS_N("."));
        stor->PropSet(TJS_MEMBERENSURE | TJS_IGNOREPROP, TJS_N("rootDomain_"), nullptr, &vRootDom,
                      stor);
    }

    HXV4_LOGI("linkZ registered Hxv4 bootstrap globals for %s",
              pluginStorageName.AsStdString().c_str());
    return true;
}

bool Hxv4HasAutoPathCallback()
{
    std::lock_guard<std::mutex> lock(GetState().mutex);
    return GetState().active && GetState().hasAutoPathCallback &&
           (GetState().autoPathCallback.Object != nullptr ||
            GetState().autoPathCallback.ObjThis != nullptr);
}

bool Hxv4InvokeAutoPathCallback(const ttstr& archivePath, const ttstr& domainPath, bool mounting)
{
    static thread_local int g_autoPathDepth = 0;
    if (g_autoPathDepth >= 4)
        return false;
    struct DepthGuard
    {
        DepthGuard() { ++g_autoPathDepth; }
        ~DepthGuard() { --g_autoPathDepth; }
    } depthGuard;

    tTJSVariantClosure cb{};
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        if (!GetState().active || !GetState().hasAutoPathCallback ||
            (!GetState().autoPathCallback.Object && !GetState().autoPathCallback.ObjThis))
            return false;
        cb = GetState().autoPathCallback;
        cb.AddRef();
    }

    bool ok = false;
    try
    {
        tTJSVariant vArc(archivePath);
        tTJSVariant vDom(domainPath);
        tTJSVariant vMount(mounting ? 1 : 0);
        tTJSVariant* args[3] = {&vArc, &vDom, &vMount};
        tTJSVariant res;
        if (TJS_SUCCEEDED(cb.FuncCall(0, nullptr, nullptr, &res, 3, args, nullptr)))
            ok = (res.AsInteger() != 0);
    }
    catch (...)
    {
        ok = false;
    }
    cb.Release();
    return ok;
}

bool Hxv4IsArchiveEncrypted(const ttstr& archivePath)
{
    ttstr resolvedNorm;
    if (!Hxv4ResolveProjectCaseInsensitive(archivePath, resolvedNorm))
        return false;

    const std::string key = ToLowerAscii(resolvedNorm.AsStdString());
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        auto it = GetState().encryptedArchiveCache.find(key);
        if (it != GetState().encryptedArchiveCache.end())
            return it->second;
    }

    bool encrypted = false;
    try
    {
        std::unique_ptr<tTJSBinaryStream> st(TVPCreateStream(resolvedNorm, TJS_BS_READ));
        Hxv4Descriptor desc;
        encrypted = ReadHxv4Desc(st.get(), desc);
    }
    catch (...)
    {
        encrypted = false;
    }

    std::lock_guard<std::mutex> lock(GetState().mutex);
    GetState().encryptedArchiveCache[key] = encrypted;
    return encrypted;
}

bool Hxv4ResolveProjectCaseInsensitive(const ttstr& normalizedOrLocalPath,
                                       ttstr& outNormalizedPath,
                                       std::string* outLocalPath)
{
    std::string raw = normalizedOrLocalPath.AsStdString();
    while (!raw.empty() && raw.back() == '>')
        raw.pop_back();
    if (raw.empty())
        return false;

    const auto tryAcceptExisting = [&](const ttstr& cand) -> bool
    {
        try
        {
            if (!TVPIsExistentStorageNoSearchNoNormalize(cand))
                return false;
            outNormalizedPath = cand;
            if (outLocalPath)
            {
                const std::string candLower = ToLowerAscii(cand.AsStdString());
                if (candLower.rfind("file://", 0) == 0)
                    *outLocalPath = TVPGetLocallyAccessibleName(cand).AsStdString();
                else
                    outLocalPath->clear();
            }
            return true;
        }
        catch (...)
        {
            return false;
        }
    };

    std::string projectDir;
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        projectDir = GetState().projectDir;
    }
    if (projectDir.empty())
        projectDir = TVPNativeProjectDir.AsStdString();

    const std::string projRootStr =
        !TVPProjectDir.IsEmpty() ? TVPProjectDir.AsStdString() : projectDir;
    std::string projNormLower;
    if (!projRootStr.empty())
    {
        try
        {
            ttstr projDirNorm = TVPNormalizeStorageName(ttstr(projRootStr.c_str()));
            if (!projDirNorm.IsEmpty())
            {
                projNormLower = ToLowerAscii(
                    EnsureTrailingSlash(NormalizeSlashes(projDirNorm.AsStdString())));
            }
        }
        catch (...)
        {
            projNormLower.clear();
        }
    }

    // Step A: Try normalizing against current media/path first so cwd-relative file://
    // paths and active arc://./ entries are never shadowed by project-root files.
    ttstr rawNorm;
    try
    {
        rawNorm = TVPNormalizeStorageName(ttstr(raw.c_str()));
    }
    catch (...)
    {
        rawNorm.Clear();
    }
    if (!rawNorm.IsEmpty() && tryAcceptExisting(rawNorm))
        return true;

    // Step B: Resolve within project directory (handles arc://./ cwd and case mismatch).
    if (projectDir.empty() || projNormLower.empty())
        return false;

    const std::string rawSlash = NormalizeSlashes(raw);
    const size_t colonPos = rawSlash.find(':');
    bool hasScheme = false;
    if (colonPos != std::string::npos && colonPos > 0)
    {
        hasScheme = true;
        for (size_t i = 0; i < colonPos; ++i)
        {
            const unsigned char c = static_cast<unsigned char>(rawSlash[i]);
            const bool isAlpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
            const bool isDigit = (c >= '0' && c <= '9');
            if (i == 0 ? !isAlpha : !(isAlpha || isDigit || c == '+' || c == '-' || c == '.'))
            {
                hasScheme = false;
                break;
            }
        }
    }
    const bool isAbsUnix = (!rawSlash.empty() && rawSlash.front() == '/');

    ttstr norm;
    std::string queryNormLower;
    if (!rawNorm.IsEmpty())
    {
        const std::string rawNormLower = ToLowerAscii(NormalizeSlashes(rawNorm.AsStdString()));
        if (rawNormLower.size() > projNormLower.size() &&
            rawNormLower.compare(0, projNormLower.size(), projNormLower) == 0)
        {
            norm = rawNorm;
            queryNormLower = rawNormLower;
        }
    }

    if (norm.IsEmpty())
    {
        if (hasScheme || isAbsUnix)
            return false;
        std::string relRaw = rawSlash;
        while (relRaw.rfind("./", 0) == 0)
            relRaw.erase(0, 2);
        if (relRaw.empty() || relRaw.back() == '/')
            return false;

        // Reject any ".." segment before normalization so relative inputs cannot escape projectDir.
        size_t sp = 0;
        while (sp < relRaw.size())
        {
            size_t next = relRaw.find('/', sp);
            std::string seg =
                (next == std::string::npos) ? relRaw.substr(sp) : relRaw.substr(sp, next - sp);
            if (seg == "..")
                return false;
            if (next == std::string::npos)
                break;
            sp = next + 1;
        }

        ttstr candNorm;
        try
        {
            candNorm = TVPNormalizeStorageName(
                ttstr((EnsureTrailingSlash(projRootStr) + relRaw).c_str()));
        }
        catch (...)
        {
            return false;
        }
        const std::string candNormLower = ToLowerAscii(NormalizeSlashes(candNorm.AsStdString()));
        if (candNormLower.size() <= projNormLower.size() ||
            candNormLower.compare(0, projNormLower.size(), projNormLower) != 0)
        {
            return false;
        }
        if (tryAcceptExisting(candNorm))
            return true;
        norm = candNorm;
        queryNormLower = candNormLower;
    }

    std::string rel = queryNormLower.substr(projNormLower.size());
    if (rel.empty() || rel.back() == '/')
        return false;

    std::string cur = StripTrailingSlash(projectDir);
    size_t pos = 0;
    while (pos < rel.size())
    {
        size_t next = rel.find('/', pos);
        std::string seg = (next == std::string::npos) ? rel.substr(pos) : rel.substr(pos, next - pos);
        if (seg == "..")
            return false;
        if (!seg.empty() && seg != ".")
        {
            std::string matched;
            TVPListDir(cur,
                       [&](const std::string& entryName, int)
                       {
                           if (matched.empty() && EqualsIgnoreCaseAscii(entryName, seg))
                               matched = entryName;
                       });
            if (matched.empty())
                return false;
            cur += "/" + matched;
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }

    struct stat st{};
    if (::stat(cur.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
        return false;

    try
    {
        outNormalizedPath = TVPNormalizeStorageName(ttstr(cur.c_str()));
    }
    catch (...)
    {
        return false;
    }
    if (outLocalPath)
        *outLocalPath = cur;
    return true;
}

void Hxv4Shutdown()
{
    tTJSVariantClosure cb{};
    bool hadCb = false;
    iTVPStorageMedia* bres = nullptr;
    std::unordered_map<std::string, iTVPStorageMedia*> compounds;
    {
        std::lock_guard<std::mutex> lock(GetState().mutex);
        hadCb = GetState().hasAutoPathCallback;
        cb = GetState().autoPathCallback;
        GetState().autoPathCallback = {};
        GetState().hasAutoPathCallback = false;
        bres = GetState().bresMedia;
        GetState().bresMedia = nullptr;
        compounds.swap(GetState().compoundMedias);
        GetState().parsedArchives.clear();
        GetState().encryptedArchiveCache.clear();
        GetState().active = false;
        GetState().keyDerived = false;
        GetState().nonce0Verified = false;
    }

    if (hadCb && (cb.Object || cb.ObjThis))
        cb.Release();

    for (auto& kv : compounds)
    {
        iTVPStorageMedia* m = kv.second;
        if (!m)
            continue;
        try
        {
            TVPUnregisterStorageMedia(m);
        }
        catch (...)
        {
        }
        m->Release();
    }
    if (bres)
    {
        try
        {
            TVPUnregisterStorageMedia(bres);
        }
        catch (...)
        {
        }
        bres->Release();
    }
}
