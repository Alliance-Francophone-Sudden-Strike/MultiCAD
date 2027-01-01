#include "pch.h"
#include "DllVersionDetector.h"
#include "GameIni.h"
#include "Log.h"

#include <cstdio>
#include <filesystem>
#include <wincrypt.h>
#include <cwctype>
#include <queue>

// For the log.
static const char* VersionName(const GameVersion version)
{
    switch (version)
    {
    case GameVersion::SS_V1_0:            return "Sudden Strike 1.0";
    case GameVersion::SS_V1_2:            return "Sudden Strike 1.2";
    case GameVersion::SS_GOLD_RU:         return "Sudden Strike Gold, ru";
    case GameVersion::SS_GOLD_EN:         return "Sudden Strike Gold, en";
    case GameVersion::SS_GOLD_DE:         return "Sudden Strike Gold, de";
    case GameVersion::SS_GOLD_FR:         return "Sudden Strike Gold, fr";
    case GameVersion::SS_HD_V1_1_RU:      return "Sudden Strike HD 1.1, ru";
    case GameVersion::SS_HD_V1_1_EN:      return "Sudden Strike HD 1.1, en";
    case GameVersion::SS_GOLD_HD_1_2_RU:  return "Sudden Strike Gold HD 1.2, ru";
    case GameVersion::SS_GOLD_HD_1_2_INT: return "Sudden Strike Gold HD 1.2, en, de or fr";
    case GameVersion::SS_2:               return "Sudden Strike 2 2.2";
    case GameVersion::SS_RW_V2_3:         return "Resource War 2.3";
    case GameVersion::SS_RW_V2_4:         return "Resource War 2.4";
    case GameVersion::HS_2:               return "Hidden Stroke 2";
    case GameVersion::FMRM_2_1_5_3:       return "FMRM 2.1.5.3";
    case GameVersion::SS_BLACK_GOLD:      return "Black Gold";
    case GameVersion::SS_EUROPE_2015:     return "Europe 2015";
    case GameVersion::SS_BLACK_SEA:       return "Black Sea";
    default:                              return "not recognised";
    }
}

static void LogDetected(const std::wstring& path, const GameVersion version, const std::array<uint8_t, 32>& hash)
{
    char hex[2 * 32 + 1]{};
    for (size_t i = 0; i < hash.size(); ++i)
        std::snprintf(hex + 2 * i, 3, "%02X", hash[i]);

    Log::Write("version of %s: %s, code hash %s", Log::Utf8(path).c_str(), VersionName(version), hex);
}

DllVersionDetector& DllVersionDetector::GetInstance()
{
    static DllVersionDetector instance;
    return instance;
}

static std::string ToHexString(const std::array<uint8_t, 32>& hash)
{
    static constexpr char kDigits[] = "0123456789abcdef";

    std::string out;
    out.reserve(hash.size() * 2);
    for (const uint8_t b : hash)
    {
        out.push_back(kDigits[b >> 4]);
        out.push_back(kDigits[b & 0x0F]);
    }

    return out;
}

void DllVersionDetector::DetectDllVersion(const DllType type, const std::wstring& modulePath, const uintptr_t moduleBase, const size_t imageSize)
{
    auto& state = states_[type];
    state.path = modulePath;
    state.info.type = type;
    state.info.base = moduleBase;
    state.info.imageSize = imageSize;
    state.path = modulePath;
    state.hashHex.clear();

    std::array<uint8_t, 32> hash;
    if (!AnalyzeDll(modulePath, hash, state.info))
    {
        state.status = DetectionStatus::NotCalculated;
        state.info.version = GameVersion::UNKNOWN;
        Log::Write("version of %s: the file could not be read", Log::Utf8(modulePath).c_str());
        return;
    }

    state.hashHex = ToHexString(hash);

    for (const auto& kv : GetVersions(type))
    {
        if (kv.sha256 == hash)
        {
            state.status = DetectionStatus::Supported;
            state.info.version = kv.version;
            LogDetected(modulePath, kv.version, hash);
            return;
        }
    }

    state.status = DetectionStatus::UnsupportedHash;
    state.info.version = GameVersion::UNKNOWN;
    LogDetected(modulePath, GameVersion::UNKNOWN, hash);
}

DetectionStatus DllVersionDetector::GetDetectionStatus(const DllType type) const
{
    auto it = states_.find(type);
    return it != states_.end() ? it->second.status : DetectionStatus::NotDetected;
}

GameVersion DllVersionDetector::GetGameVersion(const DllType type) const
{
    auto it = states_.find(type);
    return it != states_.end() ? it->second.info.version : GameVersion::UNKNOWN;
}

bool DllVersionDetector::IsCustomGameDll() const
{
    return GetLastHashString(DllType::Game) == ToHexString(customGameDllSha256_);
}

