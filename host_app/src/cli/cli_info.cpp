#include "cli_info.h"
#include "../../common/depth_chunk.h"
#include "../../common/depth_file.h"
#include "../image_loader.h"
#include <iostream>
#include <fstream>
#include <iomanip>
#include <filesystem>
#include <sstream>
#include <algorithm>

#include "../../third_party/stb/stb_image.h"

namespace fs = std::filesystem;

#include "../../../common/str_utils.h"

using str_utils::wide_to_utf8;
using str_utils::utf8_to_wide;

static bool verify_png_integrity(const std::vector<uint8_t> &bytes, std::string &err) {
    static constexpr uint8_t kPngSig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (bytes.size() < 20 || memcmp(bytes.data(), kPngSig, 8) != 0) {
        err = "Invalid or truncated PNG signature";
        return false;
    }
    size_t pos = 8;
    bool saw_ihdr = false;
    bool saw_idat = false;
    while (pos + 12 <= bytes.size()) {
        uint32_t len = (static_cast<uint32_t>(bytes[pos]) << 24) |
                       (static_cast<uint32_t>(bytes[pos + 1]) << 16) |
                       (static_cast<uint32_t>(bytes[pos + 2]) << 8) |
                        static_cast<uint32_t>(bytes[pos + 3]);
        const char *type = reinterpret_cast<const char *>(bytes.data() + pos + 4);
        if (pos + 12ULL + static_cast<uint64_t>(len) > bytes.size()) {
            err = "Truncated PNG chunk";
            return false;
        }
        if (memcmp(type, "IHDR", 4) == 0) saw_ihdr = true;
        else if (memcmp(type, "IDAT", 4) == 0) saw_idat = true;
        else if (memcmp(type, "IEND", 4) == 0) {
            if (!saw_ihdr || !saw_idat) {
                err = "PNG missing IHDR or IDAT before IEND";
                return false;
            }
            return true;
        }
        pos += 12ULL + static_cast<uint64_t>(len);
    }
    err = "Truncated PNG: missing IEND chunk";
    return false;
}

