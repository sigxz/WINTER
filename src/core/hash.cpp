#include "core/hash.h"

#include <windows.h>
#include <bcrypt.h>

#include <vector>

#include "core/fs.h"
#include "core/text.h"

#pragma comment(lib, "bcrypt.lib")

namespace winter::hash {
namespace {

std::string HashFile(const wchar_t* algorithm, const std::wstring& path) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, algorithm, nullptr, 0) != 0) return std::string();

    DWORD objSize = 0, cbResult = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objSize, sizeof(objSize), &cbResult, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return std::string();
    }

    std::vector<UCHAR> obj(objSize);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(alg, &hash, obj.data(), objSize, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return std::string();
    }

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        BCryptDestroyHash(hash);
        BCryptCloseAlgorithmProvider(alg, 0);
        return std::string();
    }

    std::vector<UCHAR> buffer(4u << 20);
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(file, buffer.data(), (DWORD)buffer.size(), &got, nullptr)) {
            ok = false;
            break;
        }
        if (got == 0) break;
        if (BCryptHashData(hash, buffer.data(), got, 0) != 0) {
            ok = false;
            break;
        }
    }
    CloseHandle(file);

    // BCryptFinishHash insists on receiving exactly the digest size, so the
    // length must be asked for first: passing a fixed 64 rejected SHA-1's 20
    // bytes and produced an empty hash for every file.
    std::string hex;
    if (ok) {
        DWORD hashLength = 0;
        if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLength, sizeof(hashLength), &cbResult,
                              0) == 0 &&
            hashLength > 0 && hashLength <= sizeof(UCHAR) * 64) {
            UCHAR digest[64] = {0};
            if (BCryptFinishHash(hash, digest, hashLength, 0) == 0) {
                hex = text::Hex(digest, hashLength);
            }
        }
    }

    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}

}  // namespace

std::string Sha1File(const std::wstring& path) {
    if (!fs::FileExists(path)) return std::string();
    const std::string hex = HashFile(BCRYPT_SHA1_ALGORITHM, path);
    return hex.size() == 40 ? hex : std::string();
}

std::string Sha256File(const std::wstring& path) {
    if (!fs::FileExists(path)) return std::string();
    const std::string hex = HashFile(BCRYPT_SHA256_ALGORITHM, path);
    return hex.size() == 64 ? hex : std::string();
}

bool Sha1Matches(const std::wstring& path, const std::string& expectedHex) {
    if (expectedHex.size() != 40) return false;
    const std::string got = Sha1File(path);
    if (got.empty()) return false;
    for (size_t i = 0; i < 40; ++i) {
        char a = got[i], b = expectedHex[i];
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool Sha256Matches(const std::wstring& path, const std::string& expectedHex) {
    if (expectedHex.size() != 64) return false;
    const std::string got = Sha256File(path);
    if (got.empty()) return false;
    for (size_t i = 0; i < 64; ++i) {
        char a = got[i], b = expectedHex[i];
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

}  // namespace winter::hash