std::string DllVersionDetector::GetLastHashString(const DllType type) const
{
    auto it = states_.find(type);
    return it != states_.end() ? it->second.hashHex : std::string{};
}

GameVersion DllVersionDetector::GetOrDetectGameVersion(const DllType type, const std::wstring& modulePath, const uintptr_t moduleBase, const size_t imageSize)
{
    // Another dll matching the name part must not leave its result to the real one.
    auto it = states_.find(type);

    // A stored status only applies to the file it was computed from. DetectFileDllVersion
    // returns the first matching dll in the tree, which on a mod install is not always the
    // one that ends up loaded - hash that one instead of inheriting the wrong verdict.
    const bool samePath = it != states_.end() && _wcsicmp(it->second.path.c_str(), modulePath.c_str()) == 0;

    if (samePath && it->second.status != DetectionStatus::NotDetected && it->second.status != DetectionStatus::NotCalculated)
    {
        const uintptr_t diff = moduleBase - it->second.info.base;
        it->second.info.relocVA += diff;
        it->second.info.base = moduleBase;
        it->second.info.imageSize = imageSize;
        return it->second.info.version;
    }

    if (it == states_.end() && (moduleBase == 0 || imageSize == 0))
        return GameVersion::UNKNOWN;

    DetectDllVersion(type, modulePath, moduleBase, imageSize);

    return GetGameVersion(type);
}

ModuleInfo DllVersionDetector::GetModuleInfo(const DllType type) const
{
    auto it = states_.find(type);
    return it != states_.end() ? it->second.info : ModuleInfo{};
}

namespace {

// Win32 instead of std::ifstream: the three reads below otherwise instantiate
// the whole libstdc++ locale/iostream tree, ~730KB in the statically linked DLL.
class BinaryFile
{
public:
    explicit BinaryFile(const std::wstring& path)
        : handle_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr))
    {
    }

    ~BinaryFile() { if (*this) CloseHandle(handle_); }

    BinaryFile(const BinaryFile&) = delete;
    BinaryFile& operator=(const BinaryFile&) = delete;

    explicit operator bool() const { return handle_ != INVALID_HANDLE_VALUE; }

    // Short reads are failures here: every caller wants a fixed-size struct.
    bool read(void* dst, size_t bytes) const
    {
        DWORD got = 0;
        return ReadFile(handle_, dst, static_cast<DWORD>(bytes), &got, nullptr)
            && got == bytes;
    }

    bool seek(uint32_t offset) const
    {
        LARGE_INTEGER pos{};
        pos.QuadPart = offset;
        return SetFilePointerEx(handle_, pos, nullptr, FILE_BEGIN) != FALSE;
    }

private:
    HANDLE handle_;
};

} // namespace

bool DllVersionDetector::AnalyzeDll(const std::wstring& path, std::array<uint8_t, 32>& outHash, ModuleInfo& info)
{
    BinaryFile file(path);
    if (!file)
        return false;

    // Read DOS header
    IMAGE_DOS_HEADER dos{};
    if (!file.read(&dos, sizeof(dos)))
        return false;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) // "MZ"
        return false;

    // Go to NT headers
    if (!file.seek(dos.e_lfanew))
        return false;

    // Read PE signature
    DWORD peSig = 0;
    if (!file.read(&peSig, sizeof(peSig)))
        return false;
    if (peSig != IMAGE_NT_SIGNATURE)
        return false;

    // Read IMAGE_FILE_HEADER
    IMAGE_FILE_HEADER fh = {};
    if (!file.read(&fh, sizeof(fh)))
        return false;

    // Read Optional Header
    std::vector<char> optionalHeaderData(fh.SizeOfOptionalHeader);
    if (!file.read(optionalHeaderData.data(), fh.SizeOfOptionalHeader))
        return false;

    // Get image size
    auto* opt32 = reinterpret_cast<const IMAGE_OPTIONAL_HEADER32*>(optionalHeaderData.data());
    info.imageSize = opt32->SizeOfImage;

    // Get reloc VA and size
    const IMAGE_DATA_DIRECTORY& relocDir = opt32->DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
    info.relocVA = relocDir.VirtualAddress ? info.base + relocDir.VirtualAddress : 0;
    info.relocSize = relocDir.Size;

    // Section table begins here
    if (fh.NumberOfSections == 0)
        return false;

    std::vector<IMAGE_SECTION_HEADER> sections(fh.NumberOfSections);
    const size_t secTableBytes = static_cast<size_t>(fh.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (!file.read(sections.data(), secTableBytes))
        return false;

    for (const auto& sec : sections)
    {
        if (std::strncmp(reinterpret_cast<const char*>(sec.Name), ".text", 5) != 0
            && std::strncmp(reinterpret_cast<const char*>(sec.Name), ".petite", 7) != 0
            && std::strncmp(reinterpret_cast<const char*>(sec.Name), ".\0\0\0\0\0\0\0", 8) != 0)
            continue;

        if (sec.SizeOfRawData == 0)
            return false;

        if (!file.seek(sec.PointerToRawData))
            return false;

        std::vector<uint8_t> rawData(sec.SizeOfRawData);
        if (!file.read(rawData.data(), rawData.size()))
            return false;

        HCRYPTPROV hProv = 0;
        HCRYPTHASH hHash = 0;
        bool success = false;

        if (CryptAcquireContext(&hProv, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT))
        {
            if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash))
            {
                if (CryptHashData(hHash, rawData.data(), rawData.size(), 0))
                {
                    DWORD hashLen = 32;
                    if (CryptGetHashParam(hHash, HP_HASHVAL, outHash.data(), &hashLen, 0))
                    {
                        success = true;
                    }
                }
                CryptDestroyHash(hHash);
            }
            CryptReleaseContext(hProv, 0);
        }

        return success;
    }

    return false;
}