int CliInfo::execute(const CliOptions &opts) {
    if (opts.input_path.empty()) {
        std::cerr << "Error: No input image specified for 'info' command.\n";
        std::cerr << "Usage: ShaderLab.exe info <image_path> [--json]\n";
        return 1;
    }

    if (!fs::exists(opts.input_path)) {
        std::cerr << "Error: Input file does not exist: " << wide_to_utf8(opts.input_path.c_str()) << "\n";
        return 1;
    }

    std::string path_u8 = wide_to_utf8(opts.input_path.c_str());
    uintmax_t file_size = fs::file_size(opts.input_path);
    std::string ext = fs::path(opts.input_path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char)::tolower(c); });

    // read dimensions using stb_image info and make sure it aint corrupted
    int w = 0, h = 0, comp = 0;
    FILE *f = nullptr;
    _wfopen_s(&f, opts.input_path.c_str(), L"rb");
    if (!f || !stbi_info_from_file(f, &w, &h, &comp) || w <= 0 || h <= 0) {
        if (f) fclose(f);
        std::cerr << "Error: File is not a valid or supported image: " << path_u8 << "\n";
        return 1;
    }
    fclose(f);

    bool has_embedded_depth = false;
    DepthMapHeader embed_hdr = {};
    std::vector<float> embed_floats;

    if (ext == ".png") {
        std::ifstream in(opts.input_path, std::ios::binary | std::ios::ate);
        if (!in.is_open()) {
            std::cerr << "Error: Failed to open PNG file: " << path_u8 << "\n";
            return 1;
        }
        std::streamoff raw_size = in.tellg();
        if (raw_size <= 0) {
            std::cerr << "Error: Truncated or empty PNG file: " << path_u8 << "\n";
            return 1;
        }
        size_t size = static_cast<size_t>(raw_size);
        in.seekg(0, std::ios::beg);
        std::vector<uint8_t> png_bytes(size);
        if (!in.read(reinterpret_cast<char*>(png_bytes.data()), size)) {
            std::cerr << "Error: Failed to read complete PNG file: " << path_u8 << "\n";
            return 1;
        }
        in.close();

        std::string png_err;
        if (!verify_png_integrity(png_bytes, png_err)) {
            std::cerr << "Error: " << png_err << ": " << path_u8 << "\n";
            return 1;
        }

        std::string err;
        has_embedded_depth = depth_chunk::extract_sldp(png_bytes.data(), png_bytes.size(), embed_hdr, embed_floats, err);
    }

    bool has_sidecar = false;
    bool sidecar_corrupt = false;
    std::string sidecar_err;
    fs::path sidecar_p = opts.input_path;
    sidecar_p.replace_extension(".sldepth");
    std::string sidecar_u8 = wide_to_utf8(sidecar_p.wstring().c_str());

    SidecarDepthHeader sidecar_hdr = {};
    std::vector<float> sidecar_floats;
    std::error_code info_ec;
    if (fs::exists(sidecar_p, info_ec)) {
        has_sidecar = depth_file::read_sidecar(sidecar_u8, sidecar_hdr, sidecar_floats, sidecar_err);
        if (!has_sidecar) sidecar_corrupt = true;
    }

    // compute min/max range if depth present
    float d_min = 0.0f, d_max = 0.0f;
    const std::vector<float> *active_floats = nullptr;
    if (has_embedded_depth && !embed_floats.empty()) {
        active_floats = &embed_floats;
    } else if (has_sidecar && !sidecar_floats.empty()) {
        active_floats = &sidecar_floats;
    }

    if (active_floats && !active_floats->empty()) {
        d_min = *std::min_element(active_floats->begin(), active_floats->end());
        d_max = *std::max_element(active_floats->begin(), active_floats->end());
    }

    if (opts.json_output) {
        std::cout << "{\n"
                  << "  \"path\": \"" << json_escape(path_u8) << "\",\n"
                  << "  \"file_size_bytes\": " << file_size << ",\n"
                  << "  \"width\": " << w << ",\n"
                  << "  \"height\": " << h << ",\n"
                  << "  \"channels\": " << comp << ",\n"
                  << "  \"has_depth\": " << ((has_embedded_depth || has_sidecar) ? "true" : "false") << ",\n"
                  << "  \"depth_type\": \"" << (has_embedded_depth ? "embedded_png_slDp" : has_sidecar ? "companion_sldepth" : "none") << "\",\n";

        if (has_embedded_depth) {
            std::cout << "  \"depth\": {\n"
                      << "    \"source\": \"embedded_png\",\n"
                      << "    \"width\": " << embed_hdr.width << ",\n"
                      << "    \"height\": " << embed_hdr.height << ",\n"
                      << "    \"far_plane\": " << embed_hdr.far_plane << ",\n"
                      << "    \"is_flat\": " << (!(embed_hdr.flags & kDepthFlagValid) ? "true" : "false") << ",\n"
                      << "    \"min_depth\": " << d_min << ",\n"
                      << "    \"max_depth\": " << d_max << "\n"
                      << "  }\n";
        } else if (has_sidecar) {
            std::string game_tag(sidecar_hdr.game_name, strnlen(sidecar_hdr.game_name, sizeof(sidecar_hdr.game_name)));
            const char *enc_name = (sidecar_hdr.encoding == 0) ? "R32F" : (sidecar_hdr.encoding == 1 ? "R16F" : "R16U");
            std::cout << "  \"depth\": {\n"
                      << "    \"source\": \"companion_sidecar\",\n"
                      << "    \"sidecar_path\": \"" << json_escape(sidecar_u8) << "\",\n"
                      << "    \"encoding\": \"" << enc_name << "\",\n"
                      << "    \"width\": " << sidecar_hdr.width << ",\n"
                      << "    \"height\": " << sidecar_hdr.height << ",\n"
                      << "    \"far_plane\": " << sidecar_hdr.far_plane_used << ",\n"
                      << "    \"is_flat\": " << ((sidecar_hdr.flags & kSidecarFlagFlat) ? "true" : "false") << ",\n"
                      << "    \"raw_size_bytes\": " << sidecar_hdr.raw_byte_size << ",\n"
                      << "    \"compressed_size_bytes\": " << sidecar_hdr.compressed_byte_size << ",\n"
                      << "    \"compression_ratio\": " << std::fixed << std::setprecision(2)
                      << (sidecar_hdr.compressed_byte_size > 0 ? (float)sidecar_hdr.raw_byte_size / sidecar_hdr.compressed_byte_size : 0.0f) << ",\n"
                      << "    \"game_name\": \"" << json_escape(game_tag) << "\",\n"
                      << "    \"min_depth\": " << d_min << ",\n"
                      << "    \"max_depth\": " << d_max << "\n"
                      << "  }\n";
        } else if (sidecar_corrupt) {
            std::cout << "  \"depth_error\": \"" << json_escape(sidecar_err) << "\",\n";
            std::cout << "  \"depth\": null\n";
        } else {
            std::cout << "  \"depth\": null\n";
        }
        std::cout << "}\n";
        return 0;
    }

    // standard terminal output
    std::cout << "========================================\n"
              << "  ShaderLab Image & Depth Inspector\n"
              << "========================================\n"
              << "File:        " << path_u8 << "\n"
              << "Resolution:  " << w << " x " << h << " (" << comp << " channels)\n"
              << "File Size:   " << (file_size / 1024.0) << " KB (" << file_size << " bytes)\n"
              << "Depth State: ";

    if (has_embedded_depth) {
        std::cout << "[EMBEDDED slDp PNG CHUNK]\n"
                  << "  Depth Buffer: " << embed_hdr.width << " x " << embed_hdr.height << " (32-bit Float R32F Deflate)\n"
                  << "  Far Plane:    " << embed_hdr.far_plane << " units\n"
                  << "  Depth Range:  [" << d_min << " .. " << d_max << "]\n"
                  << "  Flat Frame:   " << (!(embed_hdr.flags & kDepthFlagValid) ? "YES (uniform geometry)" : "NO (rich 3D geometry)") << "\n";
    } else if (has_sidecar) {
        std::string game_tag(sidecar_hdr.game_name, strnlen(sidecar_hdr.game_name, sizeof(sidecar_hdr.game_name)));
        const char *enc_name = (sidecar_hdr.encoding == 0) ? "32-bit Float R32F" : (sidecar_hdr.encoding == 1 ? "16-bit Float R16F" : "16-bit UNORM R16U");
        float ratio = sidecar_hdr.compressed_byte_size > 0 ? (float)sidecar_hdr.raw_byte_size / sidecar_hdr.compressed_byte_size : 0.0f;
        std::cout << "[COMPANION .sldepth SIDECAR]\n"
                  << "  Sidecar:      " << sidecar_u8 << "\n"
                  << "  Depth Buffer: " << sidecar_hdr.width << " x " << sidecar_hdr.height << " (" << enc_name << " Deflate)\n"
                  << "  Raw Size:     " << (sidecar_hdr.raw_byte_size / (1024.0 * 1024.0)) << " MB\n"
                  << "  Compressed:   " << (sidecar_hdr.compressed_byte_size / (1024.0 * 1024.0)) << " MB (" << std::fixed << std::setprecision(1) << ratio << "x compression ratio)\n"
                  << "  Far Plane:    " << sidecar_hdr.far_plane_used << " units\n"
                  << "  Game Tag:     " << game_tag << "\n"
                  << "  Depth Range:  [" << d_min << " .. " << d_max << "]\n";
    } else if (sidecar_corrupt) {
        std::cout << "[CORRUPT SIDECAR] " << sidecar_u8 << " (" << sidecar_err << ")\n";
    } else {
        std::cout << "[NONE] (2D Image - No depth buffer detected)\n"
                  << "Tip: Use 'ShaderLab.exe depth --input \"" << path_u8 << "\"' to generate a depth buffer.\n";
    }

    std::cout << "========================================\n";
    return 0;
}
