#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace krkr::hxv4
{
using Bytes = std::vector<uint8_t>;

struct PeOptionPair
{
    std::string name;
    std::string value;
};

struct PeInfo
{
    bool valid = false;
    uint16_t machine = 0; // 0x014c=x86, 0x8664=x64, 0xaa64=arm64
    int exeBits = 64;
    bool hasResources = false;
    size_t peOffset = 0;
};

struct Hxv4Descriptor
{
    uint64_t offset = 0;
    uint32_t size = 0;
    uint16_t flags = 0;
};

struct Hxv4Record
{
    std::array<uint8_t, 8> domainHash{};
    std::array<uint8_t, 32> fileHash{};
    uint32_t id = 0;
    uint16_t archiveSlot = 0;
    uint16_t filterFlag = 0;
    uint64_t entryKey = 0;
};

struct Hxv4SharedDerived
{
    std::array<uint8_t, 32> key{};
    std::array<uint8_t, 24> nonce1{};
    std::array<uint8_t, 64> material{};
};

struct Hxv4Boundary
{
    uint64_t position0 = 0;
    uint64_t position1 = 0;
    uint8_t xorByte = 0;
    uint8_t correction0 = 0;
    uint8_t correction1 = 0;
};

struct Hxv4StreamFilterState
{
    uint64_t split = 0;
    std::array<uint8_t, 16> prefixXor{};
    Hxv4Boundary left{};
    Hxv4Boundary right{};
    bool valid = false;

    void Apply(uint64_t logicalOffset, uint8_t* data, size_t size) const;
};

class DripFilterManager
{
public:
    DripFilterManager() = default;

    bool InitFromParamsAndTable(const uint8_t* params,
                                size_t paramsLen,
                                const std::array<uint32_t, 1024>& table,
                                std::string* error = nullptr);
    void SetHolderWords(uint32_t holderLow, uint32_t holderHigh);
    uint32_t HolderLow() const { return holderLow_; }
    uint32_t HolderHigh() const { return holderHigh_; }
    uint8_t ControlMode() const { return controlMode_; }
    uint8_t RandomType() const { return randomType_; }
    uint32_t Mask() const { return mask_; }
    uint32_t Offset() const { return offset_; }
    bool IsValid() const { return valid_; }

    uint64_t Drip64(uint32_t value) const;
    Hxv4StreamFilterState StateForEntry(uint64_t entryKey, bool openFlag) const;

private:
    enum class VmOp : uint8_t
    {
        AddParam,
        EnterBlock,
        AddScratch,
        MulScratch,
        ScratchMinusResult,
        ShlScratch,
        ShrScratch,
        SubScratch,
        BitShuffle,
        LoadImmediate,
        LoadSeed,
        Dec,
        Inc,
        Neg,
        Not,
        LoadTableImmediate,
        LoadTableMasked,
        SubParam,
        StoreScratch,
        XorParam,
        Stop,
    };

    struct VmInstruction
    {
        uint32_t param = 0;
        VmOp op = VmOp::Stop;
    };

    uint32_t EvalProgram(const std::vector<VmInstruction>& program, uint32_t seed) const;
    void ExecuteUntilStop(const std::vector<VmInstruction>& program,
                          uint32_t seed,
                          size_t& pc,
                          uint32_t& scratch,
                          uint32_t& result) const;

    std::array<uint32_t, 1024> table_{};
    std::vector<std::vector<VmInstruction>> lanes_;
    uint32_t mask_ = 0;
    uint32_t offset_ = 0;
    uint8_t controlMode_ = 0;
    uint8_t randomType_ = 0;
    uint32_t holderLow_ = 0;
    uint32_t holderHigh_ = 0;
    bool valid_ = false;
};

struct Hxv4ExeBundle
{
    bool valid = false;
    int exeBits = 32;
    size_t peOffset = 0;
    std::string startupKey;
    std::string bootstrapKey;
    Bytes startupTjs;
    Bytes bootstrapDll;
    Bytes pluginResource;
    std::vector<std::string> bootstrapPrefixCandidates;
    Bytes params;
    std::string warning;
    std::string uniqueUtf8;
    Bytes uniqueUtf16le;
    std::vector<std::array<uint8_t, 8>> archiveSeedCandidates;
};

// PE helpers (also reused by TVPSettings for TEXT/139 & XOPT_EMBED_AREA_).
PeInfo InspectPeBytes(const uint8_t* data, size_t size);
std::vector<PeOptionPair> ParseConfigOptionBytes(const uint8_t* data, size_t size);
std::vector<PeOptionPair> ExtractPeEmbeddedOptions(const uint8_t* data, size_t size);
bool NormalizeSteamStub31X86(const Bytes& input, Bytes& output);

// Cryptographic primitives (exposed for standalone host vector tests).
void KeccakSponge(size_t rate,
                  uint8_t domain,
                  const uint8_t* input,
                  size_t inputLen,
                  uint8_t* output,
                  size_t outputLen);
void Sha3_384(const uint8_t* input, size_t inputLen, uint8_t out[48]);
void Blake2sVar(const uint8_t* input, size_t inputLen, uint8_t* output, size_t outputLen);
void Blake2bVar(const uint8_t* input, size_t inputLen, uint8_t* output, size_t outputLen);
void Argon2iV13(const uint8_t* password,
                size_t passwordLen,
                const uint8_t* salt,
                size_t saltLen,
                uint32_t mCostKiB,
                uint32_t tCost,
                uint32_t lanes,
                uint8_t* output,
                size_t outputLen);
Bytes DeriveKeyBlock(const uint8_t* input, size_t inputLen, size_t outSize, uint32_t seed);
uint64_t SipHash24Zero(const uint8_t* data, size_t len);
bool XChaCha20Poly1305Decrypt(const uint8_t key[32],
                             const uint8_t nonce[24],
                             const uint8_t* tagAndCiphertext,
                             size_t totalLen,
                             Bytes& plaintext);
bool XChaCha20Poly1305EncryptForTest(const uint8_t key[32],
                                    const uint8_t nonce[24],
                                    const uint8_t* plaintext,
                                    size_t len,
                                    Bytes& tagAndCiphertext);

// Bres & Hxv4 derivation.
Bytes DecryptBresResource(const uint8_t* input,
                          size_t inputLen,
                          const std::string& pathKey,
                          const uint8_t* salt,
                          size_t saltLen);
bool DeriveBootstrapShared(const Bytes& params,
                           const std::string& warning,
                           const std::string& prefix,
                           Hxv4SharedDerived& out,
                           std::string* error = nullptr);
bool DeriveNonce0(const Bytes& uniqueUtf16le,
                  const std::array<uint8_t, 8>& archiveSeed,
                  std::array<uint8_t, 24>& out);
bool DeriveFilterManager(const Bytes& params,
                         const std::array<uint8_t, 64>& material,
                         const std::array<uint8_t, 24>& nonce0,
                         DripFilterManager& out,
                         std::string* error = nullptr);

// Hxv4 hashes & XP3 fake-name encoding.
std::array<uint8_t, 8> ComputePathHash(const std::u16string& pathUtf16,
                                       const std::u16string& mediaNameUtf16);
std::array<uint8_t, 32> ComputeFileHash(const std::u16string& fileUtf16,
                                        const std::u16string& mediaNameUtf16);
std::u16string MakeFakeNameUtf16(uint64_t id);
std::string MakeFakeNameUtf8(uint64_t id);

// Hxv4 table parser (decrypted payload = u32_le uncompressed_size + zlib(TJS big-endian variant)).
bool ParseHxv4TablePayload(const uint8_t* blob,
                           size_t blobLen,
                           const uint8_t key[32],
                           const uint8_t nonce[24],
                           std::vector<Hxv4Record>& outRecords,
                           std::string* error = nullptr);

// Full PE bundle extractor for bres:// + Hxv4 games.
bool AnalyzeKrkrExeBytes(const Bytes& sourceBytes, Hxv4ExeBundle& out, std::string* error = nullptr);
bool ReadLocalFileBytes(const std::string& path, Bytes& out, size_t maxBytes = 256u * 1024u * 1024u);

// Utility encoding helpers.
std::u16string Utf8ToUtf16(const std::string& s);
std::string Utf16ToUtf8(const std::u16string& s);
Bytes Utf16LeBytes(const std::u16string& s);
bool DecodeUtf16LeStrict(const uint8_t* data, size_t len, std::string& out);
bool ExtractTjs2StringConstants(const uint8_t* data, size_t len, std::vector<std::string>& out);

} // namespace krkr::hxv4