static std::wstring GetProcessDirectory()
{
    wchar_t buffer[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);

    if (len == 0 || len == MAX_PATH)
        return L"";

    std::wstring path(buffer);

    size_t pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos)
        path.resize(pos);

    return path;
}

// Finds the dll listed as [StartUp] ModuleN whose name contains partLower.
// Returns an empty path if there is none.
//
// Some mods keep their dlls in a subfolder (RWG 1.0.1 uses Engine\), and
// the directory walk below searches only the exe's folder.
static std::wstring FindStartUpModule(const std::wstring& root, const std::wstring& partLower)
{
    namespace fs = std::filesystem;

    const std::string iniPath = GameIni::Path();
    if (iniPath.empty() || partLower.empty())
        return {};

    const std::wstring ini = fs::path(iniPath).wstring();

    // LoadLibrary looks for a bare name in the exe's folder first, but
    // resolves a path with a folder in it (Engine\...) against the working
    // folder. The two differ only if a launcher starts the exe elsewhere.
    std::error_code ec;
    const fs::path dirs[] = { root, fs::current_path(ec) };

    for (int i = 1; i <= 9; ++i)
    {
        const std::wstring key = L"Module" + std::to_wstring(i);

        wchar_t value[MAX_PATH] = { 0 };
        if (GetPrivateProfileStringW(L"StartUp", key.c_str(), L"", value, MAX_PATH, ini.c_str()) == 0)
            continue;

        const fs::path module(value);

        std::wstring name = module.filename().wstring();
        std::transform(name.begin(), name.end(), name.begin(), ::towlower);

        if (name.find(partLower) == std::wstring::npos)
            continue;

        for (const fs::path& dir : dirs)
        {
            if (dir.empty())
                continue;

            // An absolute module path replaces dir entirely.
            const fs::path path = dir / module;
            if (fs::is_regular_file(path, ec))
                return path.wstring();
        }
    }

    return {};
}

bool DllVersionDetector::DetectFileDllVersion(const DllType type, const std::wstring_view& part)
{
    const std::wstring root = GetProcessDirectory();

    std::wstring partLower(part.size(), L'\0');
    std::transform(part.begin(), part.end(), partLower.begin(), ::towlower);
    std::wstring_view partView(partLower);

    const std::wstring declared = FindStartUpModule(root, partLower);
    if (!declared.empty())
    {
        DetectDllVersion(type, declared, 0, 0);
        return true;
    }

    std::queue<std::wstring> q;
    q.push(root);

    while (!q.empty())
    {
        std::wstring dir = q.front();
        q.pop();

        WIN32_FIND_DATAW fd;
        std::wstring search = dir + L"\\*";
        HANDLE hFind = FindFirstFileW(search.c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE)
            continue;

        do
        {
            const wchar_t* name = fd.cFileName;

            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                (wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0))
                continue;

            const size_t len = wcslen(name);
            if (len < 4)
                continue;

            if (_wcsicmp(name + len - 4, L".dll") != 0)
                continue;

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            {
                q.push(dir + L"\\" + name);
            }
            else
            {
                bool match = false;
                if (partLower.empty())
                    match = true;
                else
                {
                    for (const wchar_t* p = name; *p && !match; ++p)
                    {
                        size_t i = 0;
                        for (; i < partLower.size() && std::towlower(p[i]) == partLower[i]; ++i);
                        if (i == partLower.size())
                            match = true;
                    }
                }

                if (match)
                {
                    DetectDllVersion(type, dir + L"\\" + name, 0, 0);
                    FindClose(hFind);
                    return true;
                }
            }
        } while (FindNextFileW(hFind, &fd));

        FindClose(hFind);
    }

    return false;
}
