#pragma once

#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace model_store {

static constexpr const char *kSha256BigLama =
    "344c77bbcb158f17dd143070d1e789f38a66c04202311ae3a258ef66667a9ea9";
static constexpr const char *kSha256DepthVits =
    "715fade13be8f229f8a70cc02066f656f2423a59effd0579197bbf57860e1378";

static constexpr uint64_t kMinSizeBigLama = 100000000ULL;

inline const char *expected_depth_sha256(const std::string &encoder) {
    if (encoder == "vits") return kSha256DepthVits;
    return "";
}

inline std::filesystem::path get_models_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    wchar_t buf[32768] = {};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    if (len > 0 && len < 32768) {
        fs::path dir = fs::path(buf) / L"ShaderLab" / L"models";
        fs::create_directories(dir, ec);
        return dir;
    }
    fs::path fallback = fs::current_path(ec) / L"common";
    fs::create_directories(fallback, ec);
    return fallback;
}

inline bool compute_file_sha256(const std::filesystem::path &path, std::string &out_hex) {
    out_hex.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) return false;

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
        return false;
    }

    DWORD obj_len = 0, data_len = 0, hash_len = 0;
    bool ok = false;
    if (BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &data_len, 0)) &&
        BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(hash_len), &data_len, 0)) &&
        hash_len == 32) {
        std::vector<UCHAR> hash_obj(obj_len);
        std::vector<UCHAR> hash_val(hash_len);
        if (BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, hash_obj.data(), obj_len, nullptr, 0, 0))) {
            std::vector<char> chunk(262144);
            bool io_ok = true;
            while (in.good()) {
                in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                std::streamsize got = in.gcount();
                if (got > 0) {
                    if (!BCRYPT_SUCCESS(BCryptHashData(hHash, reinterpret_cast<PUCHAR>(chunk.data()), static_cast<ULONG>(got), 0))) {
                        io_ok = false;
                        break;
                    }
                }
            }
            if (io_ok && BCRYPT_SUCCESS(BCryptFinishHash(hHash, hash_val.data(), hash_len, 0))) {
                static constexpr char kHex[] = "0123456789abcdef";
                out_hex.reserve(64);
                for (UCHAR b : hash_val) {
                    out_hex.push_back(kHex[(b >> 4) & 0xF]);
                    out_hex.push_back(kHex[b & 0xF]);
                }
                ok = true;
            }
        }
    }

    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return ok;
}

inline bool verify_file_sha256(const std::filesystem::path &path, const char *expected_hex) {
    if (!expected_hex || expected_hex[0] == '\0') return true;
    std::string actual;
    if (!compute_file_sha256(path, actual)) return false;
    std::string exp(expected_hex);
    std::transform(exp.begin(), exp.end(), exp.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return actual == exp;
}

} // namespace model_store
