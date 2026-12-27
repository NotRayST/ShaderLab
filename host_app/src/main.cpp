#include "gfx_device.h"
#include "host_log.h"
#include "image_loader.h"
#include "blit_renderer.h"
#include "backbuffer_dump.h"
#include "settle_detector.h"
#include "viewport_controller.h"
#include "erase_tool.h"
#include "depth_manager.h"
#include "layer_system.h"
#include "crop_rotate_tool.h"
#include "raster_eraser.h"
#include "project_lifecycle_ops.h"
#include "upscale_manager.h"
#include "text_tool.h"
#include "hlsl_parser.h"
#include "GUI/gui_manager.h"
#include "GUI/layers_panel.h"
#include "GUI/preferences_panel.h"
#include "GUI/exit_modal.h"
#include "GUI/tool_requirements.h"
#include "reshade_addon_host.h"

using CustomUI = gui::GuiManager;
using ShaderLabEffect = gui::ShaderLabEffect;
using ShaderLabUniform = gui::ShaderLabUniform;
#include "effect_pipeline.h"
#include "../../common/ipc_protocol.h"
#include "../../common/depth_chunk.h"
#include "../../common/depth_file.h"
#include "../../common/project_file.h"
#include "../../third_party/stb/stb_image_write.h"
#include <shellapi.h>
#include <iostream>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <cctype>
#include <cstring>
#include <iterator>

static std::string wide_to_utf8(const std::wstring &wstr) {
    if (wstr.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string out(size - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, out.data(), size, nullptr, nullptr);
    return out;
}

static std::wstring utf8_to_wide(const std::string &str) {
    if (str.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
    if (size <= 1) return {};
    std::wstring out(size - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), size);
    return out;
}

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <chrono>

namespace fs = std::filesystem;

static bool read_png_sldp_chunk_wide(const fs::path &png_path, DepthMapHeader &out_hdr, std::vector<float> &out_depth) {
    out_depth.clear();
    std::memset(&out_hdr, 0, sizeof(out_hdr));
    std::error_code ec;
    if (png_path.empty() || !fs::exists(png_path, ec) || ec) return false;
    std::ifstream in(png_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return false;
    const std::streamoff fsize = in.tellg();
    if (fsize < 32) return false;
    in.seekg(0, std::ios::beg);
    uint8_t sig[8] = {};
    if (!in.read(reinterpret_cast<char *>(sig), 8)) return false;
    static constexpr uint8_t kPngSig[8] = { 0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A };
    if (std::memcmp(sig, kPngSig, 8) != 0) return false;

    std::streamoff off = 8;
    while (off + 12 <= fsize) {
        uint8_t hdr8[8] = {};
        if (!in.read(reinterpret_cast<char *>(hdr8), 8)) return false;
        const uint32_t len = (static_cast<uint32_t>(hdr8[0]) << 24) |
                             (static_cast<uint32_t>(hdr8[1]) << 16) |
                             (static_cast<uint32_t>(hdr8[2]) << 8)  |
                             static_cast<uint32_t>(hdr8[3]);
        if (static_cast<uint64_t>(off) + 12ull + static_cast<uint64_t>(len) > static_cast<uint64_t>(fsize)) {
            return false;
        }
        if (std::memcmp(hdr8 + 4, "slDp", 4) == 0 && len >= sizeof(DepthMapHeader) && len <= 128u * 1024u * 1024u) {
            static constexpr uint8_t kIend[12] = { 0,0,0,0, 'I','E','N','D', 0xAE,0x42,0x60,0x82 };
            std::vector<uint8_t> mini_png(8u + 12u + len + 12u);
            std::memcpy(mini_png.data(), kPngSig, 8);
            std::memcpy(mini_png.data() + 8, hdr8, 8);
            if (!in.read(reinterpret_cast<char *>(mini_png.data() + 16), static_cast<std::streamsize>(len + 4u))) {
                return false;
            }
            std::memcpy(mini_png.data() + 20u + len, kIend, 12);
            std::string err;
            return depth_chunk::extract_sldp(mini_png.data(), mini_png.size(), out_hdr, out_depth, err);
        }
        if (std::memcmp(hdr8 + 4, "IEND", 4) == 0) break;
        off += 12 + static_cast<std::streamoff>(len);
        in.seekg(off, std::ios::beg);
    }
    return false;
}

static bool inject_sldp_wide(
    const fs::path &png_path,
    const DepthMapHeader &hdr,
    const float *depth_floats,
    size_t count,
    std::string &out_err
) {
    if (png_path.empty() || !depth_floats || count == 0) {
        out_err = "Invalid arguments for inject_sldp_wide";
        return false;
    }
    std::ifstream in(png_path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        out_err = "Cannot open PNG for slDp splice";
        return false;
    }
    const std::streamoff fsize = in.tellg();
    if (fsize < 32 || fsize > 1024LL * 1024LL * 1024LL) {
        out_err = "Invalid PNG file size for slDp splice";
        return false;
    }
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> in_buf(static_cast<size_t>(fsize));
    if (!in.read(reinterpret_cast<char *>(in_buf.data()), static_cast<std::streamsize>(fsize))) {
        out_err = "Failed to read PNG bytes for slDp splice";
        return false;
    }
    in.close();

    std::vector<uint8_t> out_buf;
    if (!depth_chunk::splice_sldp_bytes(in_buf.data(), in_buf.size(), hdr, depth_floats, count, out_buf, out_err)) {
        return false;
    }

    fs::path tmp_p = png_path;
    tmp_p += L".sldp.tmp";
    std::ofstream out(tmp_p, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        out_err = "Cannot open temp file for slDp splice";
        return false;
    }
    out.write(reinterpret_cast<const char *>(out_buf.data()), static_cast<std::streamsize>(out_buf.size()));
    out.flush();
    const bool write_ok = out.good();
    out.close();
    std::error_code ec;
    if (!write_ok || !MoveFileExW(tmp_p.c_str(), png_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp_p, ec);
        out_err = "Failed to finalize PNG with slDp chunk";
        return false;
    }
    return true;
}

static bool has_ascii_token_ci(const std::string &haystack_lower, const char *token_lower) {
    const size_t tlen = std::strlen(token_lower);
    if (tlen == 0 || haystack_lower.size() < tlen) return false;
    size_t pos = 0;
    while ((pos = haystack_lower.find(token_lower, pos)) != std::string::npos) {
        bool left_ok = (pos == 0) || (!std::isalnum(static_cast<unsigned char>(haystack_lower[pos - 1])) && haystack_lower[pos - 1] != '_');
        size_t end = pos + tlen;
        bool right_ok = (end >= haystack_lower.size()) || (!std::isalnum(static_cast<unsigned char>(haystack_lower[end])) && haystack_lower[end] != '_');
        if (left_ok && right_ok) return true;
        pos = end;
    }
    return false;
}

static bool is_shader_file_temporal(const ShaderLabEffect &eff) {
    if (eff.file_path.empty() || eff.file_path.rfind("builtin", 0) == 0) {
        std::string lname = eff.name;
        std::transform(lname.begin(), lname.end(), lname.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return lname.find("grain") != std::string::npos;
    }

    struct CacheEntry {
        fs::file_time_type mtime{};
        bool has_mtime = false;
        bool temporal = false;
    };
    static std::unordered_map<std::string, CacheEntry> s_cache;

    std::error_code ec;
    fs::path p(eff.file_path);
    auto mt = fs::last_write_time(p, ec);
    auto it = s_cache.find(eff.file_path);
    if (it != s_cache.end() && it->second.has_mtime && !ec && it->second.mtime == mt) {
        return it->second.temporal;
    }

    bool temporal = false;
    std::ifstream ifs(p, std::ios::binary);
    if (ifs.is_open()) {
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::string compact;
        compact.reserve(content.size());
        std::string lower;
        lower.reserve(content.size());
        for (unsigned char ch : content) {
            char lc = static_cast<char>(std::tolower(ch));
            lower.push_back(lc);
            if (!std::isspace(ch)) compact.push_back(lc);
        }
        // Check ReShade uniform sources and Unity/Godot time builtins
        if (compact.find("source=\"timer\"") != std::string::npos ||
            compact.find("source=\"framecount\"") != std::string::npos ||
            compact.find("source=\"frametime\"") != std::string::npos ||
            compact.find("source=\"random\"") != std::string::npos ||
            has_ascii_token_ci(lower, "_time") ||
            has_ascii_token_ci(lower, "_sintime") ||
            content.find("TIME") != std::string::npos) {
            temporal = true;
        }
    } else {
        temporal = true;
    }

    CacheEntry ce;
    if (!ec) { ce.mtime = mt; ce.has_mtime = true; }
    ce.temporal = temporal;
    s_cache[eff.file_path] = ce;
    return temporal;
}

struct StageEvent {
    std::wstring dir_key;
    size_t step = 0;
    size_t total = 0;
    std::wstring img_path;
    std::wstring sidecar_path;
};

struct PendingStageReload {
    std::mutex mtx;
    std::vector<StageEvent> queue;
};
static PendingStageReload g_pending_stage;

static void on_erase_stage_changed(const std::wstring &dir_key, size_t step, size_t total, const std::wstring &img_path, const std::wstring &sidecar_path) {
    std::lock_guard<std::mutex> lock(g_pending_stage.mtx);
    g_pending_stage.queue.push_back({ dir_key, step, total, img_path, sidecar_path });
}

static void set_host_status(SharedControlBlock *block, const std::wstring &msg) {
    if (block) {
        wcsncpy_s(block->host_status, kMaxPathW, msg.c_str(), _TRUNCATE);
    }
    host_log::info_w("Host", msg);
    std::wcout << L"[Host] " << msg << L"\n";
}

static bool path_is_within(const fs::path &child, const fs::path &parent) {
    auto child_it = child.begin();
    auto parent_it = parent.begin();
    for (; parent_it != parent.end(); ++parent_it, ++child_it) {
        if (child_it == child.end() || *child_it != *parent_it)
            return false;
    }
    return true;
}

static bool is_erase_stage_path(const std::wstring &path) {
    std::wstring p = path;
    for (auto &c : p) c = towlower(c);
    return p.find(L"erase_stages") != std::wstring::npos;
}

static fs::path get_workspace_parent_root() {
    wchar_t temp_dir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, temp_dir) == 0) {
        return {};
    }
    return fs::path(temp_dir) / "ShaderLab" / "workspace";
}

static fs::path get_workspace_root() {
    fs::path base = get_workspace_parent_root();
    if (base.empty()) return {};
    return base / (L"pid_" + std::to_wstring(GetCurrentProcessId()));
}

static bool is_process_alive_pid(DWORD pid) {
    if (pid == 0) return false;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
}

static void clean_stale_workspace_on_startup() {
    fs::path base = get_workspace_parent_root();
    if (base.empty()) return;
    std::error_code ec;
    fs::create_directories(base, ec);
    DWORD self_pid = GetCurrentProcessId();
    for (const auto &entry : fs::directory_iterator(base, ec)) {
        std::wstring name = entry.path().filename().wstring();
        if (name.rfind(L"pid_", 0) == 0 && name.size() > 4) {
            DWORD pid = static_cast<DWORD>(_wcstoui64(name.c_str() + 4, nullptr, 10));
            if (pid != self_pid && !is_process_alive_pid(pid)) {
                fs::remove_all(entry.path(), ec);
            }
        }
    }
    fs::create_directories(get_workspace_root(), ec);
}

static void remove_doc_workspace_dir(const std::wstring &doc_dir_key) {
    if (doc_dir_key.empty()) return;
    fs::path ws_dir = get_workspace_root();
    if (ws_dir.empty()) return;
    std::error_code ec;
    fs::remove_all(ws_dir / doc_dir_key, ec);
}

static std::wstring prepare_working_copy(const std::wstring &source_path, const std::wstring &doc_dir_key = L"") {
    if (source_path.empty() || !fs::exists(source_path) || is_erase_stage_path(source_path)) {
        return source_path;
    }

    fs::path ws_dir = get_workspace_root();
    if (ws_dir.empty()) {
        return source_path;
    }
    std::error_code ec;
    fs::create_directories(ws_dir, ec);

    fs::path src(source_path);
    fs::path doc_ws_dir = doc_dir_key.empty() ? ws_dir : (ws_dir / doc_dir_key);
    if (doc_dir_key.empty() && path_is_within(src, ws_dir)) {
        return source_path;
    }

    if (!doc_dir_key.empty()) {
        if (path_is_within(src, doc_ws_dir)) {
            return source_path;
        }
        fs::remove_all(doc_ws_dir, ec);
        fs::create_directories(doc_ws_dir, ec);
    }

    fs::path dst = doc_ws_dir / src.filename();

    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        return source_path;
    }

    fs::path src_sidecar = src;
    src_sidecar.replace_extension(L".sldepth");
    if (fs::exists(src_sidecar)) {
        fs::path dst_sidecar = dst;
        dst_sidecar.replace_extension(L".sldepth");
        fs::copy_file(src_sidecar, dst_sidecar, fs::copy_options::overwrite_existing, ec);
    }

    return dst.wstring();
}


struct ViewportHookContext {
    ViewportController *controller = nullptr;
    GfxDevice *gfx = nullptr;
    LoadedImage *active_image = nullptr;
    SharedControlBlock *block = nullptr;
    CustomUI *custom_ui = nullptr;
    uint32_t *last_synced_xform_ver = nullptr;
};

static uint64_t g_last_fullscreen_toggle_ms = 0;
static void toggle_fullscreen_safe(GfxDevice &gfx, SharedControlBlock *block) {
    uint64_t now_ms = GetTickCount64();
    if (now_ms - g_last_fullscreen_toggle_ms < 300) return;
    g_last_fullscreen_toggle_ms = now_ms;

    gfx.toggle_fullscreen();
    if (block) {
        block->is_fullscreen = gfx.is_fullscreen() ? 1u : 0u;
    }
}

static bool on_viewport_input_hook(void *user_data, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto *ctx = static_cast<ViewportHookContext *>(user_data);
    if (!ctx || !ctx->controller || !ctx->gfx) return false;

    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        bool was_down   = (lParam & (1 << 30)) != 0;
        bool ctrl_down  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift_down = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        bool alt_down   = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;

        if (ctx->controller->matches_keybind(IpcAction::ToggleFullscreen, wParam, ctrl_down, shift_down, alt_down) ||
            (!ctrl_down && !shift_down && !alt_down && wParam == VK_F11)) {
            if (!was_down) {
                toggle_fullscreen_safe(*ctx->gfx, ctx->block);
            }
            return true;
        }

        // save project as shortcut (ctrl+shift+s)
        if (ctx->controller->matches_keybind(IpcAction::SaveProjectAs, wParam, ctrl_down, shift_down, alt_down) ||
            (ctrl_down && shift_down && !alt_down && wParam == 'S')) {
            if (ctx->block && !was_down) {
                ctx->block->request_save_project_as++;
            }
            return true;
        }

        // save project shortcut (ctrl+s)
        if (ctx->controller->matches_keybind(IpcAction::SaveProject, wParam, ctrl_down, shift_down, alt_down) ||
            (ctrl_down && !shift_down && !alt_down && wParam == 'S')) {
            if (ctx->block && !was_down) {
                ctx->block->request_save_project++;
            }
            return true;
        }

        // export image as shortcut (ctrl+shift+e)
        if (ctx->controller->matches_keybind(IpcAction::ExportImageAs, wParam, ctrl_down, shift_down, alt_down) ||
            (ctrl_down && shift_down && !alt_down && wParam == 'E')) {
            if (ctx->block && !was_down) {
                ctx->block->request_export_image_as++;
            }
            return true;
        }

        // export image shortcut (ctrl+e)
        if (ctx->controller->matches_keybind(IpcAction::ExportImage, wParam, ctrl_down, shift_down, alt_down) ||
            (ctrl_down && !shift_down && !alt_down && wParam == 'E')) {
            if (ctx->block && !was_down) {
                ctx->block->request_export_image++;
            }
            return true;
        }

        // close tab shortcut (ctrl+w)
        if (ctrl_down && !shift_down && !alt_down && (wParam == 'W' || wParam == 'w')) {
            if (!was_down && ctx->custom_ui) {
                ctx->custom_ui->request_close_active_tab();
            }
            return true;
        }

        // cycle document tabs (ctrl+tab / ctrl+shift+tab)
        if (ctrl_down && !alt_down && wParam == VK_TAB) {
            if (!was_down && ctx->custom_ui) {
                ctx->custom_ui->request_cycle_tab(shift_down ? -1 : 1);
            }
            return true;
        }

        // open preferences (ctrl+,)
        if (ctrl_down && !shift_down && !alt_down && wParam == VK_OEM_COMMA) {
            if (!was_down && ctx->custom_ui) {
                ctx->custom_ui->open_prefs_modal();
            }
            return true;
        }

        // new blank image (ctrl+n)
        if (ctrl_down && !shift_down && !alt_down && (wParam == 'N' || wParam == 'n')) {
            if (!was_down && ctx->custom_ui) {
                ctx->custom_ui->open_new_image_modal();
            }
            return true;
        }

        // open image / project (ctrl+o)
        if (ctrl_down && !shift_down && !alt_down && (wParam == 'O' || wParam == 'o')) {
            if (!was_down && ctx->custom_ui) {
                ctx->custom_ui->request_open_image_dialog();
            }
            return true;
        }
    }

    uint32_t rw = ctx->gfx->get_render_width();
    uint32_t rh = ctx->gfx->get_render_height();
    uint32_t iw = ctx->active_image ? ctx->active_image->width : rw;
    uint32_t ih = ctx->active_image ? ctx->active_image->height : rh;

    bool handled = ctx->controller->handle_input(
        ctx->gfx->get_hwnd(),
        msg, wParam, lParam,
        rw, rh, iw, ih
    );

    if (handled) {
        // stamp idle timers so HUD appears only on actual active gestures
        if (ctx->block) {
            if (msg == WM_MOUSEWHEEL && !ctx->controller->is_lock_zoom()) {
                ctx->block->view_last_zoom_ms = GetTickCount64();
            }
            if (ctx->controller->is_rotating() || ctx->controller->is_rotate_locked_attempt()) {
                ctx->block->view_last_rotate_ms = GetTickCount64();
            }
            // sync native WndProc-driven changes into the SharedControlBlock so the addon
            // can still read them even with the overlay closed
            ctx->controller->sync_to_block(ctx->block);
            if (ctx->last_synced_xform_ver) {
                *ctx->last_synced_xform_ver = ctx->block->view_transform_version;
            }
        }
    } else {
        if (ctx->block && ctx->controller) {
            if (msg == WM_MOUSEWHEEL && ctx->controller->is_lock_zoom()) {
                // user tried to zoom while locked: light up ZoomHud showing zoom % and [LOCKED]
                ctx->block->view_last_zoom_ms = GetTickCount64();
            } else if ((msg == WM_RBUTTONDOWN || (msg == WM_LBUTTONDOWN && (GetAsyncKeyState(VK_MENU) & 0x8000)) ||
                        (msg == WM_KEYDOWN && (wParam == VK_LEFT || wParam == VK_RIGHT))) && ctx->controller->is_lock_rotate()) {
                // user tried to rotate while locked: show compass dial with [LOCKED]
                ctx->block->view_last_rotate_ms = GetTickCount64();
            }
        }
    }

    return handled;
}

#include "cli/cli_dispatcher.h"
#include <io.h>
#include <fcntl.h>

static void setup_cli_console() {
    bool has_parent_console = (AttachConsole(ATTACH_PARENT_PROCESS) != FALSE);

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE && GetFileType(hOut) != FILE_TYPE_UNKNOWN) {
        int fd = _open_osfhandle((intptr_t)hOut, _O_TEXT);
        if (fd >= 0) {
            _dup2(fd, _fileno(stdout));
            _close(fd);
            setvbuf(stdout, nullptr, _IONBF, 0);
        }
    } else if (has_parent_console) {
        FILE *fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stdout);
    }

    HANDLE hErr = GetStdHandle(STD_ERROR_HANDLE);
    if (hErr && hErr != INVALID_HANDLE_VALUE && GetFileType(hErr) != FILE_TYPE_UNKNOWN) {
        int fd = _open_osfhandle((intptr_t)hErr, _O_TEXT);
        if (fd >= 0) {
            _dup2(fd, _fileno(stderr));
            _close(fd);
            setvbuf(stderr, nullptr, _IONBF, 0);
        }
    } else if (has_parent_console) {
        FILE *fp = nullptr;
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }

    std::ios::sync_with_stdio(true);
    std::cout.clear();
    std::cerr.clear();
    std::wcout.clear();
    std::wcerr.clear();
}

static void register_host_path_in_registry() {
    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
        HKEY hKey = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\ShaderLab", 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hKey, L"ExecutablePath", 0, REG_SZ,
                           reinterpret_cast<const BYTE *>(exe_path),
                           static_cast<DWORD>((wcslen(exe_path) + 1) * sizeof(wchar_t)));

            fs::path parent = fs::path(exe_path).parent_path();
            std::wstring parent_str = parent.wstring();
            RegSetValueExW(hKey, L"InstallPath", 0, REG_SZ,
                           reinterpret_cast<const BYTE *>(parent_str.c_str()),
                           static_cast<DWORD>((parent_str.length() + 1) * sizeof(wchar_t)));
            RegCloseKey(hKey);
        }

        // Register shaderlab:// protocol handler under HKCU\Software\Classes\shaderlab
        HKEY hProto = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\shaderlab", 0, nullptr,
                            REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hProto, nullptr) == ERROR_SUCCESS) {
            const wchar_t protoDesc[] = L"URL:ShaderLab Protocol";
            RegSetValueExW(hProto, nullptr, 0, REG_SZ, reinterpret_cast<const BYTE *>(protoDesc), sizeof(protoDesc));
            RegSetValueExW(hProto, L"URL Protocol", 0, REG_SZ, reinterpret_cast<const BYTE *>(L""), sizeof(wchar_t));

            HKEY hCmd = nullptr;
            if (RegCreateKeyExW(hProto, L"shell\\open\\command", 0, nullptr,
                                REG_OPTION_NON_VOLATILE, KEY_WRITE, nullptr, &hCmd, nullptr) == ERROR_SUCCESS) {
                std::wstring cmd = L"\"" + std::wstring(exe_path) + L"\" \"%1\"";
                RegSetValueExW(hCmd, nullptr, 0, REG_SZ,
                               reinterpret_cast<const BYTE *>(cmd.c_str()),
                               static_cast<DWORD>((cmd.length() + 1) * sizeof(wchar_t)));
                RegCloseKey(hCmd);
            }
            RegCloseKey(hProto);
        }
    }
}

static int run_app(int argc, wchar_t **argv) {
    if (!argv || argc <= 0) return 1;

    // check if invoked with CLI commands (render, test-shader, depth, info, preset, help, etc.)
    if (CliDispatcher::should_run_cli(argc, argv)) {
        setup_cli_console();
        return CliDispatcher::dispatch(argc, argv);
    }

    register_host_path_in_registry();

    // set up shared memory mapping for IPC / ctl automation
    wchar_t shm_name[kMaxPathW] = {};
    make_shared_mem_name(shm_name, _countof(shm_name));
    std::wcout << L"[Host] Creating shared memory mapping: " << shm_name << L"\n";

    HANDLE hMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        sizeof(SharedControlBlock),
        shm_name
    );

    if (!hMap) {
        std::wcerr << L"[Host] CreateFileMappingW failed! Error: " << GetLastError() << L"\n";
        return 1;
    }

    auto *control_block = static_cast<SharedControlBlock *>(
        MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedControlBlock))
    );

    if (!control_block) {
        std::wcerr << L"[Host] MapViewOfFile failed! Error: " << GetLastError() << L"\n";
        CloseHandle(hMap);
        return 1;
    }

    ZeroMemory(control_block, sizeof(SharedControlBlock));
    control_block->magic = kIpcMagic;
    control_block->version = kIpcVersion;
    control_block->host_flags = HOST_FLAG_ALIVE;
    control_block->export_state = ExportState::Idle;
    control_block->export_settle_frames = 900;
    control_block->export_flags = EXPORT_FLAG_WYSIWYG | EXPORT_FLAG_UNSYNCED;
    control_block->view_zoom = 1.0f;
    control_block->fine_tune_vk = VK_SHIFT;
    set_host_status(control_block, L"Host initialized. Ready.");

    // ensure common/ dir exists next to ShaderLab.exe
    wchar_t exe_file_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_file_path, MAX_PATH) > 0) {
        fs::path common_dir = fs::path(exe_file_path).parent_path() / "common";
        std::error_code ec;
        if (!fs::exists(common_dir)) {
            fs::create_directories(common_dir, ec);
        }
    }

    // d3d11 + swapchain, sized to the work area, not the fixed 960x540 window
    RECT work_area = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work_area, 0);
    uint32_t screen_w = static_cast<uint32_t>(work_area.right - work_area.left);
    uint32_t screen_h = static_cast<uint32_t>(work_area.bottom - work_area.top);

    uint32_t init_w = (std::min)(1280u, screen_w > 0 ? screen_w : 1280u);
    uint32_t init_h = (std::min)(720u, screen_h > 0 ? screen_h : 720u);

    GfxDevice gfx;
    if (!gfx.initialize(L"ShaderLab", init_w, init_h, init_w, init_h)) {
        std::wcerr << L"[Host] Failed to initialize graphics device\n";
        UnmapViewOfFile(control_block);
        CloseHandle(hMap);
        return 1;
    }

    BlitRenderer blit;
    if (!blit.initialize(gfx.get_device())) {
        std::wcerr << L"[Host] Failed to initialize blit renderer\n";
        UnmapViewOfFile(control_block);
        CloseHandle(hMap);
        return 1;
    }

    ComPtr<ID3D11RasterizerState> scissor_rs;
    D3D11_RASTERIZER_DESC rs_desc = {};
    rs_desc.FillMode = D3D11_FILL_SOLID;
    rs_desc.CullMode = D3D11_CULL_NONE;
    rs_desc.ScissorEnable = TRUE;
    rs_desc.DepthClipEnable = TRUE;
    gfx.get_device()->CreateRasterizerState(&rs_desc, &scissor_rs);

    LoadedImage active_image;
    LoadedImage original_image;
    std::wstring display_image_name;
    std::wstring current_image_path;

    struct DocumentHistorySnapshot {
        std::string action_name;
        std::string coalesce_key;
        std::wstring file_path;
        LoadedImage image;
        LayerStack layer_stack;
        std::vector<ShaderLabEffect> effects;
        int selected_effect_idx = 0;
        std::vector<std::vector<ImVec2>> erase_strokes;
        EraseTool::DocumentState erase_state;
        uint32_t erase_step = 0;
        uint32_t erase_count = 0;
        bool depth_invert = false;
        bool live_depth_peek = false;
        bool master_bypass = false;
        float angle = 0.0f;
        bool flip_horizontal = false;
        bool flip_vertical = false;
        bool auto_scale_to_fit = true;
    };

    struct AppDocument {
        uint32_t id = 0;
        std::wstring file_path;
        std::wstring source_path;
        std::wstring project_path;
        std::wstring last_export_path;
        std::wstring display_name;
        LoadedImage image;
        LoadedImage original_image;
        LayerStack layer_stack;
        std::vector<DocumentHistorySnapshot> history_undo;
        std::vector<DocumentHistorySnapshot> history_redo;
        std::string active_coalesce_key;
        float zoom = 1.0f;
        float pan_x = 0.0f;
        float pan_y = 0.0f;
        float angle = 0.0f;
        bool flip_horizontal = false;
        bool flip_vertical = false;
        bool auto_scale_to_fit = true;
        bool viewport_initialized = false;
        std::vector<std::vector<ImVec2>> erase_strokes;
        std::vector<std::vector<std::vector<ImVec2>>> erase_undo_stack;
        std::vector<std::vector<std::vector<ImVec2>>> erase_redo_stack;
        EraseTool::DocumentState erase_state;
        std::vector<ShaderLabEffect> effects;
        int selected_effect_idx = 0;
        bool effects_initialized = false;
        bool depth_invert = false;
        bool live_depth_peek = false;
        bool master_bypass = false;
        std::string inpaint_status_text;
        std::string depth_status_text;
        bool is_dirty = false;
        uint32_t erase_step = 0;
        uint32_t erase_count = 0;
    };

    std::vector<AppDocument> app_documents;
    int active_doc_idx = -1;
    uint32_t next_doc_id = 1;

    ViewportController viewport;
    SettleDetector settle_detector;
    CustomUI custom_ui;
    EffectPipeline pipeline;
    LayerCompositor layer_compositor;
    gui::AppPreferences prefs;
    bool prefs_save_pending = false;
    std::chrono::steady_clock::time_point prefs_save_deadline{};
    bool confirmed_exit = false;

    uint32_t last_synced_xform_ver = 0;

    ViewportHookContext vp_ctx;
    vp_ctx.controller = &viewport;
    vp_ctx.gfx = &gfx;
    vp_ctx.active_image = &active_image;
    vp_ctx.block = control_block;
    vp_ctx.custom_ui = &custom_ui;
    vp_ctx.last_synced_xform_ver = &last_synced_xform_ver;

    custom_ui.initialize(gfx.get_hwnd(), gfx.get_device(), gfx.get_context());
    std::vector<ShaderLabEffect> default_effects = custom_ui.get_effects();
    for (auto &fx : default_effects) {
        fx.enabled = false;
    }
    custom_ui.set_effects(default_effects);

    fs::path repo_root = fs::current_path();
    if (exe_file_path[0] != L'\0') {
        fs::path probe = fs::path(exe_file_path).parent_path();
        for (int depth = 0; depth < 6 && !probe.empty(); ++depth) {
            std::error_code ec;
            if (fs::exists(probe / "tools" / "upscale" / "run_upscale.py", ec)) {
                repo_root = probe;
                break;
            }
            probe = probe.parent_path();
        }
    }
    UpscaleManager::get().initialize(repo_root);
    shaderlab::TextToolEngine::get().initialize();
    layer_compositor.initialize(gfx.get_device());

    gui::load_preferences_json(gfx.get_device(), prefs);
    gui::apply_preferences_theme(prefs);
    auto sync_prefs_to_renderers = [&]() {
        blit.set_display_settings(prefs.checker_size, prefs.checker_col_a, prefs.checker_col_b, prefs.col_apron_bg);
        gui::CheckerboardConfig cb_cfg;
        cb_cfg.checker_size = prefs.checker_size;
        for (int c = 0; c < 4; ++c) {
            cb_cfg.checker_color_a[c] = prefs.checker_col_a[c];
            cb_cfg.checker_color_b[c] = prefs.checker_col_b[c];
        }
        custom_ui.set_checkerboard_config(cb_cfg);
        custom_ui.set_tab_line_color(ImVec4(prefs.col_tab_line[0], prefs.col_tab_line[1], prefs.col_tab_line[2], prefs.col_tab_line[3]));
    };
    sync_prefs_to_renderers();

    clean_stale_workspace_on_startup();
    CustomUI::ViewportCallbacks ui_vp_cb;
    ui_vp_cb.is_panning = [](void *p) { return static_cast<ViewportHookContext *>(p)->controller->is_panning(); };
    ui_vp_cb.is_capturing = [](void *p) { return static_cast<ViewportHookContext *>(p)->controller->is_capturing(); };
    ui_vp_cb.handle_input = on_viewport_input_hook;
    ui_vp_cb.cancel_input = [](void *p) {
        auto *c = static_cast<ViewportHookContext *>(p);
        c->controller->cancel_interaction();
        if (c->block) {
            c->controller->sync_to_block(c->block);
            if (c->last_synced_xform_ver) *c->last_synced_xform_ver = c->block->view_transform_version;
        }
    };
    ui_vp_cb.set_space_pan = [](void *p, bool active) {
        static_cast<ViewportHookContext *>(p)->controller->set_space_pan_active(active);
    };
    ui_vp_cb.user_data = &vp_ctx;
    custom_ui.set_viewport_callbacks(ui_vp_cb);

    pipeline.initialize(gfx.get_device());
    custom_ui.set_effects(default_effects);

    struct AsyncShaderScanState {
        std::mutex mtx;
        std::vector<ShaderLabEffect> pending;
        std::atomic<bool> active{false};
        std::atomic<bool> cancel{false};
        std::atomic<bool> finished_event{false};
        std::atomic<int> done{0};
        std::atomic<int> total{0};
        std::thread worker;

        void start() {
            stop();
            cancel.store(false);
            finished_event.store(false);
            done.store(0);
            total.store(0);
            active.store(true);
            worker = std::thread([this]() {
                auto files = EffectPipeline::discover_shader_files();
                total.store(static_cast<int>(files.size()));
                for (const auto &p : files) {
                    if (cancel.load()) break;
                    ShaderLabEffect fx;
                    std::string err;
                    if (shaderlab::UniversalHlslParser::parse_shader_metadata_file(p, 1280, 720, fx, err)) {
                        std::lock_guard<std::mutex> lk(mtx);
                        pending.push_back(std::move(fx));
                    } else {
                        // Surface broken shaders as red error rows instead of silently dropping them
                        ShaderLabEffect broken_fx;
                        broken_fx.name = p.stem().string();
                        if (broken_fx.name.empty()) broken_fx.name = "Broken Shader";
                        broken_fx.file_path = wide_to_utf8(p.wstring());
                        broken_fx.enabled = false;
                        std::string ext = p.extension().string();
                        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        broken_fx.engine_type = (ext == ".shader") ? "Unity" : (ext == ".gdshader") ? "Godot" : (ext == ".hlsl") ? "HLSL" : "ReShade";
                        broken_fx.compile_error = err.empty() ? "Failed to parse shader file." : err;
                        std::lock_guard<std::mutex> lk(mtx);
                        pending.push_back(std::move(broken_fx));
                    }
                    done.fetch_add(1);
                }
                active.store(false);
                finished_event.store(true);
            });
        }

        void stop() {
            cancel.store(true);
            if (worker.joinable()) worker.join();
            std::lock_guard<std::mutex> lk(mtx);
            pending.clear();
            active.store(false);
        }

        ~AsyncShaderScanState() { stop(); }
    } async_shader_scan;
    async_shader_scan.start();
    shaderlab::ReShadeAddonHost::get().initialize(gfx.get_hwnd(), gfx.get_device(), gfx.get_context(), &custom_ui);
    shaderlab::ReShadeAddonHost::get().set_reload_callback([&]() {
        custom_ui.request_reload_shaders();
    });
    if (exe_file_path[0] != L'\0') {
        shaderlab::ReShadeAddonHost::get().scan_and_load_addons(fs::path(exe_file_path).parent_path());
    }
    gfx.add_input_hook(CustomUI::input_hook, &custom_ui);
    EraseTool::get().set_stage_callback(on_erase_stage_changed);

    if (gfx.is_warp()) {
        custom_ui.set_status_message("Warning: running on WARP software GPU fallback", true, 12.0f);
    }

    auto remove_doc_autosave_snapshot = [](uint32_t doc_id) {
        fs::path autosave_dir = host_log::get_config_dir() / L"autosave";
        fs::path snap_path = autosave_dir / (L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_doc_" + std::to_wstring(doc_id) + L".autosave");
        std::error_code aec;
        fs::remove(snap_path, aec);
    };

    // Detect stale .autosave recovery snapshots from dead PIDs (CORE-10)
    {
        fs::path autosave_dir = host_log::get_config_dir() / L"autosave";
        std::error_code aec;
        std::vector<fs::path> stale_snaps;
        if (fs::exists(autosave_dir, aec) && fs::is_directory(autosave_dir, aec)) {
            DWORD self_pid = GetCurrentProcessId();
            for (const auto &entry : fs::directory_iterator(autosave_dir, aec)) {
                if (!entry.is_regular_file(aec)) continue;
                std::wstring fname = entry.path().filename().wstring();
                if (entry.path().extension() == L".autosave" && fname.rfind(L"pid_", 0) == 0) {
                    DWORD pid = static_cast<DWORD>(_wcstoui64(fname.c_str() + 4, nullptr, 10));
                    if (pid != self_pid && !is_process_alive_pid(pid)) {
                        stale_snaps.push_back(entry.path());
                    }
                }
            }
        }
        if (!stale_snaps.empty()) {
            std::vector<gui::GuiManager::AutosaveRecoveryEntry> rec_entries;
            rec_entries.reserve(stale_snaps.size());
            for (const auto &sp : stale_snaps) {
                gui::GuiManager::AutosaveRecoveryEntry e;
                e.path = sp.wstring();
                e.label = wide_to_utf8(sp.filename().wstring());
                std::error_code sz_ec;
                e.size_bytes = fs::file_size(sp, sz_ec);
                rec_entries.push_back(std::move(e));
            }
            host_log::warn("Autosave", "Found " + std::to_string(stale_snaps.size()) + " recovery snapshot(s) from a previous session");
            custom_ui.set_autosave_recovery_entries(std::move(rec_entries));
        }
    }

    std::wcout << L"[Host] Graphics device initialized. Entering live render loop.\n";

    uint32_t last_preview_counter = 0;
    uint32_t last_request_toggle_fullscreen = 0;
    uint32_t settle_cap = 60;
    uint32_t export_canvas_w = 0;
    uint32_t export_canvas_h = 0;
    bool export_wysiwyg = true;
    bool export_use_active_doc = false;
    ViewportTransform export_transform = {};
    uint32_t flush_frames_remaining = 0;  // extra frames rendered after convergence detected
    uint32_t export_start_effects_ready = 0;
    bool export_effects_initialized = false;
    uint32_t export_reload_wait_frames = 0;
    uint32_t export_capture_wait_frames = 0;
    uint32_t export_loading_frames = 0;
    auto last_export_tick = std::chrono::steady_clock::now();

    auto sync_depth_to_ipc = [&]() {
        uint64_t srv_handle = reinterpret_cast<uint64_t>(gfx.get_depth_canvas_srv());
        if (control_block->depth_srv_ptr != srv_handle ||
            control_block->depth_width != gfx.get_render_width() ||
            control_block->depth_height != gfx.get_render_height() ||
            control_block->depth_valid != (active_image.has_depth ? 1u : 0u))
        {
            control_block->depth_srv_ptr = srv_handle;
            control_block->depth_width = gfx.get_render_width();
            control_block->depth_height = gfx.get_render_height();
            control_block->depth_far_plane = active_image.far_plane;
            control_block->depth_valid = active_image.has_depth ? 1u : 0u;
            control_block->depth_version++;
        }
    };

    std::wstring current_window_title = L"";
    auto update_window_title = [&](const std::wstring &new_title) {
        if (new_title != current_window_title) {
            current_window_title = new_title;
            HWND hwnd = gfx.get_hwnd();
            if (hwnd) {
                SetWindowTextW(hwnd, current_window_title.c_str());
            }
        }
    };

    auto sync_tabs_to_ui = [&]() {
        std::vector<CustomUI::DocumentTab> ui_tabs;
        for (size_t i = 0; i < app_documents.size(); ++i) {
            const auto &d = app_documents[i];
            CustomUI::DocumentTab t;
            t.id = d.id;
            t.file_path = d.file_path;
            t.display_name = d.display_name;
            t.width = d.image.width;
            t.height = d.image.height;
            t.has_depth = d.image.has_depth;
            t.is_dirty = d.is_dirty || !d.erase_strokes.empty();
            ui_tabs.push_back(t);
        }
        custom_ui.set_tabs(ui_tabs, active_doc_idx);
    };

    auto doc_stage_dir_key = [](uint32_t id) -> std::wstring {
        return L"doc_" + std::to_wstring(id);
    };

    auto find_doc_by_id = [&](uint32_t id) -> int {
        for (int i = 0; i < static_cast<int>(app_documents.size()); ++i) {
            if (app_documents[i].id == id) return i;
        }
        return -1;
    };

    auto find_doc_by_dir_key = [&](const std::wstring &dir_key) -> int {
        for (int i = 0; i < static_cast<int>(app_documents.size()); ++i) {
            std::wstring key = app_documents[i].erase_state.stage_dir_key.empty()
                ? doc_stage_dir_key(app_documents[i].id)
                : app_documents[i].erase_state.stage_dir_key;
            if (_wcsicmp(key.c_str(), dir_key.c_str()) == 0) return i;
        }
        return -1;
    };

    auto find_open_doc_by_path = [&](const std::wstring &path) -> int {
        if (path.empty()) return -1;
        for (int i = 0; i < static_cast<int>(app_documents.size()); ++i) {
            if ((!app_documents[i].file_path.empty() && _wcsicmp(app_documents[i].file_path.c_str(), path.c_str()) == 0) ||
                (!app_documents[i].source_path.empty() && _wcsicmp(app_documents[i].source_path.c_str(), path.c_str()) == 0)) {
                return i;
            }
        }
        return -1;
    };

    auto save_active_doc_state = [&](int idx) {
        if (idx < 0 || idx >= static_cast<int>(app_documents.size())) return;
        auto &doc = app_documents[idx];
        doc.image = active_image;
        doc.original_image = original_image;
        doc.file_path = current_image_path;
        doc.display_name = display_image_name;
        doc.zoom = viewport.get_transform().zoom;
        doc.pan_x = viewport.get_transform().pan_x;
        doc.pan_y = viewport.get_transform().pan_y;
        doc.angle = viewport.get_transform().angle;
        doc.erase_strokes = custom_ui.get_erase_strokes();
        doc.erase_undo_stack = custom_ui.get_erase_undo_stack();
        doc.erase_redo_stack = custom_ui.get_erase_redo_stack();
        if (EraseTool::get().get_stage_dir_key().empty()) {
            EraseTool::get().set_stage_dir_key(doc_stage_dir_key(doc.id));
        }
        EraseTool::get().save_document_state(doc.erase_state);
        doc.effects = custom_ui.get_effects();
        doc.selected_effect_idx = custom_ui.get_selected_effect_idx();
        doc.depth_invert = custom_ui.is_depth_invert();
        doc.live_depth_peek = custom_ui.is_live_depth_peek();
        doc.master_bypass = custom_ui.is_master_bypass_active();
        if (!custom_ui.is_inpaint_busy()) {
            doc.inpaint_status_text = custom_ui.get_inpaint_status_text();
        }
        if (!custom_ui.is_depth_busy()) {
            doc.depth_status_text = custom_ui.get_depth_status_text();
        }
        doc.erase_step = static_cast<uint32_t>(doc.erase_state.stage_idx);
        doc.erase_count = doc.erase_state.stages.empty() ? 0u : static_cast<uint32_t>(doc.erase_state.stages.size() - 1);
        doc.flip_horizontal = custom_ui.get_horizon_state().flip_horizontal;
        doc.flip_vertical = custom_ui.get_horizon_state().flip_vertical;
        doc.auto_scale_to_fit = custom_ui.get_horizon_state().auto_scale_to_fit;
        doc.is_dirty = doc.is_dirty || (doc.erase_step > 0) || !doc.erase_strokes.empty() || EraseTool::get().has_mask_edits();
    };

    auto sync_undo_redo_ui = [&]() {
        if (active_doc_idx < 0 || active_doc_idx >= static_cast<int>(app_documents.size())) {
            custom_ui.set_undo_redo_state(false, "", false, "");
            return;
        }
        const auto &d = app_documents[active_doc_idx];
        custom_ui.set_undo_redo_state(
            !d.history_undo.empty(),
            d.history_undo.empty() ? "" : d.history_undo.back().action_name,
            !d.history_redo.empty(),
            d.history_redo.empty() ? "" : d.history_redo.back().action_name
        );
    };

    auto capture_doc_snapshot = [&](AppDocument &doc, const std::string &action, const std::string &coalesce_key) {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()) && &doc == &app_documents[active_doc_idx]) {
            save_active_doc_state(active_doc_idx);
        }
        DocumentHistorySnapshot snap;
        snap.action_name = action;
        snap.coalesce_key = coalesce_key;
        snap.file_path = doc.file_path;
        snap.image = doc.image;
        snap.layer_stack = doc.layer_stack;
        // Release GPU handles inside snapshot so layers never alias live D3D11 textures updated in-place
        for (auto &l : snap.layer_stack.layers) {
            l.reset_gpu();
        }
        snap.effects = doc.effects;
        snap.selected_effect_idx = doc.selected_effect_idx;
        snap.erase_strokes = doc.erase_strokes;
        snap.erase_state = doc.erase_state;
        snap.erase_step = doc.erase_step;
        snap.erase_count = doc.erase_count;
        snap.depth_invert = doc.depth_invert;
        snap.live_depth_peek = doc.live_depth_peek;
        snap.master_bypass = doc.master_bypass;
        snap.angle = doc.angle;
        snap.flip_horizontal = doc.flip_horizontal;
        snap.flip_vertical = doc.flip_vertical;
        snap.auto_scale_to_fit = doc.auto_scale_to_fit;
        return snap;
    };

    auto push_doc_undo = [&](AppDocument &doc, const std::string &action, const std::string &coalesce_key = {}) {
        if (!coalesce_key.empty() && doc.active_coalesce_key == coalesce_key && !doc.history_undo.empty()) {
            doc.history_undo.back().action_name = action;
            doc.history_redo.clear();
            sync_undo_redo_ui();
            return;
        }
        DocumentHistorySnapshot snap = capture_doc_snapshot(doc, action, coalesce_key);
        doc.active_coalesce_key = coalesce_key;
        doc.history_undo.push_back(std::move(snap));
        doc.history_redo.clear();
        while (doc.history_undo.size() > 40) {
            doc.history_undo.erase(doc.history_undo.begin());
        }
        auto total_hist_bytes = [&]() {
            size_t total = 0;
            auto count_stack = [&](const std::vector<DocumentHistorySnapshot> &st) {
                for (const auto &s : st) {
                    for (const auto &l : s.layer_stack.layers) {
                        total += l.rgba_pixels.size();
                        if (l.texture) total += static_cast<size_t>(l.width) * static_cast<size_t>(l.height) * 4u;
                    }
                    total += s.image.depth_pixels.size() * sizeof(float);
                }
            };
            count_stack(doc.history_undo);
            count_stack(doc.history_redo);
            return total;
        };
        while (doc.history_undo.size() > 1 && total_hist_bytes() > 512ULL * 1024 * 1024) {
            doc.history_undo.erase(doc.history_undo.begin());
        }
        while (!doc.history_redo.empty() && total_hist_bytes() > 512ULL * 1024 * 1024) {
            doc.history_redo.erase(doc.history_redo.begin());
        }
        sync_undo_redo_ui();
    };

    auto restore_active_doc_state = [&](int idx, bool reset_viewport = false) {
        if (idx < 0 || idx >= static_cast<int>(app_documents.size())) {
            active_image.srv = nullptr;
            active_image.texture = nullptr;
            active_image.width = 0;
            active_image.height = 0;
            active_image.has_depth = false;
            active_image.depth_srv = nullptr;
            original_image = active_image;
            current_image_path.clear();
            display_image_name.clear();
            custom_ui.clear_pending_doc_requests();
            custom_ui.set_erase_strokes({}, {}, {});
            custom_ui.set_effects(default_effects);
            custom_ui.set_selected_effect_idx(0);
            custom_ui.set_depth_invert(false);
            custom_ui.set_live_depth_peek(false);
            custom_ui.set_master_bypass(false);
            custom_ui.set_inpaint_status_text("", false);
            custom_ui.set_depth_status_text("", false);
            custom_ui.set_depth_status(false, 0, 0, 1000.0f);
            EraseTool::DocumentState empty_erase_state;
            EraseTool::get().restore_document_state(empty_erase_state, gfx.get_device());
            if (control_block) {
                control_block->erase_history_step = 0;
                control_block->erase_history_count = 0;
                control_block->view_image_width = 0;
                control_block->view_image_height = 0;
                control_block->preview_path[0] = L'\0';
            }
            sync_depth_to_ipc();
            update_window_title(L"ShaderLab");
            return;
        }
        auto &doc = app_documents[idx];
        if (doc.erase_state.stage_dir_key.empty()) {
            doc.erase_state.stage_dir_key = doc_stage_dir_key(doc.id);
        }
        active_image = doc.image;
        original_image = doc.original_image;
        current_image_path = doc.file_path;
        display_image_name = doc.display_name;

        custom_ui.clear_pending_doc_requests();
        custom_ui.set_erase_strokes(doc.erase_strokes, doc.erase_undo_stack, doc.erase_redo_stack);
        EraseTool::get().restore_document_state(doc.erase_state, gfx.get_device());
        custom_ui.set_effects(doc.effects.empty() ? default_effects : doc.effects);
        custom_ui.set_selected_effect_idx(doc.selected_effect_idx);
        custom_ui.set_depth_invert(doc.depth_invert);
        custom_ui.set_live_depth_peek(doc.live_depth_peek);
        custom_ui.set_master_bypass(doc.master_bypass);

        bool this_doc_erasing = EraseTool::get().is_processing() &&
            (_wcsicmp(EraseTool::get().get_processing_dir_key().c_str(), doc.erase_state.stage_dir_key.c_str()) == 0);
        custom_ui.set_inpaint_status_text(
            this_doc_erasing ? EraseTool::get().get_status() : doc.inpaint_status_text,
            this_doc_erasing
        );
        custom_ui.set_depth_status_text(doc.depth_status_text, false);
        custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
        if (control_block) {
            control_block->erase_history_step = static_cast<uint32_t>(EraseTool::get().get_current_erase_step());
            control_block->erase_history_count = static_cast<uint32_t>(EraseTool::get().get_total_erase_steps());
            doc.erase_step = control_block->erase_history_step;
            doc.erase_count = control_block->erase_history_count;
            wcsncpy_s(control_block->preview_path, kMaxPathW, doc.file_path.c_str(), _TRUNCATE);
        }

        if (reset_viewport || !doc.viewport_initialized) {
            viewport.zoom_fit(active_image.width, active_image.height);
            doc.viewport_initialized = true;
            doc.zoom = viewport.get_transform().zoom;
            doc.pan_x = viewport.get_transform().pan_x;
            doc.pan_y = viewport.get_transform().pan_y;
            doc.angle = viewport.get_transform().angle;
        } else {
            ViewportTransform xf = viewport.get_transform();
            xf.zoom = doc.zoom;
            xf.pan_x = doc.pan_x;
            xf.pan_y = doc.pan_y;
            xf.angle = doc.angle;
            viewport.set_transform(xf);
        }
        custom_ui.sync_viewport_angle(viewport.get_transform().angle);
        custom_ui.get_crop_state().reset(active_image.width, active_image.height);
        if (const auto *al = doc.layer_stack.active_layer(); al && al->is_text_layer) {
            shaderlab::TextToolEngine::get().sync_settings_from_layer(*al);
        }
        if (control_block) {
            wcsncpy_s(control_block->active_project_path, kMaxPathW, doc.project_path.c_str(), _TRUNCATE);
            control_block->project_dirty = doc.is_dirty ? 1u : 0u;
        }

        control_block->view_image_width = active_image.width;
        control_block->view_image_height = active_image.height;
        control_block->depth_far_plane = active_image.far_plane;
        control_block->depth_valid = active_image.has_depth ? 1u : 0u;
        sync_depth_to_ipc();

        std::wstring depth_info = active_image.has_depth ? (L" [Depth Active, F=" + std::to_wstring(static_cast<int>(active_image.far_plane)) + L"]") : L"";
        update_window_title(L"ShaderLab - [" + display_image_name + L"] (" + std::to_wstring(active_image.width) + L"x" + std::to_wstring(active_image.height) + L")" + depth_info);
        custom_ui.get_horizon_state().flip_horizontal = doc.flip_horizontal;
        custom_ui.get_horizon_state().flip_vertical = doc.flip_vertical;
        custom_ui.get_horizon_state().auto_scale_to_fit = doc.auto_scale_to_fit;
        sync_undo_redo_ui();
    };

    auto apply_doc_snapshot = [&](AppDocument &doc, const DocumentHistorySnapshot &snap) {
        const uint32_t prev_w = doc.image.width;
        const uint32_t prev_h = doc.image.height;
        doc.file_path = snap.file_path;
        doc.image = snap.image;
        doc.layer_stack = snap.layer_stack;
        for (auto &l : doc.layer_stack.layers) {
            l.reset_gpu();
            l.mark_dirty();
            l.sync_to_gpu(gfx.get_device(), gfx.get_context());
        }
        doc.effects = snap.effects;
        doc.selected_effect_idx = snap.selected_effect_idx;
        doc.erase_strokes = snap.erase_strokes;
        doc.erase_state = snap.erase_state;
        doc.erase_step = snap.erase_step;
        doc.erase_count = snap.erase_count;
        doc.depth_invert = snap.depth_invert;
        doc.live_depth_peek = snap.live_depth_peek;
        doc.master_bypass = snap.master_bypass;
        doc.angle = snap.angle;
        doc.flip_horizontal = snap.flip_horizontal;
        doc.flip_vertical = snap.flip_vertical;
        doc.auto_scale_to_fit = snap.auto_scale_to_fit;
        doc.active_coalesce_key.clear();
        doc.is_dirty = true;
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()) && &doc == &app_documents[active_doc_idx]) {
            const bool dim_changed = (prev_w != doc.image.width || prev_h != doc.image.height);
            restore_active_doc_state(active_doc_idx, dim_changed);
            sync_tabs_to_ui();
        }
    };

    auto perform_doc_undo = [&]() {
        if (active_doc_idx < 0 || active_doc_idx >= static_cast<int>(app_documents.size())) return;
        auto &doc = app_documents[active_doc_idx];
        if (doc.history_undo.empty()) return;
        DocumentHistorySnapshot target = std::move(doc.history_undo.back());
        doc.history_undo.pop_back();
        DocumentHistorySnapshot redo_snap = capture_doc_snapshot(doc, target.action_name, "");
        doc.history_redo.push_back(std::move(redo_snap));
        apply_doc_snapshot(doc, target);
    };

    auto perform_doc_redo = [&]() {
        if (active_doc_idx < 0 || active_doc_idx >= static_cast<int>(app_documents.size())) return;
        auto &doc = app_documents[active_doc_idx];
        if (doc.history_redo.empty()) return;
        DocumentHistorySnapshot target = std::move(doc.history_redo.back());
        doc.history_redo.pop_back();
        DocumentHistorySnapshot undo_snap = capture_doc_snapshot(doc, target.action_name, "");
        doc.history_undo.push_back(std::move(undo_snap));
        apply_doc_snapshot(doc, target);
    };

    auto add_or_open_document = [&](const std::wstring &path, LoadedImage &&loaded, bool is_project = false, uint32_t preallocated_id = 0, const std::wstring &source_path = L"") {
        (void)is_project;
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            save_active_doc_state(active_doc_idx);
        }

        int existing_idx = find_open_doc_by_path(source_path.empty() ? path : source_path);
        if (existing_idx < 0) {
            existing_idx = find_open_doc_by_path(path);
        }
        if (existing_idx >= 0) {
            active_doc_idx = existing_idx;
            restore_active_doc_state(active_doc_idx, false);
            custom_ui.select_tab(active_doc_idx);
            sync_tabs_to_ui();
            return;
        }

        AppDocument doc;
        doc.id = (preallocated_id != 0) ? preallocated_id : next_doc_id++;
        doc.file_path = path;
        doc.source_path = source_path;
        std::wstring name_src = source_path.empty() ? path : source_path;
        doc.display_name = fs::path(name_src).filename().wstring();
        if (doc.display_name.empty()) {
            doc.display_name = L"Untitled-" + std::to_wstring(doc.id);
        }
        doc.image = std::move(loaded);
        doc.original_image = doc.image;
        if (doc.image.texture && doc.layer_stack.layers.empty()) {
            std::vector<uint8_t> bg_rgba;
            uint32_t bg_w = 0, bg_h = 0;
            if (lifecycle_ops::readback_texture_rgba(gfx.get_device(), gfx.get_context(), doc.image.texture.Get(), bg_rgba, bg_w, bg_h, false)) {
                doc.layer_stack.clear();
                doc.layer_stack.add_layer_from_rgba("Background", bg_w, bg_h, bg_rgba.data(), bg_rgba.size(), gfx.get_device(), true);
            }
        }
        doc.effects = default_effects;
        doc.selected_effect_idx = 0;
        doc.effects_initialized = true;
        doc.depth_invert = false;
        doc.live_depth_peek = false;
        doc.master_bypass = false;
        doc.viewport_initialized = false;
        doc.is_dirty = false;
        doc.erase_step = 0;
        doc.erase_count = 0;
        doc.erase_state.stage_dir_key = doc_stage_dir_key(doc.id);

        app_documents.push_back(std::move(doc));
        active_doc_idx = static_cast<int>(app_documents.size()) - 1;
        restore_active_doc_state(active_doc_idx, true);
        custom_ui.select_tab(active_doc_idx);
        sync_tabs_to_ui();
    };

    auto open_image_path_as_tab = [&](const std::wstring &orig_path, bool update_ipc = true) -> bool {
        std::error_code exist_ec;
        if (orig_path.empty() || !fs::exists(orig_path, exist_ec)) return false;

        int existing_idx = find_open_doc_by_path(orig_path);
        if (existing_idx >= 0) {
            if (active_doc_idx != existing_idx) {
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    save_active_doc_state(active_doc_idx);
                }
                active_doc_idx = existing_idx;
                restore_active_doc_state(active_doc_idx, false);
                custom_ui.select_tab(active_doc_idx);
                sync_tabs_to_ui();
            }
            if (update_ipc && control_block) {
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    wcsncpy_s(control_block->preview_path, kMaxPathW, app_documents[active_doc_idx].file_path.c_str(), _TRUNCATE);
                }
                control_block->view_image_width = active_image.width;
                control_block->view_image_height = active_image.height;
                sync_depth_to_ipc();
            }
            return true;
        }

        uint32_t alloc_id = next_doc_id++;
        std::wstring doc_key = doc_stage_dir_key(alloc_id);
        std::wstring work_path = prepare_working_copy(orig_path, doc_key);
        LoadedImage new_preview;
        if (!ImageLoader::load_from_file(gfx.get_device(), work_path.c_str(), new_preview)) {
            remove_doc_workspace_dir(doc_key);
            std::wstring err = !new_preview.error_msg.empty()
                ? new_preview.error_msg
                : (L"Failed to load image: " + fs::path(orig_path).filename().wstring());
            set_host_status(control_block, err);
            custom_ui.set_status_message(wide_to_utf8(err), true, 6.0f);
            return false;
        }

        add_or_open_document(work_path, std::move(new_preview), false, alloc_id, orig_path);
        if (update_ipc && control_block) {
            if (orig_path != work_path) {
                wcsncpy_s(control_block->dropped_file_path, kMaxPathW, orig_path.c_str(), _TRUNCATE);
                control_block->dropped_file_counter++;
            }
            wcsncpy_s(control_block->preview_path, kMaxPathW, work_path.c_str(), _TRUNCATE);
            control_block->active_project_path[0] = L'\0';
            control_block->project_dirty = 0;
            control_block->active_project_version++;
            control_block->view_image_width = active_image.width;
            control_block->view_image_height = active_image.height;
            sync_depth_to_ipc();
        }
        custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
        std::wstring depth_info = active_image.has_depth ? (L" [Depth Active, F=" + std::to_wstring(static_cast<int>(active_image.far_plane)) + L"]") : L" [2D]";
        set_host_status(control_block, L"Loaded: " + display_image_name +
                        L" (" + std::to_wstring(active_image.width) + L"x" + std::to_wstring(active_image.height) + L")" + depth_info);
        update_window_title(L"ShaderLab - " + display_image_name);
        return true;
    };

    std::function<bool(int, bool, const std::wstring &)> do_save_project_fn;

    enum class PendingTabCloseMode { None = 0, Single, Others, All };
    struct PendingTabCloseState {
        PendingTabCloseMode mode = PendingTabCloseMode::None;
        uint32_t target_doc_id = 0;
        bool modal_open_req = false;
    } pending_tab_close;

    auto is_headless_or_hidden = [&]() -> bool {
        if (GetEnvironmentVariableW(L"SHADERLAB_HEADLESS", nullptr, 0) > 0) return true;
        HWND hwnd = gfx.get_hwnd();
        return !hwnd || !IsWindowVisible(hwnd);
    };

    auto close_document = [&](int idx, bool force = false) -> bool {
        if (idx < 0 || idx >= static_cast<int>(app_documents.size())) return false;
        save_active_doc_state(active_doc_idx);
        auto &doc = app_documents[idx];
        if (!force && doc.is_dirty) {
            if (is_headless_or_hidden()) {
                host_log::warn_w("Host", L"Closing unsaved document in headless/hidden mode: " + doc.display_name);
            } else {
                pending_tab_close.mode = PendingTabCloseMode::Single;
                pending_tab_close.target_doc_id = doc.id;
                pending_tab_close.modal_open_req = true;
                return false;
            }
        }

        std::wstring closed_doc_key = doc_stage_dir_key(doc.id);
        std::wstring closed_stage_key = doc.erase_state.stage_dir_key.empty() ? closed_doc_key : doc.erase_state.stage_dir_key;
        remove_doc_autosave_snapshot(doc.id);
        app_documents.erase(app_documents.begin() + idx);
        remove_doc_workspace_dir(closed_doc_key);
        if (!(EraseTool::get().is_processing() &&
              _wcsicmp(EraseTool::get().get_processing_dir_key().c_str(), closed_stage_key.c_str()) == 0)) {
            EraseTool::remove_stage_cache_dir(closed_stage_key);
        }

        if (app_documents.empty()) {
            active_doc_idx = -1;
            restore_active_doc_state(-1, false);
        } else {
            if (active_doc_idx >= static_cast<int>(app_documents.size())) {
                active_doc_idx = static_cast<int>(app_documents.size()) - 1;
            } else if (active_doc_idx > idx) {
                active_doc_idx--;
            }
            restore_active_doc_state(active_doc_idx, false);
            custom_ui.select_tab(active_doc_idx);
        }
        sync_tabs_to_ui();
        return true;
    };

    auto close_other_documents = [&](int keep_idx) {
        if (keep_idx < 0 || keep_idx >= static_cast<int>(app_documents.size())) return;
        save_active_doc_state(active_doc_idx);
        const uint32_t keep_id = app_documents[keep_idx].id;
        bool any_dirty = false;
        for (int i = 0; i < static_cast<int>(app_documents.size()); ++i) {
            if (i != keep_idx && app_documents[i].is_dirty) {
                any_dirty = true;
                break;
            }
        }
        if (any_dirty && !is_headless_or_hidden()) {
            pending_tab_close.mode = PendingTabCloseMode::Others;
            pending_tab_close.target_doc_id = keep_id;
            pending_tab_close.modal_open_req = true;
            return;
        }
        for (int i = static_cast<int>(app_documents.size()) - 1; i >= 0; --i) {
            if (app_documents[i].id == keep_id) continue;
            close_document(i, true);
        }
    };

    auto close_all_documents = [&]() {
        save_active_doc_state(active_doc_idx);
        bool any_dirty = false;
        for (const auto &d : app_documents) {
            if (d.is_dirty) {
                any_dirty = true;
                break;
            }
        }
        if (any_dirty && !is_headless_or_hidden()) {
            pending_tab_close.mode = PendingTabCloseMode::All;
            pending_tab_close.target_doc_id = 0;
            pending_tab_close.modal_open_req = true;
            return;
        }
        for (int i = static_cast<int>(app_documents.size()) - 1; i >= 0; --i) {
            close_document(i, true);
        }
    };

    auto duplicate_document = [&](int idx) {
        if (idx < 0 || idx >= static_cast<int>(app_documents.size())) return;
        save_active_doc_state(active_doc_idx);
        AppDocument copy = app_documents[idx];
        copy.id = next_doc_id++;
        copy.display_name = copy.display_name + L" (Copy)";
        copy.source_path.clear();
        copy.project_path.clear();
        for (auto &layer : copy.layer_stack.layers) {
            layer.reset_gpu();
            layer.sync_to_gpu(gfx.get_device(), gfx.get_context());
        }
        std::wstring old_key = app_documents[idx].erase_state.stage_dir_key.empty()
            ? doc_stage_dir_key(app_documents[idx].id)
            : app_documents[idx].erase_state.stage_dir_key;
        std::wstring new_key = doc_stage_dir_key(copy.id);
        if (!copy.file_path.empty() && fs::exists(copy.file_path) && !is_erase_stage_path(copy.file_path)) {
            copy.file_path = prepare_working_copy(copy.file_path, new_key);
        }
        EraseTool::copy_stage_cache_dir(old_key, new_key, copy.erase_state);
        if (!copy.file_path.empty() && !is_erase_stage_path(copy.erase_state.base_img)) {
            copy.erase_state.base_img = copy.file_path;
        }
        app_documents.push_back(std::move(copy));
        active_doc_idx = static_cast<int>(app_documents.size()) - 1;
        restore_active_doc_state(active_doc_idx, false);
        custom_ui.select_tab(active_doc_idx);
        sync_tabs_to_ui();
    };

    auto update_doc_layer0_from_image = [&](AppDocument &tdoc, const LoadedImage &img) {
        if (!img.texture) return;
        std::vector<uint8_t> rgba;
        uint32_t w = 0, h = 0;
        if (!lifecycle_ops::readback_texture_rgba(gfx.get_device(), gfx.get_context(), img.texture.Get(), rgba, w, h, false)) {
            return;
        }
        if (tdoc.layer_stack.layers.empty()) {
            tdoc.layer_stack.add_layer_from_rgba("Background", w, h, rgba.data(), rgba.size(), gfx.get_device(), true);
        } else {
            auto &base = tdoc.layer_stack.layers.front();
            base.width = w;
            base.height = h;
            base.rgba_pixels = std::move(rgba);
            base.mark_dirty();
            base.sync_to_gpu(gfx.get_device(), gfx.get_context());
            tdoc.layer_stack.doc_width = w;
            tdoc.layer_stack.doc_height = h;
        }
    };

    auto sync_active_text_layer_settings = [&]() {
        if (active_doc_idx < 0 || active_doc_idx >= static_cast<int>(app_documents.size())) return;
        if (const auto *al = app_documents[active_doc_idx].layer_stack.active_layer(); al && al->is_text_layer) {
            shaderlab::TextToolEngine::get().sync_settings_from_layer(*al);
        }
    };

    auto resolve_doc_base_srv = [&](AppDocument &tdoc, float frame_dt) -> ID3D11ShaderResourceView * {
        ID3D11ShaderResourceView *base_srv = tdoc.image.srv.Get();
        if (tdoc.layer_stack.layers.empty() || tdoc.layer_stack.doc_width == 0 || tdoc.layer_stack.doc_height == 0) {
            return base_srv;
        }
        if (tdoc.layer_stack.layers.size() == 1) {
            auto &only = tdoc.layer_stack.layers.front();
            bool has_enabled_layer_fx = false;
            if (!custom_ui.is_master_bypass_active()) {
                for (const auto &efx : only.effects) {
                    if (efx.enabled) { has_enabled_layer_fx = true; break; }
                }
            }
            if (only.visible &&
                only.blend_mode == gui::BlendMode::Normal &&
                std::abs(only.opacity - 1.0f) <= 1e-4f &&
                std::abs(only.offset_x) <= 1e-4f &&
                std::abs(only.offset_y) <= 1e-4f &&
                std::abs(only.rotation_deg) <= 1e-4f &&
                std::abs(only.scale_x - 1.0f) <= 1e-4f &&
                std::abs(only.scale_y - 1.0f) <= 1e-4f &&
                only.width == tdoc.layer_stack.doc_width &&
                only.height == tdoc.layer_stack.doc_height &&
                !has_enabled_layer_fx) {
                if (only.gpu_dirty || !only.srv) {
                    only.sync_to_gpu(gfx.get_device(), gfx.get_context());
                }
                if (only.srv) {
                    return only.srv.Get();
                }
            }
        }
        auto layer_filter = [&](DocumentLayer &layer, ID3D11ShaderResourceView *src_srv) -> ID3D11ShaderResourceView * {
            if (custom_ui.is_master_bypass_active() || layer.effects.empty() || !src_srv) return src_srv;
            return pipeline.process(
                gfx.get_context(),
                src_srv,
                layer.width,
                layer.height,
                layer.effects,
                tdoc.image.has_depth ? tdoc.image.depth_srv.Get() : nullptr,
                frame_dt
            );
        };
        if (auto *comp = layer_compositor.composite_stack(
                gfx.get_context(),
                tdoc.layer_stack.doc_width,
                tdoc.layer_stack.doc_height,
                tdoc.layer_stack.layers,
                layer_filter)) {
            base_srv = comp;
        } else {
            static bool s_warned_comp_null = false;
            if (!s_warned_comp_null) {
                s_warned_comp_null = true;
                host_log::warn("Compositor", "composite_stack returned null");
            }
        }
        return base_srv;
    };

    auto render_doc_composite_srv = [&](AppDocument &tdoc, float frame_dt) -> ID3D11ShaderResourceView * {
        ID3D11ShaderResourceView *base_srv = resolve_doc_base_srv(tdoc, frame_dt);
        if (!base_srv || custom_ui.is_master_bypass_active()) {
            return base_srv;
        }
        const uint32_t w = tdoc.layer_stack.doc_width > 0 ? tdoc.layer_stack.doc_width : tdoc.image.width;
        const uint32_t h = tdoc.layer_stack.doc_height > 0 ? tdoc.layer_stack.doc_height : tdoc.image.height;
        const auto &fx_list = (&tdoc == (active_doc_idx >= 0 ? &app_documents[active_doc_idx] : nullptr))
            ? custom_ui.get_effects()
            : tdoc.effects;
        return pipeline.process(
            gfx.get_context(),
            base_srv,
            w,
            h,
            fx_list,
            tdoc.image.has_depth ? tdoc.image.depth_srv.Get() : nullptr,
            frame_dt
        );
    };

    struct TempFileCleanup {
        fs::path path;
        ~TempFileCleanup() {
            if (!path.empty()) {
                std::error_code ec;
                fs::remove(path, ec);
            }
        }
    };

    struct ProjectSnapshotPayload {
        project_file::ViewportState vs;
        project_file::DepthState ds;
        std::vector<project_file::SerializedLayerEntry> layers;
        project_file::ExtraProjectState extra;
        std::vector<uint8_t> preset_ini;
        uint32_t canvas_w = 0;
        uint32_t canvas_h = 0;
        TempFileCleanup temp_depth_cleanup;
    };

    auto build_project_snapshot_payload = [&](const AppDocument &doc, const wchar_t *temp_depth_prefix, ProjectSnapshotPayload &out, std::string &out_err) -> bool {
        out.vs.zoom = doc.zoom;
        out.vs.angle = doc.angle;
        out.vs.pan[0] = doc.pan_x;
        out.vs.pan[1] = doc.pan_y;
        out.vs.is_fullscreen = gfx.is_fullscreen();
        out.vs.lock_pan = viewport.is_lock_pan();
        out.vs.lock_zoom = viewport.is_lock_zoom();
        out.vs.lock_rot = viewport.is_lock_rotate();

        out.ds.has_depth = doc.image.has_depth;
        out.ds.far_plane = doc.image.far_plane;
        if (out.ds.has_depth && !doc.image.depth_pixels.empty() && doc.image.depth_width > 0 && doc.image.depth_height > 0) {
            fs::path ws_dir = get_workspace_root();
            if (!ws_dir.empty()) {
                std::error_code dec;
                fs::create_directories(ws_dir, dec);
                fs::path temp_depth_sidecar = ws_dir / (std::wstring(temp_depth_prefix) + std::to_wstring(doc.id) + L".sldepth");
                SidecarDepthHeader sh = {};
                sh.width = doc.image.depth_width;
                sh.height = doc.image.depth_height;
                sh.encoding = 0; // R32F lossless
                sh.far_plane_used = doc.image.far_plane > 0.0f ? doc.image.far_plane : 1000.0f;
                sh.flags = kSidecarFlagValid;
                sh.raw_byte_size = static_cast<uint32_t>(doc.image.depth_pixels.size() * sizeof(float));
                std::string d_err;
                if (depth_file::write_sidecar(wide_to_utf8(temp_depth_sidecar.wstring()), sh, doc.image.depth_pixels.data(), doc.image.depth_pixels.size(), d_err)) {
                    out.ds.depth_sidecar_path = temp_depth_sidecar.wstring();
                    out.temp_depth_cleanup.path = temp_depth_sidecar;
                } else {
                    host_log::warn("Project", "Failed to write temp depth sidecar: " + d_err);
                }
            }
        }
        if (out.ds.has_depth && out.ds.depth_sidecar_path.empty() && !doc.file_path.empty()) {
            fs::path sidecar = fs::path(doc.file_path);
            sidecar.replace_extension(L".sldepth");
            std::error_code dec;
            if (fs::exists(sidecar, dec)) out.ds.depth_sidecar_path = sidecar.wstring();
        }

        out.layers.clear();
        out.layers.reserve(doc.layer_stack.layers.size());
        for (const auto &layer : doc.layer_stack.layers) {
            project_file::SerializedLayerEntry entry;
            entry.id = layer.id;
            entry.name = layer.name;
            entry.type = layer.is_text_layer ? 1 : 0;
            entry.visible = layer.visible;
            entry.blend_mode = static_cast<int>(layer.blend_mode);
            entry.opacity = layer.opacity;
            entry.fill_opacity = layer.fill_opacity;
            entry.offset_x = layer.offset_x;
            entry.offset_y = layer.offset_y;
            entry.rotation_deg = layer.rotation_deg;
            entry.scale_x = layer.scale_x;
            entry.scale_y = layer.scale_y;
            entry.lock_alpha = layer.lock_alpha;
            entry.lock_pixels = layer.lock_pixels;
            entry.lock_position = layer.lock_position;
            entry.width = layer.width;
            entry.height = layer.height;
            if (!layer.rgba_pixels.empty() && layer.width > 0 && layer.height > 0) {
                if (!lifecycle_ops::encode_rgba_to_png_bytes(layer.rgba_pixels.data(), layer.width, layer.height, entry.png_bytes)) {
                    out_err = "Failed to encode layer PNG bytes for layer '" + layer.name + "'";
                    return false;
                }
            }
            if (layer.is_text_layer) {
                entry.text_utf8 = wide_to_utf8(layer.text_content);
                entry.font_family = wide_to_utf8(layer.font_family);
                entry.font_size = layer.font_size;
                for (int c = 0; c < 4; ++c) {
                    entry.text_color[c] = layer.text_color[c];
                    entry.stroke_color[c] = layer.stroke_color[c];
                    entry.shadow_color[c] = layer.shadow_color[c];
                }
                entry.text_align = layer.text_align;
                entry.font_bold = layer.font_bold;
                entry.font_italic = layer.font_italic;
                entry.font_underline = layer.font_underline;
                entry.font_strikethrough = layer.font_strikethrough;
                entry.line_spacing = layer.line_spacing;
                entry.tracking = layer.tracking;
                entry.stroke_width = layer.stroke_width;
                entry.shadow_enabled = layer.shadow_enabled;
                entry.shadow_offset_x = layer.shadow_offset_x;
                entry.shadow_offset_y = layer.shadow_offset_y;
                entry.shadow_blur = layer.shadow_blur;
            }
            if (!layer.effects.empty()) {
                auto ini_bytes = lifecycle_ops::serialize_effects_to_preset_ini(layer.effects);
                entry.effects_ini.assign(ini_bytes.begin(), ini_bytes.end());
            }
            out.layers.push_back(std::move(entry));
        }

        out.canvas_w = doc.layer_stack.doc_width > 0 ? doc.layer_stack.doc_width : doc.image.width;
        out.canvas_h = doc.layer_stack.doc_height > 0 ? doc.layer_stack.doc_height : doc.image.height;

        out.extra = {};
        out.extra.flip_horizontal = doc.flip_horizontal;
        out.extra.flip_vertical = doc.flip_vertical;
        out.extra.depth_invert = doc.depth_invert;
        out.extra.master_bypass = doc.master_bypass;
        out.extra.erase_mask = doc.erase_state.mask;
        out.extra.erase_mask_w = doc.erase_state.mask_w;
        out.extra.erase_mask_h = doc.erase_state.mask_h;
        out.extra.erase_stage_idx = doc.erase_state.stage_idx;
        out.extra.erase_base_img = doc.erase_state.base_img;
        for (const auto &es : doc.erase_state.stages) {
            out.extra.erase_stages.push_back({ es.img, es.sidecar });
        }

        out.preset_ini = lifecycle_ops::serialize_effects_to_preset_ini(doc.effects);
        return true;
    };

    auto do_save_project = [&](int doc_idx, bool force_save_as, const std::wstring &explicit_path = L"") -> bool {
        if (doc_idx < 0 || doc_idx >= static_cast<int>(app_documents.size())) return false;
        save_active_doc_state(active_doc_idx);
        auto &doc = app_documents[doc_idx];

        ProjectSnapshotPayload payload;
        std::string payload_err;
        if (!build_project_snapshot_payload(doc, L"save_depth_", payload, payload_err)) {
            host_log::error("Project", payload_err);
            set_host_status(control_block, L"Save failed: " + utf8_to_wide(payload_err));
            custom_ui.set_status_message("Save failed: " + payload_err, true, 6.0f);
            return false;
        }

        std::wstring proj_path = !explicit_path.empty() ? explicit_path : doc.project_path;
        bool use_force_as = explicit_path.empty() && (force_save_as || proj_path.empty());
        std::error_code src_ec;
        std::wstring src_img = (!doc.file_path.empty() && fs::exists(doc.file_path, src_ec)) ? doc.file_path : doc.source_path;
        std::wstring stem = fs::path(doc.display_name.empty() ? L"ShaderLab_Project" : doc.display_name).stem().wstring();

        std::wstring err;
        if (!lifecycle_ops::execute_save_project_archive(
                gfx.get_hwnd(),
                proj_path,
                use_force_as,
                src_img,
                doc.effects,
                payload.vs,
                payload.ds,
                payload.layers,
                payload.canvas_w,
                payload.canvas_h,
                doc.layer_stack.active_index,
                stem,
                err,
                &payload.extra)) {
            if (!err.empty()) {
                set_host_status(control_block, L"Save failed: " + err);
                custom_ui.set_status_message("Save failed: " + wide_to_utf8(err), true);
            }
            return false;
        }

        doc.project_path = proj_path;
        doc.is_dirty = false;
        remove_doc_autosave_snapshot(doc.id);
        if (control_block && doc_idx == active_doc_idx) {
            wcsncpy_s(control_block->active_project_path, kMaxPathW, proj_path.c_str(), _TRUNCATE);
            control_block->project_dirty = 0;
            control_block->active_project_version++;
        }
        sync_tabs_to_ui();
        set_host_status(control_block, L"Saved project: " + fs::path(proj_path).filename().wstring());
        return true;
    };
    do_save_project_fn = do_save_project;

    auto do_export_image = [&](int doc_idx, bool force_export_as, const std::wstring &explicit_path = L"") -> bool {
        if (doc_idx < 0 || doc_idx >= static_cast<int>(app_documents.size())) return false;
        auto &doc = app_documents[doc_idx];
        ID3D11ShaderResourceView *final_srv = render_doc_composite_srv(doc, 1.0f / 60.0f);
        if (!final_srv) return false;
        ComPtr<ID3D11Resource> res;
        final_srv->GetResource(&res);
        ComPtr<ID3D11Texture2D> tex;
        if (FAILED(res.As(&tex)) || !tex) return false;

        std::wstring out_path = !explicit_path.empty() ? explicit_path : doc.last_export_path;
        bool use_force_as = explicit_path.empty() && (force_export_as || out_path.empty());
        std::wstring stem = fs::path(doc.display_name.empty() ? L"ShaderLab_Export" : doc.display_name).stem().wstring();

        // TOOL-01: bake non-destructive viewport rotation onto export canvas
        const float export_angle = (doc_idx == active_doc_idx) ? viewport.get_transform().angle : doc.angle;
        ComPtr<ID3D11Texture2D> export_tex = tex;
        float norm_ang = std::fmod(export_angle, 360.0f);
        if (norm_ang > 180.0f) norm_ang -= 360.0f;
        if (norm_ang < -180.0f) norm_ang += 360.0f;
        if (std::abs(norm_ang) > 0.01f) {
            std::vector<uint8_t> src_rgba;
            uint32_t sw = 0, sh = 0;
            if (!lifecycle_ops::readback_texture_rgba(gfx.get_device(), gfx.get_context(), tex.Get(), src_rgba, sw, sh, false) || sw == 0 || sh == 0) {
                set_host_status(control_block, L"Export failed: could not read back image for rotation");
                custom_ui.set_status_message("Export failed: could not read back image for rotation", true, 6.0f);
                return false;
            }
            uint32_t rw = 0, rh = 0;
            ViewportController::get_rotated_aabb(sw, sh, norm_ang, rw, rh);
            if (rw == 0 || rh == 0 || rw > 16384 || rh > 16384) {
                std::string msg = "Export failed: rotated canvas (" + std::to_string(rw) + "x" + std::to_string(rh) + ") exceeds 16384px limit";
                set_host_status(control_block, utf8_to_wide(msg));
                custom_ui.set_status_message(msg, true, 6.0f);
                return false;
            }
            std::vector<uint8_t> rot_rgba;
            try {
                rot_rgba.assign(static_cast<size_t>(rw) * static_cast<size_t>(rh) * 4u, 0);
            } catch (const std::bad_alloc &) {
                set_host_status(control_block, L"Export failed: out of memory rotating image");
                custom_ui.set_status_message("Export failed: out of memory rotating image", true, 6.0f);
                return false;
            }
            const float rad = norm_ang * (3.14159265358979323846f / 180.0f);
            const float c = std::cos(rad), s = std::sin(rad);
            const float scx = static_cast<float>(sw) * 0.5f, scy = static_cast<float>(sh) * 0.5f;
            const float rcx = static_cast<float>(rw) * 0.5f, rcy = static_cast<float>(rh) * 0.5f;
            for (uint32_t dy = 0; dy < rh; ++dy) {
                for (uint32_t dx = 0; dx < rw; ++dx) {
                    const float px = static_cast<float>(dx) + 0.5f - rcx;
                    const float py = static_cast<float>(dy) + 0.5f - rcy;
                    const float sx = px * c + py * s + scx - 0.5f;
                    const float sy = -px * s + py * c + scy - 0.5f;
                    if (sx < 0.0f || sy < 0.0f || sx >= static_cast<float>(sw - 1) || sy >= static_cast<float>(sh - 1)) continue;
                    const uint32_t x0 = static_cast<uint32_t>(sx), y0 = static_cast<uint32_t>(sy);
                    const float fx = sx - static_cast<float>(x0), fy = sy - static_cast<float>(y0);
                    const size_t i00 = (static_cast<size_t>(y0) * sw + x0) * 4u;
                    const size_t i10 = i00 + 4u;
                    const size_t i01 = i00 + static_cast<size_t>(sw) * 4u;
                    const size_t i11 = i01 + 4u;
                    const size_t di = (static_cast<size_t>(dy) * rw + dx) * 4u;
                    for (int ch = 0; ch < 4; ++ch) {
                        float top = src_rgba[i00 + ch] + (src_rgba[i10 + ch] - src_rgba[i00 + ch]) * fx;
                        float bot = src_rgba[i01 + ch] + (src_rgba[i11 + ch] - src_rgba[i01 + ch]) * fx;
                        rot_rgba[di + ch] = static_cast<uint8_t>(std::clamp(top + (bot - top) * fy + 0.5f, 0.0f, 255.0f));
                    }
                }
            }
            D3D11_TEXTURE2D_DESC rtd{};
            rtd.Width = rw; rtd.Height = rh; rtd.MipLevels = 1; rtd.ArraySize = 1;
            rtd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rtd.SampleDesc.Count = 1;
            rtd.Usage = D3D11_USAGE_IMMUTABLE; rtd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA rinit{ rot_rgba.data(), rw * 4u, 0 };
            ComPtr<ID3D11Texture2D> rtex;
            if (FAILED(gfx.get_device()->CreateTexture2D(&rtd, &rinit, &rtex)) || !rtex) {
                set_host_status(control_block, L"Export failed: could not create rotated GPU texture");
                custom_ui.set_status_message("Export failed: could not create rotated GPU texture", true, 6.0f);
                return false;
            }
            export_tex = rtex;
        }

        std::wstring err;
        if (!lifecycle_ops::execute_export_texture(
                gfx.get_hwnd(),
                gfx.get_device(),
                gfx.get_context(),
                export_tex.Get(),
                out_path,
                use_force_as,
                prefs.default_export_format,
                prefs.export_jpeg_quality,
                stem,
                err)) {
            if (!err.empty()) {
                set_host_status(control_block, L"Export failed: " + err);
                custom_ui.set_status_message("Export failed: " + wide_to_utf8(err), true, 6.0f);
            }
            return false;
        }

        doc.last_export_path = out_path;
        set_host_status(control_block, L"Exported: " + fs::path(out_path).filename().wstring());
        custom_ui.set_status_message("Exported: " + wide_to_utf8(fs::path(out_path).filename().wstring()), false, 4.0f);
        return true;
    };

    struct CloseHookCtx {
        bool *confirmed_exit = nullptr;
        std::vector<AppDocument> *docs = nullptr;
        int *active_idx = nullptr;
        CustomUI *ui = nullptr;
        SharedControlBlock *block = nullptr;
        std::function<void(int)> save_active_fn;
        uint64_t last_active_job_warn_ms = 0;
    } close_hook_ctx{ &confirmed_exit, &app_documents, &active_doc_idx, &custom_ui, control_block, save_active_doc_state, 0 };

    gfx.set_close_request_hook([](void *user) -> bool {
        auto *ctx = static_cast<CloseHookCtx *>(user);
        if (!ctx || (ctx->confirmed_exit && *ctx->confirmed_exit)) {
            return false;
        }
        if (ctx->save_active_fn && ctx->active_idx) {
            ctx->save_active_fn(*ctx->active_idx);
        }
        bool any_dirty = false;
        if (ctx->docs) {
            for (const auto &d : *ctx->docs) {
                if (d.is_dirty) {
                    any_dirty = true;
                    break;
                }
            }
        }
        const bool active_job =
            DepthManager::get().is_processing() ||
            DepthManager::get().is_downloading() ||
            EraseTool::get().is_processing() ||
            EraseTool::get().is_downloading() ||
            UpscaleManager::get().is_running() ||
            UpscaleManager::get().is_downloading() ||
            (ctx->block && ctx->block->export_state != ExportState::Idle);
        if (any_dirty && ctx->ui) {
            if (active_job) {
                ctx->ui->set_status_message("Background AI/export job is still running", true, 5.0f);
            }
            ctx->ui->open_unsaved_exit_modal();
            return true;
        }
        if (active_job) {
            const uint64_t now_ms = GetTickCount64();
            if (ctx->last_active_job_warn_ms != 0 && (now_ms - ctx->last_active_job_warn_ms) < 4000) {
                return false;
            }
            ctx->last_active_job_warn_ms = now_ms;
            if (ctx->ui) {
                ctx->ui->set_status_message("AI/export job in progress — click Close again within 4s to force exit", true, 4.0f);
            }
            return true;
        }
        return false;
    }, &close_hook_ctx);

    custom_ui.on_document_dirty = [&]() {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            if (!app_documents[active_doc_idx].is_dirty) {
                app_documents[active_doc_idx].is_dirty = true;
                if (control_block) control_block->project_dirty = 1;
                sync_tabs_to_ui();
            }
        }
    };

    custom_ui.on_before_edit = [&](const std::string &action, const std::string &coalesce_key) {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            push_doc_undo(app_documents[active_doc_idx], action, coalesce_key);
        }
    };
    custom_ui.on_end_edit_gesture = [&]() {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            app_documents[active_doc_idx].active_coalesce_key.clear();
        }
    };
    custom_ui.on_undo = [&]() { perform_doc_undo(); };
    custom_ui.on_redo = [&]() { perform_doc_redo(); };

    custom_ui.render_exit_modal_fn = [&]() {
        if (custom_ui.is_unsaved_exit_modal_open()) {
            gui::ExitModalDecision dec = gui::render_unsaved_exit_modal(
                custom_ui.m_show_unsaved_exit_modal,
                custom_ui.m_unsaved_exit_modal_open,
                custom_ui.get_tabs(),
                &custom_ui.get_dom_mut()
            );
            if (dec == gui::ExitModalDecision::SaveAndExit) {
                custom_ui.m_req_save_and_exit = true;
            } else if (dec == gui::ExitModalDecision::DontSaveAndExit) {
                custom_ui.m_req_force_exit_without_saving = true;
            }
        }

        if (pending_tab_close.mode != PendingTabCloseMode::None) {
            constexpr const char *kCloseModalId = "Unsaved Changes###CloseTabUnsavedModal";
            if (pending_tab_close.modal_open_req) {
                ImGui::OpenPopup(kCloseModalId);
                pending_tab_close.modal_open_req = false;
            }
            if (ImGuiViewport *vp = ImGui::GetMainViewport()) {
                ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            }
            ImGui::SetNextWindowSize(ImVec2(420.0f, 0.0f), ImGuiCond_Always);
            const ImGuiWindowFlags mflags =
                ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoMove |
                ImGuiWindowFlags_NoCollapse |
                ImGuiWindowFlags_NoSavedSettings;
            if (ImGui::BeginPopupModal(kCloseModalId, nullptr, mflags)) {
                auto is_target_doc = [&](const AppDocument &d) -> bool {
                    if (pending_tab_close.mode == PendingTabCloseMode::Single) return d.id == pending_tab_close.target_doc_id;
                    if (pending_tab_close.mode == PendingTabCloseMode::Others) return d.id != pending_tab_close.target_doc_id;
                    return pending_tab_close.mode == PendingTabCloseMode::All;
                };
                ImGui::TextWrapped("Save unsaved document changes before closing?");
                ImGui::Spacing();
                for (const auto &d : app_documents) {
                    if (d.is_dirty && is_target_doc(d)) {
                        std::string nm = wide_to_utf8(d.display_name.empty() ? L"Untitled" : d.display_name);
                        ImGui::BulletText("%s", nm.c_str());
                    }
                }
                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();
                const float sp = ImGui::GetStyle().ItemSpacing.x;
                const float btn_w = (std::max)(90.0f, (ImGui::GetContentRegionAvail().x - sp * 2.0f) / 3.0f);
                if (ImGui::Button("Save", ImVec2(btn_w, 0.0f))) {
                    bool all_saved = true;
                    for (int i = 0; i < static_cast<int>(app_documents.size()); ++i) {
                        if (app_documents[i].is_dirty && is_target_doc(app_documents[i])) {
                            if (!do_save_project_fn || !do_save_project_fn(i, false, L"")) {
                                all_saved = false;
                                break;
                            }
                        }
                    }
                    if (all_saved) {
                        for (int i = static_cast<int>(app_documents.size()) - 1; i >= 0; --i) {
                            if (is_target_doc(app_documents[i])) {
                                close_document(i, true);
                            }
                        }
                        pending_tab_close.mode = PendingTabCloseMode::None;
                        ImGui::CloseCurrentPopup();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Don't Save", ImVec2(btn_w, 0.0f))) {
                    for (int i = static_cast<int>(app_documents.size()) - 1; i >= 0; --i) {
                        if (is_target_doc(app_documents[i])) {
                            close_document(i, true);
                        }
                    }
                    pending_tab_close.mode = PendingTabCloseMode::None;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(btn_w, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                    pending_tab_close.mode = PendingTabCloseMode::None;
                    ImGui::CloseCurrentPopup();
                }
                ImGui::EndPopup();
            } else if (!pending_tab_close.modal_open_req) {
                pending_tab_close.mode = PendingTabCloseMode::None;
            }
        }
    };

    custom_ui.render_prefs_tab_fn = [&]() {
        gui::render_preferences_tab(
            gfx.get_hwnd(),
            gfx.get_device(),
            prefs,
            &custom_ui.get_dom_mut(),
            [&]() {
                gui::apply_preferences_theme(prefs);
                sync_prefs_to_renderers();
                prefs_save_pending = true;
                prefs_save_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
            },
            [&](const std::string &err_msg) {
                host_log::error("Preferences", err_msg);
                custom_ui.set_status_message(err_msg, true, 6.0f);
            }
        );
    };

    gui::LayerPanelCallbacks layer_panel_cb;
    layer_panel_cb.owner_hwnd = gfx.get_hwnd();
    layer_panel_cb.on_layers_changed = [&]() {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            app_documents[active_doc_idx].is_dirty = true;
            sync_active_text_layer_settings();
            sync_tabs_to_ui();
        }
    };
    layer_panel_cb.on_select_text_layer = [&](int /*layer_idx*/) {
        sync_active_text_layer_settings();
    };
    layer_panel_cb.on_import_clicked = [&]() {
        if (active_doc_idx < 0 || active_doc_idx >= static_cast<int>(app_documents.size())) return;
        std::wstring img_p;
        if (gui::open_file_dialog(
                gfx.get_hwnd(),
                L"Image Files (*.png;*.jpg;*.jpeg;*.bmp;*.tga)\0*.png;*.jpg;*.jpeg;*.bmp;*.tga\0All Files (*.*)\0*.*\0",
                img_p)) {
            push_doc_undo(app_documents[active_doc_idx], "Import Image Layer");
            std::wstring err;
            if (app_documents[active_doc_idx].layer_stack.import_image_layer(img_p, gfx.get_device(), &err) >= 0) {
                app_documents[active_doc_idx].is_dirty = true;
                sync_tabs_to_ui();
            } else if (!err.empty()) {
                set_host_status(control_block, L"Import layer failed: " + err);
            }
        }
    };

    custom_ui.render_layers_panel_fn = [&]() {
        const bool has_doc = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()));
        static LayerStack s_empty_stack;
        if (!has_doc) {
            ImGui::BeginDisabled(true);
            gui::render_layers_panel(
                custom_ui,
                s_empty_stack,
                layer_compositor,
                gfx.get_device(),
                gfx.get_context(),
                &layer_panel_cb
            );
            ImGui::EndDisabled();
            return;
        }
        gui::render_layers_panel(
            custom_ui,
            app_documents[active_doc_idx].layer_stack,
            layer_compositor,
            gfx.get_device(),
            gfx.get_context(),
            &layer_panel_cb
        );
    };

    custom_ui.render_upscale_tab_fn = [&]() {
        UpscaleManager::get().render_upscale_tab(
            custom_ui,
            active_image.width > 0 && active_image.height > 0,
            active_image.width,
            active_image.height,
            active_image.has_depth,
            false
        );
    };

    custom_ui.render_text_tab_fn = [&]() {
        bool active_is_text = false;
        gui::TextCaretPreview tpreview;
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            if (const auto *al = app_documents[active_doc_idx].layer_stack.active_layer()) {
                active_is_text = al->is_text_layer;
                tpreview.active = al->is_text_layer;
                tpreview.doc_x = al->offset_x;
                tpreview.doc_y = al->offset_y;
                tpreview.doc_w = static_cast<float>(al->width);
                tpreview.doc_h = static_cast<float>(al->height);
                tpreview.editing = (custom_ui.get_right_panel_tab() == 4 ||
                                    custom_ui.get_active_tool() == CustomUI::ActiveTool::Text);
            }
        }
        custom_ui.set_text_caret_preview(tpreview);
        shaderlab::TextToolEngine::get().render_text_tab(
            custom_ui,
            active_image.width > 0 && active_image.height > 0,
            active_is_text,
            false
        );
    };

    custom_ui.on_get_active_layer_pixels = [&]() -> gui::LayerPixelView {
        gui::LayerPixelView v;
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            if (auto *al = app_documents[active_doc_idx].layer_stack.active_layer()) {
                v.rgba_pixels = &al->rgba_pixels;
                v.width = al->width;
                v.height = al->height;
                v.offset_x = al->offset_x;
                v.offset_y = al->offset_y;
                v.rotation_deg = al->rotation_deg;
                v.scale_x = al->scale_x;
                v.scale_y = al->scale_y;
                v.lock_alpha = al->lock_alpha;
                v.lock_pixels = al->lock_pixels;
                v.is_text_layer = al->is_text_layer;
            }
        }
        return v;
    };

    custom_ui.on_commit_layer_pixels = [&](int dx, int dy, int dw, int dh) {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            auto &doc = app_documents[active_doc_idx];
            if (auto *al = doc.layer_stack.active_layer()) {
                al->sync_region_to_gpu(gfx.get_device(), gfx.get_context(), dx, dy, dw, dh);
                doc.is_dirty = true;
                sync_tabs_to_ui();
            }
        }
    };

    custom_ui.on_push_layer_pixel_undo = [&](const std::vector<uint8_t> &) {
        // Pre-stroke snapshot already captured via notify_before_edit("Raster Erase") before pixel mutation
    };

    custom_ui.on_text_canvas_click = [&](float doc_x, float doc_y) {
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            auto &doc = app_documents[active_doc_idx];
            for (int i = static_cast<int>(doc.layer_stack.layers.size()) - 1; i >= 0; --i) {
                const auto &l = doc.layer_stack.layers[static_cast<size_t>(i)];
                if (!l.visible || !l.is_text_layer || l.width == 0 || l.height == 0) continue;
                const float cx = l.offset_x + static_cast<float>(l.width) * 0.5f;
                const float cy = l.offset_y + static_cast<float>(l.height) * 0.5f;
                float rx = doc_x - cx;
                float ry = doc_y - cy;
                if (std::abs(l.rotation_deg) > 1e-4f) {
                    const float rad = -l.rotation_deg * (3.14159265358979323846f / 180.0f);
                    const float c = std::cos(rad);
                    const float s = std::sin(rad);
                    const float tx = rx * c - ry * s;
                    const float ty = rx * s + ry * c;
                    rx = tx;
                    ry = ty;
                }
                const float sx = (std::abs(l.scale_x) > 1e-4f) ? l.scale_x : 1.0f;
                const float sy = (std::abs(l.scale_y) > 1e-4f) ? l.scale_y : 1.0f;
                const float lx = rx / sx + static_cast<float>(l.width) * 0.5f;
                const float ly = ry / sy + static_cast<float>(l.height) * 0.5f;
                if (lx >= 0.0f && lx <= static_cast<float>(l.width) && ly >= 0.0f && ly <= static_cast<float>(l.height)) {
                    doc.layer_stack.active_index = i;
                    sync_active_text_layer_settings();
                    custom_ui.select_right_panel_tab(4);
                    return;
                }
            }
        }
        shaderlab::TextToolEngine::get().on_canvas_click(doc_x, doc_y);
        custom_ui.select_right_panel_tab(4);
    };

    // check if launched with image or project file arguments
    std::vector<std::wstring> initial_launch_files;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i] || argv[i][0] == L'-') continue;
        std::wstring raw_arg = argv[i];
        if (raw_arg.rfind(L"shaderlab://", 0) == 0) {
            raw_arg = raw_arg.substr(12);
            if (raw_arg.rfind(L"open?path=", 0) == 0) {
                raw_arg = raw_arg.substr(10);
            }
            if (raw_arg.size() >= 2 && raw_arg.front() == L'"' && raw_arg.back() == L'"') {
                raw_arg = raw_arg.substr(1, raw_arg.size() - 2);
            }
        }
        if (fs::exists(raw_arg)) {
            initial_launch_files.push_back(raw_arg);
        }
    }

    std::wstring launch_path;
    if (!initial_launch_files.empty()) {
        launch_path = initial_launch_files[0];
    }

    if (!launch_path.empty()) {
        current_image_path = launch_path;
        active_image.srv = nullptr;
        wcsncpy_s(control_block->dropped_file_path, kMaxPathW, launch_path.c_str(), _TRUNCATE);
        control_block->dropped_file_counter = 1;
        wcsncpy_s(control_block->preview_path, kMaxPathW, launch_path.c_str(), _TRUNCATE);
        control_block->preview_counter = 1;
        last_preview_counter = 0;
    } else {
        // boot to the welcome screen (ascii art) until the user drops an image in
        active_image.srv = nullptr;
        wcsncpy_s(control_block->preview_path, kMaxPathW, L"", _TRUNCATE);
        control_block->preview_counter = 0;
        last_preview_counter = 0;
    }
    sync_depth_to_ipc();
    custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);

    auto apply_loaded_project_state = [&](
        AppDocument &doc,
        const project_file::ProjectManifest &manifest,
        const std::vector<project_file::SerializedLayerEntry> &out_layers,
        const std::wstring &out_preset_path,
        project_file::ExtraProjectState &out_extra,
        bool is_recovery
    ) {
        if (!out_layers.empty()) {
            doc.layer_stack.clear();
            doc.layer_stack.doc_width = manifest.image_width > 0 ? manifest.image_width : doc.image.width;
            doc.layer_stack.doc_height = manifest.image_height > 0 ? manifest.image_height : doc.image.height;
            for (const auto &se : out_layers) {
                DocumentLayer dl;
                dl.id = se.id > 0 ? se.id : doc.layer_stack.next_layer_id++;
                if (se.id >= doc.layer_stack.next_layer_id) doc.layer_stack.next_layer_id = se.id + 1;
                dl.name = se.name;
                dl.visible = se.visible;
                dl.blend_mode = static_cast<gui::BlendMode>(std::clamp(se.blend_mode, 0, static_cast<int>(gui::BlendMode::Count) - 1));
                dl.opacity = se.opacity;
                dl.fill_opacity = se.fill_opacity;
                dl.offset_x = se.offset_x;
                dl.offset_y = se.offset_y;
                dl.rotation_deg = se.rotation_deg;
                dl.scale_x = se.scale_x;
                dl.scale_y = se.scale_y;
                dl.lock_alpha = se.lock_alpha;
                dl.lock_pixels = se.lock_pixels;
                dl.lock_position = se.lock_position;
                dl.is_text_layer = (se.type == 1);
                if (!se.effects_ini.empty()) {
                    dl.effects = default_effects;
                    for (auto &efx : dl.effects) efx.enabled = false;
                    std::vector<uint8_t> ini_bytes(se.effects_ini.begin(), se.effects_ini.end());
                    lifecycle_ops::deserialize_effects_from_preset_ini(ini_bytes, dl.effects);
                }
                if (!se.png_bytes.empty()) {
                    if (!lifecycle_ops::decode_png_bytes_to_rgba(se.png_bytes, dl.rgba_pixels, dl.width, dl.height)) {
                        host_log::error("Project", "Failed to decode PNG bytes for layer: " + se.name);
                        custom_ui.set_status_message("Warning: corrupt layer PNG (" + se.name + ")", true, 6.0f);
                        dl.rgba_pixels.clear();
                        dl.width = 0;
                        dl.height = 0;
                    }
                }
                if (dl.width == 0 || dl.height == 0) {
                    dl.width = se.width > 0 ? se.width : doc.layer_stack.doc_width;
                    dl.height = se.height > 0 ? se.height : doc.layer_stack.doc_height;
                    dl.rgba_pixels.assign(static_cast<size_t>(dl.width) * dl.height * 4, 0);
                }
                if (dl.is_text_layer) {
                    dl.text_content = utf8_to_wide(se.text_utf8);
                    dl.font_family = utf8_to_wide(se.font_family);
                    dl.font_size = se.font_size;
                    for (int c = 0; c < 4; ++c) {
                        dl.text_color[c] = se.text_color[c];
                        dl.stroke_color[c] = se.stroke_color[c];
                        dl.shadow_color[c] = se.shadow_color[c];
                    }
                    dl.text_align = se.text_align;
                    dl.font_bold = se.font_bold;
                    dl.font_italic = se.font_italic;
                    dl.font_underline = se.font_underline;
                    dl.font_strikethrough = se.font_strikethrough;
                    dl.line_spacing = se.line_spacing;
                    dl.tracking = se.tracking;
                    dl.stroke_width = se.stroke_width;
                    dl.shadow_enabled = se.shadow_enabled;
                    dl.shadow_offset_x = se.shadow_offset_x;
                    dl.shadow_offset_y = se.shadow_offset_y;
                    dl.shadow_blur = se.shadow_blur;
                }
                dl.mark_dirty();
                dl.sync_to_gpu(gfx.get_device(), gfx.get_context());
                doc.layer_stack.layers.push_back(std::move(dl));
            }
            if (!doc.layer_stack.layers.empty()) {
                doc.layer_stack.active_index = std::clamp(manifest.active_layer_index, 0, static_cast<int>(doc.layer_stack.layers.size()) - 1);
            }
            sync_active_text_layer_settings();
        }

        // CORE-07: sync image/original_image dims to cropped canvas on reopen
        if (manifest.image_width > 0 && manifest.image_height > 0 &&
            (doc.image.width != manifest.image_width || doc.image.height != manifest.image_height)) {
            doc.image.width = manifest.image_width;
            doc.image.height = manifest.image_height;
            if (!doc.layer_stack.layers.empty() &&
                doc.layer_stack.layers.front().width == manifest.image_width &&
                doc.layer_stack.layers.front().height == manifest.image_height &&
                doc.layer_stack.layers.front().texture && doc.layer_stack.layers.front().srv) {
                doc.image.texture = doc.layer_stack.layers.front().texture;
                doc.image.srv = doc.layer_stack.layers.front().srv;
            }
            doc.original_image = doc.image;
        }

        std::error_code preset_ec;
        if (!out_preset_path.empty() && fs::exists(out_preset_path, preset_ec)) {
            lifecycle_ops::load_preset_ini_file(out_preset_path, doc.effects);
            custom_ui.set_effects(doc.effects);
        }

        doc.flip_horizontal = out_extra.flip_horizontal;
        doc.flip_vertical = out_extra.flip_vertical;
        doc.depth_invert = out_extra.depth_invert;
        doc.master_bypass = out_extra.master_bypass;
        custom_ui.get_horizon_state().flip_horizontal = doc.flip_horizontal;
        custom_ui.get_horizon_state().flip_vertical = doc.flip_vertical;
        custom_ui.set_depth_invert(doc.depth_invert);
        custom_ui.set_master_bypass(doc.master_bypass);

        if (!out_extra.erase_mask.empty() || !out_extra.erase_stages.empty()) {
            doc.erase_state.mask = std::move(out_extra.erase_mask);
            doc.erase_state.mask_w = out_extra.erase_mask_w;
            doc.erase_state.mask_h = out_extra.erase_mask_h;
            doc.erase_state.mask_white_px = 0;
            for (uint8_t px : doc.erase_state.mask) {
                if (px > 0) doc.erase_state.mask_white_px++;
            }
            doc.erase_state.stages.clear();
            for (const auto &se : out_extra.erase_stages) {
                doc.erase_state.stages.push_back({ se.img_path, se.sidecar_path });
            }
            doc.erase_state.stage_idx = out_extra.erase_stage_idx;
            doc.erase_state.base_img = out_extra.erase_base_img;
            EraseTool::get().restore_document_state(doc.erase_state, gfx.get_device());
            doc.erase_step = static_cast<uint32_t>(doc.erase_state.stage_idx);
            doc.erase_count = doc.erase_state.stages.empty() ? 0u : static_cast<uint32_t>(doc.erase_state.stages.size() - 1);
        }

        if (manifest.depth.has_depth && manifest.depth.far_plane > 0.0f) {
            doc.image.far_plane = manifest.depth.far_plane;
            doc.image.has_depth = true;
        }

        doc.zoom = (manifest.view.zoom > 0.0f) ? manifest.view.zoom : 1.0f;
        doc.angle = manifest.view.angle;
        doc.pan_x = manifest.view.pan[0];
        doc.pan_y = manifest.view.pan[1];
        doc.viewport_initialized = true;
        if (is_recovery) {
            doc.is_dirty = true;
        }

        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()) && &doc == &app_documents[active_doc_idx]) {
            restore_active_doc_state(active_doc_idx, false);
            if (control_block) {
                control_block->view_zoom = doc.zoom;
                control_block->view_angle = doc.angle;
                control_block->view_raw_angle = doc.angle;
                control_block->view_pan[0] = static_cast<int32_t>(std::round(doc.pan_x));
                control_block->view_pan[1] = static_cast<int32_t>(std::round(doc.pan_y));
                uint32_t flags = 0;
                if (manifest.view.lock_zoom) flags |= VIEW_FLAG_LOCK_ZOOM;
                if (manifest.view.lock_rot)  flags |= VIEW_FLAG_LOCK_ROT;
                if (manifest.view.lock_pan)  flags |= VIEW_FLAG_LOCK_PAN;
                constexpr uint32_t kProjectLockMask = VIEW_FLAG_LOCK_ZOOM | VIEW_FLAG_LOCK_ROT | VIEW_FLAG_LOCK_PAN;
                ipc_update_view_flags(&control_block->view_interaction_flags, kProjectLockMask, flags);
                control_block->view_transform_version++;
                viewport.sync_from_block(control_block);
                last_synced_xform_ver = control_block->view_transform_version;
            }
            sync_tabs_to_ui();
        }
    };

    auto open_project_path_as_tab = [&](const std::wstring &proj_src_path, std::wstring *out_err = nullptr) -> bool {
        int existing_proj_idx = find_open_doc_by_path(proj_src_path);
        if (existing_proj_idx >= 0) {
            if (active_doc_idx != existing_proj_idx) {
                save_active_doc_state(active_doc_idx);
                active_doc_idx = existing_proj_idx;
                restore_active_doc_state(active_doc_idx, false);
                custom_ui.select_tab(active_doc_idx);
                sync_tabs_to_ui();
            }
            return true;
        }

        uint32_t alloc_id = next_doc_id++;
        fs::path ws_dir = get_workspace_root();
        fs::path proj_ws = ws_dir.empty() ? fs::path() : (ws_dir / doc_stage_dir_key(alloc_id));
        std::error_code ec;
        if (!proj_ws.empty()) {
            fs::remove_all(proj_ws, ec);
            fs::create_directories(proj_ws, ec);
        }

        std::wstring out_img_path, out_preset_path, load_err;
        project_file::ProjectManifest manifest;
        std::vector<project_file::SerializedLayerEntry> out_layers;
        project_file::ExtraProjectState out_extra;
        if (!project_file::load_project_v2(proj_src_path, proj_ws.wstring(), out_img_path, out_preset_path, manifest, out_layers, load_err, &out_extra)) {
            remove_doc_workspace_dir(doc_stage_dir_key(alloc_id));
            std::wstring msg = L"Failed to load project: " + load_err;
            set_host_status(control_block, msg);
            custom_ui.set_status_message(wide_to_utf8(msg), true, 6.0f);
            if (out_err) *out_err = msg;
            return false;
        }

        LoadedImage new_preview;
        if (!ImageLoader::load_from_file(gfx.get_device(), out_img_path.c_str(), new_preview)) {
            remove_doc_workspace_dir(doc_stage_dir_key(alloc_id));
            std::wstring msg = !new_preview.error_msg.empty()
                ? new_preview.error_msg
                : (L"Project error: failed to decode image inside " + fs::path(proj_src_path).filename().wstring());
            set_host_status(control_block, msg);
            custom_ui.set_status_message(wide_to_utf8(msg), true, 6.0f);
            if (out_err) *out_err = msg;
            return false;
        }

        add_or_open_document(out_img_path, std::move(new_preview), true, alloc_id, proj_src_path);
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            auto &doc = app_documents[active_doc_idx];
            std::error_code abs_ec;
            fs::path abs_proj = fs::absolute(proj_src_path, abs_ec);
            doc.project_path = abs_ec ? proj_src_path : abs_proj.wstring();
            apply_loaded_project_state(doc, manifest, out_layers, out_preset_path, out_extra, false);
        }

        if (control_block) {
            wcsncpy_s(control_block->preview_path, kMaxPathW, out_img_path.c_str(), _TRUNCATE);
            std::error_code abs_ec;
            fs::path abs_proj = fs::absolute(proj_src_path, abs_ec);
            const std::wstring abs_proj_str = abs_ec ? proj_src_path : abs_proj.wstring();
            wcsncpy_s(control_block->active_project_path, kMaxPathW, abs_proj_str.c_str(), _TRUNCATE);
            control_block->project_dirty = 0;
            control_block->active_project_version++;

            std::error_code p_ec;
            if (control_block->export_state == ExportState::Idle && !out_preset_path.empty() && fs::exists(out_preset_path, p_ec)) {
                fs::path abs_preset = fs::absolute(out_preset_path, abs_ec);
                const std::wstring abs_preset_str = abs_ec ? out_preset_path : abs_preset.wstring();
                wcsncpy_s(control_block->requested_preset_path, kMaxPathW, abs_preset_str.c_str(), _TRUNCATE);
                control_block->requested_preset_version++;
            }
        }

        std::wstring depth_info = active_image.has_depth ? (L" [Depth Active, F=" + std::to_wstring(static_cast<int>(active_image.far_plane)) + L"]") : L" [2D]";
        set_host_status(control_block, L"Loaded Project: " + display_image_name + depth_info);
        update_window_title(L"ShaderLab - " + display_image_name);
        return true;
    };

    bool running = true;
    const float idle_color[4] = { 0.06f, 0.06f, 0.08f, 1.0f };
    auto last_time = std::chrono::steady_clock::now();
    auto last_activity_tp = last_time;
    bool idle_can_wait = false;
    bool device_lost_latched = false;
    uint32_t last_compiled_fx_w = 0;
    uint32_t last_compiled_fx_h = 0;
    bool export_resized_swapchain = false;
    bool export_is_standalone_static = false;

    auto any_effect_list_has_temporal = [&](const std::vector<ShaderLabEffect> &list) -> bool {
        for (const auto &fx : list) {
            if (fx.enabled && is_shader_file_temporal(fx)) return true;
        }
        return false;
    };

    auto has_temporal_or_uncompiled_fx = [&](bool *out_uncompiled = nullptr) -> bool {
        if (out_uncompiled) *out_uncompiled = false;
        if (custom_ui.is_master_bypass_active()) return false;
        auto check_list = [&](const std::vector<ShaderLabEffect> &list) -> bool {
            for (const auto &fx : list) {
                if (!fx.enabled) continue;
                if (!fx.file_path.empty() && fx.file_path.rfind("builtin", 0) != 0) {
                    if (!pipeline.has_runtime(fx.file_path) && pipeline.get_compile_error(fx.file_path).empty()) {
                        if (out_uncompiled) *out_uncompiled = true;
                    }
                }
                if (is_shader_file_temporal(fx)) return true;
            }
            return false;
        };
        if (check_list(custom_ui.get_effects())) return true;
        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            for (const auto &L : app_documents[active_doc_idx].layer_stack.layers) {
                if (L.visible && check_list(L.effects)) return true;
            }
        }
        return false;
    };

    auto ensure_fx_list_compiled = [&](const std::vector<ShaderLabEffect> &list, uint32_t w, uint32_t h) {
        if (w == 0 || h == 0) return;
        for (const auto &fx : list) {
            if (!fx.enabled || fx.file_path.empty() || fx.file_path.rfind("builtin", 0) == 0) continue;
            if (pipeline.has_runtime(fx.file_path) && last_compiled_fx_w == w && last_compiled_fx_h == h) continue;
            if (!pipeline.get_compile_error(fx.file_path).empty()) continue;
            std::error_code ec;
            fs::path fp(fx.file_path);
            if (fs::exists(fp, ec)) {
                ShaderLabEffect tmp_fx;
                std::string cerr;
                pipeline.load_and_compile_shader(gfx.get_device(), fp, w, h, tmp_fx, cerr);
            }
        }
    };

    auto is_standalone_static_export_ready = [&]() -> bool {
        if (control_block && control_block->addon_heartbeat > 0) return false;
        if (!shaderlab::ReShadeAddonHost::get().get_loaded_addons().empty()) return false;
        if (custom_ui.is_master_bypass_active()) return true;
        if (any_effect_list_has_temporal(custom_ui.get_effects())) return false;
        if (export_use_active_doc && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
            for (const auto &L : app_documents[active_doc_idx].layer_stack.layers) {
                if (L.visible && any_effect_list_has_temporal(L.effects)) return false;
            }
        }
        return true;
    };

    while (running) {
        if (device_lost_latched || idle_can_wait) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, device_lost_latched ? 100u : 16u, QS_ALLINPUT);
        }
        {
            std::vector<ShaderLabEffect> batch;
            {
                std::lock_guard<std::mutex> lk(async_shader_scan.mtx);
                if (!async_shader_scan.pending.empty()) {
                    batch.swap(async_shader_scan.pending);
                }
            }
            custom_ui.set_shader_scan_status(async_shader_scan.active.load(), async_shader_scan.done.load(), async_shader_scan.total.load());


            if (!batch.empty()) {
                auto merge_into = [&](std::vector<ShaderLabEffect> &list) {
                    for (const auto &new_fx : batch) {
                        std::string new_fname = fs::path(new_fx.file_path).filename().string();
                        bool replaced = false;
                        for (auto &ex : list) {
                            std::string ex_fname = fs::path(ex.file_path).filename().string();
                            if ((!ex.file_path.empty() && _stricmp(ex.file_path.c_str(), new_fx.file_path.c_str()) == 0) ||
                                (!new_fname.empty() && _stricmp(ex_fname.c_str(), new_fname.c_str()) == 0 && !pipeline.has_runtime(ex.file_path))) {
                                bool was_en = ex.enabled;
                                ex = new_fx;
                                ex.enabled = was_en;
                                replaced = true;
                                break;
                            }
                        }
                        if (!replaced) list.push_back(new_fx);
                    }
                };
                merge_into(default_effects);
                std::vector<ShaderLabEffect> cur = custom_ui.get_effects();
                merge_into(cur);
                custom_ui.set_effects(cur);
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    merge_into(app_documents[active_doc_idx].effects);
                }
                const uint32_t pre_w = active_image.width > 0 ? active_image.width : 1280u;
                const uint32_t pre_h = active_image.height > 0 ? active_image.height : 720u;
                for (const auto &new_fx : batch) {
                    if (!new_fx.file_path.empty() && new_fx.file_path.rfind("builtin", 0) != 0) {
                        pipeline.enqueue_precompile(fs::path(new_fx.file_path), pre_w, pre_h, false);
                    }
                }
            }
            if (async_shader_scan.finished_event.exchange(false)) {
                shaderlab::ReShadeAddonHost::get().dispatch_reloaded_effects();
            }
        }
        if (prefs_save_pending && std::chrono::steady_clock::now() >= prefs_save_deadline) {
            prefs_save_pending = false;
            if (!gui::save_preferences_json(prefs)) {
                host_log::error("Preferences", "Failed to save preferences file");
                custom_ui.set_status_message("Failed to save preferences file", true, 6.0f);
            }
        }
        if (control_block) {
            if (control_block->export_state == ExportState::Idle && control_block->view_transform_version != last_synced_xform_ver) {
                last_synced_xform_ver = control_block->view_transform_version;
                viewport.sync_from_block(control_block);
                last_activity_tp = std::chrono::steady_clock::now();
            }
            static uint32_t s_last_synced_ba_ver = 0;
            if (control_block->before_after_version != s_last_synced_ba_ver) {
                s_last_synced_ba_ver = control_block->before_after_version;
                viewport.sync_from_block(control_block);
                last_activity_tp = std::chrono::steady_clock::now();
            }
        }

        MSG msg = {};
        bool had_win32_msg = false;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            had_win32_msg = true;
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (!running) break;

        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last_time).count();
        last_time = now;
        dt = (std::min)(dt, 0.1f); // cap dt so a hiccup doesnt send the fade animation flying
        if (had_win32_msg) {
            last_activity_tp = now;
        }

        control_block->heartbeat++;

        // keep the fine-tune key synced
        viewport.set_fine_vk(control_block->fine_tune_vk);

        // poll f11 directly as fallback
        static bool s_f11_prev = false;
        bool f11_down = (GetAsyncKeyState(VK_F11) & 0x8000) != 0;
        if (f11_down && !s_f11_prev) {
            DWORD fg_pid = 0;
            HWND fg = GetForegroundWindow();
            if (fg) GetWindowThreadProcessId(fg, &fg_pid);
            if (fg_pid == GetCurrentProcessId()) {
                toggle_fullscreen_safe(gfx, control_block);
                last_activity_tp = now;
            }
        }
        s_f11_prev = f11_down;

        // sync the view transform if ipc modified it
        if (control_block->export_state == ExportState::Idle && control_block->view_transform_version != last_synced_xform_ver) {
            last_synced_xform_ver = control_block->view_transform_version;
            viewport.sync_from_block(control_block);
        }

        // track active project baseline for unsaved changes in title bar
        static uint32_t s_saved_proj_depth_ver = 0;
        static uint32_t s_last_active_project_ver = 0;

        if (control_block->active_project_version != s_last_active_project_ver) {
            s_last_active_project_ver = control_block->active_project_version;
            s_saved_proj_depth_ver = control_block->depth_version;
            control_block->project_dirty = 0;
        }

        if (control_block->active_project_path[0] != L'\0') {
            bool depth_changed = (control_block->depth_version != s_saved_proj_depth_ver);
            if (depth_changed) {
                control_block->project_dirty = 1;
            }
        }

        if (control_block->request_toggle_fullscreen != last_request_toggle_fullscreen) {
            last_request_toggle_fullscreen = control_block->request_toggle_fullscreen;
            toggle_fullscreen_safe(gfx, control_block);
            last_activity_tp = now;
        }

        // process host-targeted mailbox commands from CLI / MCP / automation
        static bool s_pending_ipc_snapshot = false;
        static wchar_t s_pending_snapshot_path[kMaxPathW] = {};

        if (control_block->mailbox.seq_request != control_block->mailbox.seq_handled) {
            last_activity_tp = now;
            uint32_t cmd = control_block->mailbox.cmd_id;
            if (cmd == static_cast<uint32_t>(IpcCmd::Snapshot)) {
                // defer capture to end of frame so complete UI is drawn and buffer is not cleared by flip discard
                s_pending_ipc_snapshot = true;
                wcsncpy_s(s_pending_snapshot_path, kMaxPathW, control_block->mailbox.path, _TRUNCATE);
            } else if (cmd == static_cast<uint32_t>(IpcCmd::DumpDom)) {
                std::string json = custom_ui.get_dom_json();
                std::filesystem::path p(control_block->mailbox.path);
                if (p.empty()) p = "ui_dom.json";
                std::ofstream ofs(p);
                if (ofs.is_open()) {
                    ofs << json;
                    ofs.close();
                    control_block->mailbox.status = 1;
                    swprintf_s(control_block->mailbox.response_text, L"DOM dumped to: %s", p.wstring().c_str());
                } else {
                    control_block->mailbox.status = -1;
                    swprintf_s(control_block->mailbox.response_text, L"Failed to write DOM JSON");
                }
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::ClickElement)) {
                std::string target_id = control_block->mailbox.target;
                bool ok = custom_ui.click_dom_element(target_id);
                control_block->mailbox.status = ok ? 1 : -1;
                if (ok) {
                    swprintf_s(control_block->mailbox.response_text, L"Clicked DOM element: %s", utf8_to_wide(target_id).c_str());
                } else {
                    swprintf_s(control_block->mailbox.response_text, L"DOM element not found: %s", utf8_to_wide(target_id).c_str());
                }
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::SimulateMouse)) {
                float mx = control_block->mailbox.values[0];
                float my = control_block->mailbox.values[1];
                int act = static_cast<int>(control_block->mailbox.values[2]);
                custom_ui.queue_mouse_event(mx, my, act);
                viewport.simulate_mouse(mx, my, act);
                custom_ui.simulate_canvas_mouse(mx, my, act);
                viewport.sync_to_block(control_block);
                last_synced_xform_ver = control_block->view_transform_version;
                control_block->mailbox.status = 1;
                swprintf_s(control_block->mailbox.response_text, L"Mouse event: (%.0f, %.0f) act=%d", mx, my, act);
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::SetView)) {
                float z = control_block->mailbox.values[0];
                float a = control_block->mailbox.values[1];
                int px = static_cast<int>(control_block->mailbox.values[2]);
                int py = static_cast<int>(control_block->mailbox.values[3]);
                if (z > 0.0f) {
                    control_block->view_zoom = z;
                }
                control_block->view_angle = a;
                control_block->view_raw_angle = a;
                control_block->view_pan[0] = px;
                control_block->view_pan[1] = py;
                control_block->view_transform_version++;
                viewport.sync_from_block(control_block);
                last_synced_xform_ver = control_block->view_transform_version;
                control_block->mailbox.status = 1;
                swprintf_s(control_block->mailbox.response_text, L"View updated");
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::TriggerAction)) {
                uint32_t action_id = static_cast<uint32_t>(control_block->mailbox.values[0]);
                if (action_id == static_cast<uint32_t>(IpcAction::Undo)) {
                    if (!(EraseTool::get().is_active() && custom_ui.undo_erase_stroke())) {
                        perform_doc_undo();
                    }
                } else if (action_id == static_cast<uint32_t>(IpcAction::Redo)) {
                    if (!(EraseTool::get().is_active() && custom_ui.redo_erase_stroke())) {
                        perform_doc_redo();
                    }
                } else if (action_id == static_cast<uint32_t>(IpcAction::ResetRotation)) {
                    control_block->view_angle = 0.0f;
                    control_block->view_raw_angle = 0.0f;
                    control_block->view_transform_version++;
                    viewport.sync_from_block(control_block);
                    last_synced_xform_ver = control_block->view_transform_version;
                } else if (action_id == static_cast<uint32_t>(IpcAction::ResetZoomPan)) {
                    control_block->view_zoom = 1.0f;
                    control_block->view_pan[0] = 0;
                    control_block->view_pan[1] = 0;
                    control_block->view_transform_version++;
                    viewport.sync_from_block(control_block);
                    last_synced_xform_ver = control_block->view_transform_version;

                } else if (action_id == static_cast<uint32_t>(IpcAction::LockPan)) {
                    ipc_toggle_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_LOCK_PAN);
                } else if (action_id == static_cast<uint32_t>(IpcAction::LockZoom)) {
                    ipc_toggle_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_LOCK_ZOOM);
                } else if (action_id == static_cast<uint32_t>(IpcAction::LockRotate)) {
                    ipc_toggle_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_LOCK_ROT);
                } else if (action_id == static_cast<uint32_t>(IpcAction::LockView)) {
                    uint32_t all_mask = (VIEW_FLAG_LOCK_PAN | VIEW_FLAG_LOCK_ZOOM | VIEW_FLAG_LOCK_ROT);
                    if ((control_block->view_interaction_flags & all_mask) == all_mask) {
                        ipc_clear_view_flag(&control_block->view_interaction_flags, all_mask);
                    } else {
                        ipc_set_view_flag(&control_block->view_interaction_flags, all_mask);
                    }
                } else if (action_id == static_cast<uint32_t>(IpcAction::ToggleFullscreen)) {
                    toggle_fullscreen_safe(gfx, control_block);
                } else if (action_id == static_cast<uint32_t>(IpcAction::FineTune)) {
                    ipc_toggle_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_FINE);
                } else if (action_id == static_cast<uint32_t>(IpcAction::NudgeLeft)) {
                    if (!(control_block->view_interaction_flags & VIEW_FLAG_LOCK_PAN)) {
                        float step = (control_block->view_interaction_flags & VIEW_FLAG_FINE) ? 2.0f : 15.0f;
                        control_block->view_pan[0] -= static_cast<int32_t>(step);
                        control_block->view_transform_version++;
                        viewport.sync_from_block(control_block);
                        last_synced_xform_ver = control_block->view_transform_version;
                    }
                } else if (action_id == static_cast<uint32_t>(IpcAction::NudgeRight)) {
                    if (!(control_block->view_interaction_flags & VIEW_FLAG_LOCK_PAN)) {
                        float step = (control_block->view_interaction_flags & VIEW_FLAG_FINE) ? 2.0f : 15.0f;
                        control_block->view_pan[0] += static_cast<int32_t>(step);
                        control_block->view_transform_version++;
                        viewport.sync_from_block(control_block);
                        last_synced_xform_ver = control_block->view_transform_version;
                    }

                } else if (action_id == static_cast<uint32_t>(IpcAction::SaveProject)) {
                    control_block->request_save_project++;
                } else if (action_id == static_cast<uint32_t>(IpcAction::SaveProjectAs)) {
                    control_block->request_save_project_as++;
                } else if (action_id == static_cast<uint32_t>(IpcAction::ToggleBeforeAfter)) {
                    viewport.toggle_before_after();
                    viewport.sync_to_block(control_block);
                    last_synced_xform_ver = control_block->view_transform_version;
                }
                control_block->mailbox.status = 1;
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::SetDepthPeek)) {
                bool peek = (control_block->mailbox.values[0] > 0.5f);
                if (peek) ipc_set_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_DEPTH_PEEK);
                else ipc_clear_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_DEPTH_PEEK);
                control_block->mailbox.status = 1;
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::ResizeWindow)) {
                uint32_t rw = static_cast<uint32_t>(control_block->mailbox.values[0]);
                uint32_t rh = static_cast<uint32_t>(control_block->mailbox.values[1]);
                if (rw >= 320 && rh >= 240) {
                    if (gfx.is_fullscreen()) {
                        gfx.set_fullscreen(false);
                        control_block->is_fullscreen = 0;
                    }
                    RECT rc = { 0, 0, static_cast<LONG>(rw), static_cast<LONG>(rh) };
                    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
                    SetWindowPos(gfx.get_hwnd(), nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED);
                    gfx.resize_buffers(rw, rh);
                    control_block->mailbox.status = 1;
                    swprintf_s(control_block->mailbox.response_text, L"Resized to %ux%u", rw, rh);
                } else {
                    control_block->mailbox.status = -1;
                    swprintf_s(control_block->mailbox.response_text, L"Invalid dimensions");
                }
                // memory barrier so status and response text are visible to other processes before seq_handled
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::LoadImage)) {
                std::error_code lec;
                const wchar_t *req_p = control_block->mailbox.path;
                if (wcslen(req_p) > 0 && fs::exists(req_p, lec)) {
                    std::wstring req_w(req_p);
                    bool ok = false;
                    std::wstring load_err;
                    if (project_file::is_project_file(req_w) || fs::path(req_w).extension() == L".autosave") {
                        ok = open_project_path_as_tab(req_w, &load_err);
                    } else if (is_erase_stage_path(req_w)) {
                        LoadedImage new_preview;
                        if (ImageLoader::load_from_file(gfx.get_device(), req_w.c_str(), new_preview)) {
                            active_image = new_preview;
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                app_documents[active_doc_idx].image = active_image;
                                app_documents[active_doc_idx].is_dirty = true;
                                update_doc_layer0_from_image(app_documents[active_doc_idx], active_image);
                            }
                            sync_tabs_to_ui();
                            control_block->view_image_width = active_image.width;
                            control_block->view_image_height = active_image.height;
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                            wcsncpy_s(control_block->preview_path, kMaxPathW, req_w.c_str(), _TRUNCATE);
                            ok = true;
                        } else {
                            load_err = new_preview.error_msg;
                        }
                    } else {
                        ok = open_image_path_as_tab(req_w, true);
                        if (!ok) {
                            load_err = control_block->host_status[0] != L'\0'
                                ? std::wstring(control_block->host_status)
                                : L"Failed to load image";
                        }
                    }

                    if (ok) {
                        control_block->preview_counter++;
                        last_preview_counter = control_block->preview_counter;
                        control_block->mailbox.status = 1;
                        swprintf_s(control_block->mailbox.response_text, L"Loaded: %s", req_p);
                    } else {
                        if (load_err.empty()) load_err = L"Failed to load image";
                        control_block->mailbox.status = -1;
                        wcsncpy_s(control_block->mailbox.response_text, kMaxPathW, load_err.c_str(), _TRUNCATE);
                    }
                } else {
                    control_block->mailbox.status = -1;
                    swprintf_s(control_block->mailbox.response_text, L"File not found");
                }
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            } else if (cmd == static_cast<uint32_t>(IpcCmd::TriggerExport)) {
                wcsncpy_s(control_block->export_output_path, kMaxPathW, control_block->mailbox.path, _TRUNCATE);
                control_block->export_settle_frames = static_cast<uint32_t>(control_block->mailbox.values[0]);
                control_block->export_flags = static_cast<uint32_t>(control_block->mailbox.values[1]);
                wcsncpy_s(control_block->export_input_path, kMaxPathW, control_block->preview_path, _TRUNCATE);
                control_block->export_state = ExportState::Requested;
                control_block->mailbox.status = 1;
                swprintf_s(control_block->mailbox.response_text, L"Export started");
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            }
        }

        // handle drag & drop onto host window (open as new tab unless dropped directly on Layers panel)
        std::vector<std::wstring> dropped_files;
        int drop_x = 0, drop_y = 0;
        if (gfx.get_and_clear_dropped_files(dropped_files, drop_x, drop_y)) {
            last_activity_tp = now;
            const bool has_active_doc = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()));
            const bool on_layers = custom_ui.is_point_in_layers_panel(static_cast<float>(drop_x), static_cast<float>(drop_y));
            for (const auto &dropped_file : dropped_files) {
                std::error_code drop_ec;
                if (!fs::exists(dropped_file, drop_ec)) continue;
                wcsncpy_s(control_block->dropped_file_path, kMaxPathW, dropped_file.c_str(), _TRUNCATE);
                control_block->dropped_file_x = drop_x;
                control_block->dropped_file_y = drop_y;
                control_block->dropped_file_counter++;

                if (!project_file::is_project_file(dropped_file) && on_layers && has_active_doc) {
                    auto &doc = app_documents[active_doc_idx];
                    push_doc_undo(doc, "Drop Image Layer");
                    std::wstring drop_err;
                    if (doc.layer_stack.import_image_layer(dropped_file, gfx.get_device(), &drop_err) >= 0) {
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                        custom_ui.set_status_message("Added layer: " + wide_to_utf8(fs::path(dropped_file).filename().wstring()), false, 3.0f);
                    } else {
                        custom_ui.set_status_message("Drop layer failed: " + wide_to_utf8(drop_err), true, 5.0f);
                    }
                } else {
                    wcsncpy_s(control_block->preview_path, kMaxPathW, dropped_file.c_str(), _TRUNCATE);
                    control_block->preview_counter++;
                }
            }
        }

        // new preview image or project requested
        if (control_block->preview_counter != last_preview_counter) {
            last_activity_tp = now;
            last_preview_counter = control_block->preview_counter;
            std::error_code p_ec;
            if (wcslen(control_block->preview_path) > 0 && fs::exists(control_block->preview_path, p_ec)) {
                if (project_file::is_project_file(control_block->preview_path) ||
                    fs::path(control_block->preview_path).extension() == L".autosave") {
                    open_project_path_as_tab(control_block->preview_path);
                } else if (is_erase_stage_path(control_block->preview_path)) {
                    LoadedImage new_preview;
                    if (ImageLoader::load_from_file(gfx.get_device(), control_block->preview_path, new_preview)) {
                        active_image = new_preview;
                        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                            app_documents[active_doc_idx].image = active_image;
                            app_documents[active_doc_idx].is_dirty = true;
                            update_doc_layer0_from_image(app_documents[active_doc_idx], active_image);
                        }
                        sync_tabs_to_ui();
                        control_block->view_image_width = active_image.width;
                        control_block->view_image_height = active_image.height;
                        sync_depth_to_ipc();
                        custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                    } else if (!new_preview.error_msg.empty()) {
                        set_host_status(control_block, new_preview.error_msg);
                        custom_ui.set_status_message(wide_to_utf8(new_preview.error_msg), true, 6.0f);
                    }
                } else {
                    std::wstring orig_source_path = control_block->preview_path;
                    if (open_image_path_as_tab(orig_source_path, true)) {
                        static bool s_loaded_initial_extra_files = false;
                        if (!s_loaded_initial_extra_files && initial_launch_files.size() > 1) {
                            s_loaded_initial_extra_files = true;
                            for (size_t k = 1; k < initial_launch_files.size(); ++k) {
                                open_image_path_as_tab(initial_launch_files[k], false);
                            }
                            if (!app_documents.empty()) {
                                save_active_doc_state(active_doc_idx);
                                active_doc_idx = 0;
                                restore_active_doc_state(0, false);
                                custom_ui.select_tab(0);
                                sync_tabs_to_ui();
                            }
                        }
                    }
                }
            }
        }

        // Sync standalone effects_enabled & effects_compiling so `ctl status` reflects actual state
        if (control_block && control_block->addon_heartbeat == 0) {
            bool any_fx = false;
            if (!custom_ui.is_master_bypass_active()) {
                for (const auto &fx : custom_ui.get_effects()) {
                    if (fx.enabled) { any_fx = true; break; }
                }
                if (!any_fx && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    for (const auto &L : app_documents[active_doc_idx].layer_stack.layers) {
                        if (!L.visible) continue;
                        for (const auto &fx : L.effects) {
                            if (fx.enabled) { any_fx = true; break; }
                        }
                        if (any_fx) break;
                    }
                }
            }
            control_block->effects_enabled = any_fx ? 1u : 0u;
            control_block->effects_compiling = async_shader_scan.active.load() ? 1u : 0u;
        }

        if (device_lost_latched && control_block && control_block->export_state != ExportState::Idle) {
            control_block->export_error = IPC_ERR_WRITE_FAILED;
            wcsncpy_s(control_block->export_status, kMaxPathW, L"Export aborted: GPU device lost", _TRUNCATE);
            control_block->export_state = ExportState::Failed;
        }

        sync_depth_to_ipc();
    custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);

        if (control_block && control_block->export_state != ExportState::Idle) {
            ipc_clear_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_DEPTH_PEEK);
        }

        // export state machine
        switch (control_block->export_state) {
        case ExportState::Requested: {
            last_activity_tp = now;
            export_capture_wait_frames = 0;
            export_loading_frames = 0;
            last_export_tick = std::chrono::steady_clock::now();

            control_block->export_state = ExportState::Loading;
            update_window_title(L"ShaderLab - Loading Image for Export...");
            set_host_status(control_block, L"Export: loading image " + std::wstring(control_block->export_input_path));

            export_use_active_doc = false;
            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                const auto &adoc = app_documents[active_doc_idx];
                const std::wstring req_in = control_block->export_input_path;
                const bool matches_doc = req_in.empty() ||
                    (!adoc.file_path.empty() && _wcsicmp(req_in.c_str(), adoc.file_path.c_str()) == 0) ||
                    (!adoc.source_path.empty() && _wcsicmp(req_in.c_str(), adoc.source_path.c_str()) == 0);
                if (matches_doc && !adoc.layer_stack.layers.empty() && adoc.layer_stack.doc_width > 0 && adoc.layer_stack.doc_height > 0) {
                    export_use_active_doc = true;
                    active_image = adoc.image;
                    if (active_image.width == 0) active_image.width = adoc.layer_stack.doc_width;
                    if (active_image.height == 0) active_image.height = adoc.layer_stack.doc_height;
                }
            }
            if (!export_use_active_doc) {
                LoadedImage loaded_exp;
                if (!ImageLoader::load_from_file(gfx.get_device(), control_block->export_input_path, loaded_exp)) {
                    control_block->export_error = loaded_exp.error_code ? static_cast<uint32_t>(loaded_exp.error_code) : IPC_ERR_LOAD_FAILED;
                    std::wstring err_w = !loaded_exp.error_msg.empty() ? loaded_exp.error_msg : L"Export failed: could not load image";
                    wcsncpy_s(control_block->export_status, kMaxPathW, err_w.c_str(), _TRUNCATE);
                    control_block->export_state = ExportState::Failed;
                    set_host_status(control_block, err_w);
                    break;
                }
                active_image = std::move(loaded_exp);
            }

            viewport.set_locked(true);
            gfx.set_processing_image(true);

            export_wysiwyg = (control_block->export_flags & EXPORT_FLAG_WYSIWYG) != 0;
            export_transform = viewport.get_transform();
            if (export_wysiwyg) {
                ViewportController::get_rotated_aabb(
                    active_image.width,
                    active_image.height,
                    viewport.get_snapped_angle(),
                    export_canvas_w,
                    export_canvas_h
                );
            } else {
                export_canvas_w = active_image.width;
                export_canvas_h = active_image.height;
            }

            if (export_canvas_w == 0 || export_canvas_h == 0 || export_canvas_w > 16384 || export_canvas_h > 16384) {
                control_block->export_error = IPC_ERR_IMAGE_TOO_LARGE;
                std::wstring err_w = L"Export failed: canvas (" + std::to_wstring(export_canvas_w) + L"x" + std::to_wstring(export_canvas_h) + L") exceeds 16384px limit";
                wcsncpy_s(control_block->export_status, kMaxPathW, err_w.c_str(), _TRUNCATE);
                control_block->export_state = ExportState::Failed;
                gfx.set_processing_image(false);
                viewport.set_locked(false);
                set_host_status(control_block, err_w);
                break;
            }

            export_is_standalone_static = is_standalone_static_export_ready();
            export_resized_swapchain = !export_is_standalone_static;
            if (export_resized_swapchain) {
                if (!gfx.resize_buffers(export_canvas_w, export_canvas_h)) {
                    control_block->export_error = IPC_ERR_RESIZE_FAILED;
                    wcsncpy_s(control_block->export_status, kMaxPathW, L"Export failed: swap chain resize failed", _TRUNCATE);
                    control_block->export_state = ExportState::Failed;
                    gfx.set_processing_image(false);
                    viewport.set_locked(false);
                    set_host_status(control_block, L"Export failed: swap chain resize failed");
                    break;
                }
            }

            sync_depth_to_ipc();
            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);

            if ((control_block->export_flags & EXPORT_FLAG_AUTO_CONVERGE) != 0) {
                settle_cap = 1800u; // 30s safety timeout for Smart Settle (ignores user settle time)
            } else {
                settle_cap = (control_block->export_settle_frames > 0) ? control_block->export_settle_frames : 900;
                settle_cap = std::clamp(settle_cap, 10u, 3600u);
            }

            export_start_effects_ready = control_block->effects_ready;
            export_reload_wait_frames = 0;
            export_effects_initialized = false;
            control_block->export_frame_index = 0;
            control_block->export_converged = 0;
            control_block->export_last_delta = 1.0f;
            flush_frames_remaining = 0;
            settle_detector.reset();

            if (export_is_standalone_static) {
                control_block->export_state = ExportState::Capturing;
            }
            break;
        }
        case ExportState::Rendering: {
            last_activity_tp = now;
            if (export_is_standalone_static) {
                control_block->export_converged = 1;
                control_block->export_state = ExportState::Capturing;
                break;
            }
            gfx.set_depth_render_target();
            gfx.clear_depth_canvas(1.0f);
            if (active_image.has_depth && active_image.depth_srv) {
                if (export_wysiwyg) {
                    blit.render_depth_transformed(
                        gfx.get_context(),
                        active_image.depth_srv.Get(),
                        export_transform,
                        static_cast<float>(export_canvas_w),
                        static_cast<float>(export_canvas_h),
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        active_image.far_plane
                    );
                } else {
                    blit.render_depth(gfx.get_context(), active_image.depth_srv.Get(), active_image.far_plane);
                }
            }

            if (GetForegroundWindow() == gfx.get_hwnd() && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                control_block->export_error = IPC_ERR_CANCELLED;
                wcsncpy_s(control_block->export_status, kMaxPathW, L"Export cancelled by user", _TRUNCATE);
                set_host_status(control_block, L"Export cancelled by user");
                control_block->export_state = ExportState::Failed;
                break;
            }

            ID3D11ShaderResourceView *render_srv = active_image.srv.Get();
            if (export_use_active_doc && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                if (auto *comp_srv = render_doc_composite_srv(app_documents[active_doc_idx], 1.0f / 60.0f)) {
                    render_srv = comp_srv;
                }
            }

            gfx.set_render_target();
            gfx.clear(idle_color);

            if (export_wysiwyg) {
                blit.render_transformed(
                    gfx.get_context(),
                    render_srv,
                    export_transform,
                    static_cast<float>(export_canvas_w),
                    static_cast<float>(export_canvas_h),
                    static_cast<float>(active_image.width),
                    static_cast<float>(active_image.height)
                );
            } else {
                blit.render(gfx.get_context(), render_srv);
            }

            bool unsynced = (control_block->export_flags & EXPORT_FLAG_UNSYNCED) != 0;
            gfx.present(unsynced ? 0u : 1u, 0);

            if (!unsynced) {
                auto now_export = std::chrono::steady_clock::now();
                auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now_export - last_export_tick).count();
                if (elapsed_ms >= 0 && elapsed_ms < 16) {
                    Sleep(static_cast<DWORD>(16 - elapsed_ms));
                }
                last_export_tick = std::chrono::steady_clock::now();
            }

            if (!export_effects_initialized) {
                export_effects_initialized = true;
                control_block->export_frame_index = 0;
                settle_detector.reset();
            }

            control_block->export_frame_index++;

            float cur_sec = static_cast<float>(control_block->export_frame_index) / 60.0f;
            float total_sec = static_cast<float>(settle_cap) / 60.0f;
            int pct = (settle_cap > 0) ? static_cast<int>((control_block->export_frame_index * 100) / settle_cap) : 0;
            pct = std::clamp(pct, 0, 100);
            wchar_t title_buf[256];
            bool auto_converge = (control_block->export_flags & EXPORT_FLAG_AUTO_CONVERGE) != 0;
            if (auto_converge) {
                swprintf_s(title_buf, L"ShaderLab - Exporting (Settling %.1fs - Smart Settle - Esc to cancel)...", cur_sec);
            } else {
                swprintf_s(title_buf, L"ShaderLab - Exporting (Settling %.1fs / %.1fs - %d%% - Esc to cancel)...", cur_sec, total_sec, pct);
            }
            update_window_title(title_buf);

            bool converged = false;
            float delta = 1.0f;
            static constexpr uint32_t kFlushFrames = 30;

            if (flush_frames_remaining > 0) {
                flush_frames_remaining--;
                if (flush_frames_remaining == 0) {
                    control_block->export_state = ExportState::Capturing;
                }
            } else if (auto_converge) {
                // smart settle convergence analysis
                converged = settle_detector.check_convergence(
                    gfx.get_device(),
                    gfx.get_context(),
                    gfx.get_swap_chain(),
                    delta,
                    false
                );
                control_block->export_last_delta = delta;

                if (converged) {
                    control_block->export_converged = 1;
                    flush_frames_remaining = kFlushFrames;
                } else if (control_block->export_frame_index >= settle_cap) {
                    // safety timeout reached (30s)
                    control_block->export_converged = 0;
                    control_block->export_last_delta = settle_detector.get_last_delta();
                    control_block->export_state = ExportState::Capturing;
                }
            } else if (!auto_converge && control_block->export_frame_index >= settle_cap) {
                // manual settle mode: waits the user selected seconds gracefully
                control_block->export_converged = 0;
                flush_frames_remaining = kFlushFrames;
            }
            break;
        }
        case ExportState::Capturing: {
            last_activity_tp = now;
            wchar_t cap_title[256];
            swprintf_s(cap_title, L"ShaderLab - Capturing Native %ux%u...", export_canvas_w, export_canvas_h);
            update_window_title(cap_title);

            if (export_use_active_doc && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()) && !custom_ui.is_master_bypass_active()) {
                auto &adoc = app_documents[active_doc_idx];
                const uint32_t dw = adoc.layer_stack.doc_width > 0 ? adoc.layer_stack.doc_width : adoc.image.width;
                const uint32_t dh = adoc.layer_stack.doc_height > 0 ? adoc.layer_stack.doc_height : adoc.image.height;
                for (const auto &L : adoc.layer_stack.layers) {
                    if (L.visible) ensure_fx_list_compiled(L.effects, L.width, L.height);
                }
                ensure_fx_list_compiled(custom_ui.get_effects(), dw, dh);
            } else if (!export_use_active_doc && !custom_ui.is_master_bypass_active()) {
                ensure_fx_list_compiled(custom_ui.get_effects(), active_image.width, active_image.height);
            }

            ID3D11ShaderResourceView *capture_srv = active_image.srv.Get();
            if (export_use_active_doc && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                if (auto *comp_srv = render_doc_composite_srv(app_documents[active_doc_idx], 1.0f / 60.0f)) {
                    capture_srv = comp_srv;
                }
            } else if (capture_srv && !custom_ui.is_master_bypass_active()) {
                bool any_enabled = false;
                for (const auto &fx : custom_ui.get_effects()) {
                    if (fx.enabled) { any_enabled = true; break; }
                }
                if (any_enabled) {
                    capture_srv = pipeline.process(
                        gfx.get_context(),
                        capture_srv,
                        active_image.width,
                        active_image.height,
                        custom_ui.get_effects(),
                        active_image.has_depth ? active_image.depth_srv.Get() : nullptr,
                        1.0f / 60.0f
                    );
                }
            }

            const fs::path out_file_p(control_block->export_output_path);
            std::wstring out_ext_w = out_file_p.extension().wstring();
            std::transform(out_ext_w.begin(), out_ext_w.end(), out_ext_w.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
            const bool is_png_out = (out_ext_w == L".png");

            bool has_dest_sldp = false;
            DepthMapHeader dest_hdr = {};
            std::vector<float> dest_depth;
            if (is_png_out) {
                has_dest_sldp = read_png_sldp_chunk_wide(out_file_p, dest_hdr, dest_depth);
            }

            bool has_src_sldp = false;
            DepthMapHeader src_hdr = {};
            std::vector<float> src_depth;
            if (is_png_out) {
                auto try_read_src_sldp = [&](const std::wstring &p_str) {
                    if (has_src_sldp || p_str.empty()) return;
                    fs::path sp(p_str);
                    std::wstring sext = sp.extension().wstring();
                    std::transform(sext.begin(), sext.end(), sext.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
                    if (sext == L".png") {
                        has_src_sldp = read_png_sldp_chunk_wide(sp, src_hdr, src_depth);
                    }
                };
                try_read_src_sldp(control_block->export_input_path);
                if (!has_src_sldp && export_use_active_doc && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    try_read_src_sldp(app_documents[active_doc_idx].file_path);
                    try_read_src_sldp(app_documents[active_doc_idx].source_path);
                }
            }

            bool ok = false;
            if (!export_resized_swapchain) {
                const bool is_identity_xform = !export_wysiwyg ||
                    (std::abs(export_transform.angle) < 0.01f &&
                     std::abs(export_transform.zoom - 1.0f) < 0.001f &&
                     std::abs(export_transform.pan_x) < 0.5f &&
                     std::abs(export_transform.pan_y) < 0.5f &&
                     export_canvas_w == active_image.width &&
                     export_canvas_h == active_image.height);
                bool can_save_srv_direct = false;
                if (is_identity_xform && capture_srv) {
                    ComPtr<ID3D11Resource> cap_res;
                    capture_srv->GetResource(&cap_res);
                    ComPtr<ID3D11Texture2D> cap_tex;
                    if (SUCCEEDED(cap_res.As(&cap_tex)) && cap_tex) {
                        D3D11_TEXTURE2D_DESC cdesc = {};
                        cap_tex->GetDesc(&cdesc);
                        if (cdesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM &&
                            cdesc.Width == export_canvas_w && cdesc.Height == export_canvas_h) {
                            can_save_srv_direct = true;
                        }
                    }
                }
                if (can_save_srv_direct) {
                    ok = BackbufferDump::save_srv_to_file(
                        gfx.get_device(), gfx.get_context(), capture_srv, control_block->export_output_path, false);
                } else if (capture_srv) {
                    D3D11_TEXTURE2D_DESC odesc = {};
                    odesc.Width = export_canvas_w;
                    odesc.Height = export_canvas_h;
                    odesc.MipLevels = 1;
                    odesc.ArraySize = 1;
                    odesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    odesc.SampleDesc.Count = 1;
                    odesc.Usage = D3D11_USAGE_DEFAULT;
                    odesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    ComPtr<ID3D11Texture2D> off_tex;
                    ComPtr<ID3D11RenderTargetView> off_rtv;
                    if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&odesc, nullptr, &off_tex)) && off_tex &&
                        SUCCEEDED(gfx.get_device()->CreateRenderTargetView(off_tex.Get(), nullptr, &off_rtv)) && off_rtv) {
                        ID3D11RenderTargetView *rtvs[] = { off_rtv.Get() };
                        gfx.get_context()->OMSetRenderTargets(1, rtvs, nullptr);
                        gfx.get_context()->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
                        gfx.get_context()->RSSetState(nullptr);
                        D3D11_VIEWPORT evp = { 0.0f, 0.0f, static_cast<float>(export_canvas_w), static_cast<float>(export_canvas_h), 0.0f, 1.0f };
                        gfx.get_context()->RSSetViewports(1, &evp);
                        gfx.get_context()->ClearRenderTargetView(off_rtv.Get(), idle_color);
                        if (export_wysiwyg) {
                            blit.render_transformed(
                                gfx.get_context(),
                                capture_srv,
                                export_transform,
                                static_cast<float>(export_canvas_w),
                                static_cast<float>(export_canvas_h),
                                static_cast<float>(active_image.width),
                                static_cast<float>(active_image.height)
                            );
                        } else {
                            blit.render(gfx.get_context(), capture_srv);
                        }
                        ID3D11RenderTargetView *null_rtv = nullptr;
                        gfx.get_context()->OMSetRenderTargets(1, &null_rtv, nullptr);
                        ok = BackbufferDump::save_texture_to_file(
                            gfx.get_device(), gfx.get_context(), off_tex.Get(), control_block->export_output_path, false);
                        gfx.set_render_target();
                        gfx.reset_viewport();
                    }
                }
            } else {
                gfx.set_depth_render_target();
                gfx.clear_depth_canvas(1.0f);
                if (active_image.has_depth && active_image.depth_srv) {
                    if (export_wysiwyg) {
                        blit.render_depth_transformed(
                            gfx.get_context(),
                            active_image.depth_srv.Get(),
                            viewport.get_transform(),
                            static_cast<float>(export_canvas_w),
                            static_cast<float>(export_canvas_h),
                            static_cast<float>(active_image.width),
                            static_cast<float>(active_image.height),
                            active_image.far_plane
                        );
                    } else {
                        blit.render_depth(gfx.get_context(), active_image.depth_srv.Get(), active_image.far_plane);
                    }
                }

                gfx.set_render_target();
                gfx.clear(idle_color);

                if (export_wysiwyg) {
                    blit.render_transformed(
                        gfx.get_context(),
                        capture_srv,
                        viewport.get_transform(),
                        static_cast<float>(export_canvas_w),
                        static_cast<float>(export_canvas_h),
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height)
                    );
                } else {
                    blit.render(gfx.get_context(), capture_srv);
                }

                export_capture_wait_frames++;
                ok = BackbufferDump::capture_to_file(gfx, control_block->export_output_path, export_canvas_w, export_canvas_h);
            }

            if (ok) {
                bool req_embed = (control_block->export_flags & EXPORT_FLAG_EMBED_DEPTH) != 0;
                bool req_sidecar = (control_block->export_flags & EXPORT_FLAG_DEPTH_SIDECAR) != 0;
                bool depth_write_ok = true;
                std::string depth_err;
                if (!is_png_out && req_embed) {
                    req_sidecar = true; // non-PNG fallback
                }

                if (is_png_out) {
                    const bool has_live_pixels = !active_image.depth_pixels.empty() &&
                        active_image.depth_width > 0 && active_image.depth_height > 0 &&
                        active_image.depth_pixels.size() == static_cast<size_t>(active_image.depth_width) * active_image.depth_height;
                    const bool should_embed_live = has_live_pixels && (req_embed || has_src_sldp);
                    const bool should_embed_src = !should_embed_live && has_src_sldp && !src_depth.empty();
                    const bool should_embed_dest = !should_embed_live && !should_embed_src && has_dest_sldp && !dest_depth.empty();

                    if (should_embed_live) {
                        DepthMapHeader c_hdr = {};
                        c_hdr.magic = kDepthMagicSLD1;
                        c_hdr.version = kDepthVersion1;
                        c_hdr.encoding = has_src_sldp ? src_hdr.encoding : 0;
                        c_hdr.width = active_image.depth_width;
                        c_hdr.height = active_image.depth_height;
                        c_hdr.flags = active_image.has_depth ? kDepthFlagValid : (has_src_sldp ? src_hdr.flags : 0u);
                        c_hdr.near_plane = (has_src_sldp && src_hdr.near_plane > 0.0f) ? src_hdr.near_plane : 1.0f;
                        c_hdr.far_plane = active_image.far_plane > 0.0f ? active_image.far_plane : (has_src_sldp && src_hdr.far_plane > 0.0f ? src_hdr.far_plane : 1000.0f);
                        c_hdr.raw_byte_size = static_cast<uint32_t>(active_image.depth_pixels.size() * sizeof(float));
                        c_hdr.timestamp = has_src_sldp
                            ? src_hdr.timestamp
                            : static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count());
                        if (has_src_sldp && src_hdr.game_name[0] != '\0') {
                            memcpy(c_hdr.game_name, src_hdr.game_name, sizeof(c_hdr.game_name));
                        } else {
                            strcpy_s(c_hdr.game_name, "ShaderLab");
                        }
                        std::string inj_err;
                        if (!inject_sldp_wide(out_file_p, c_hdr, active_image.depth_pixels.data(), active_image.depth_pixels.size(), inj_err)) {
                            depth_write_ok = false;
                            depth_err = inj_err.empty() ? "Failed to embed depth chunk" : inj_err;
                            host_log::error("Export", "inject_sldp_wide failed: " + depth_err);
                        }
                    } else if (should_embed_src) {
                        std::string inj_err;
                        if (!inject_sldp_wide(out_file_p, src_hdr, src_depth.data(), src_depth.size(), inj_err)) {
                            depth_write_ok = false;
                            depth_err = inj_err.empty() ? "Failed to preserve source slDp chunk" : inj_err;
                            host_log::error("Export", "inject_sldp_wide(src) failed: " + depth_err);
                        }
                    } else if (should_embed_dest) {
                        std::string inj_err;
                        if (!inject_sldp_wide(out_file_p, dest_hdr, dest_depth.data(), dest_depth.size(), inj_err)) {
                            depth_write_ok = false;
                            depth_err = inj_err.empty() ? "Failed to preserve existing slDp chunk" : inj_err;
                            host_log::error("Export", "inject_sldp_wide(dest) failed: " + depth_err);
                        }
                    }
                }

                if (depth_write_ok && req_sidecar && active_image.has_depth && !active_image.depth_pixels.empty()) {
                    std::filesystem::path sidecar_p(control_block->export_output_path);
                    sidecar_p.replace_extension(".sldepth");
                    SidecarDepthHeader s_hdr = {};
                    s_hdr.magic = kSidecarMagic;
                    s_hdr.version = kSidecarVersion;
                    s_hdr.encoding = 0;
                    s_hdr.width = active_image.depth_width;
                    s_hdr.height = active_image.depth_height;
                    s_hdr.flags = kSidecarFlagValid;
                    s_hdr.far_plane_used = active_image.far_plane;
                    s_hdr.raw_byte_size = static_cast<uint32_t>(active_image.depth_pixels.size() * sizeof(float));
                    s_hdr.timestamp = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count());
                    strcpy_s(s_hdr.game_name, "ShaderLab");
                    std::string side_err;
                    if (!depth_file::write_sidecar(wide_to_utf8(sidecar_p.wstring().c_str()), s_hdr, active_image.depth_pixels.data(), active_image.depth_pixels.size(), side_err)) {
                        depth_write_ok = false;
                        if (depth_err.empty()) depth_err = side_err.empty() ? "Failed to write depth sidecar" : side_err;
                        host_log::error("Export", "write_sidecar failed: " + side_err);
                    }
                }
                if (!depth_write_ok) {
                    control_block->export_error = IPC_ERR_WRITE_FAILED;
                    std::wstring dmsg = L"Export depth failed: " + utf8_to_wide(depth_err);
                    wcsncpy_s(control_block->export_status, kMaxPathW, dmsg.c_str(), _TRUNCATE);
                    set_host_status(control_block, dmsg);
                    control_block->export_state = ExportState::Failed;
                } else {
                    control_block->export_error = IPC_OK;
                    std::wstring status_msg = L"Export complete: " + std::filesystem::path(control_block->export_output_path).filename().wstring();
                    wcsncpy_s(control_block->export_status, kMaxPathW, status_msg.c_str(), _TRUNCATE);
                    control_block->export_state = ExportState::Done;
                }
            } else {
                control_block->export_error = IPC_ERR_WRITE_FAILED;
                wcsncpy_s(control_block->export_status, kMaxPathW, L"Export failed (file write error)", _TRUNCATE);
                control_block->export_state = ExportState::Failed;
            }
            export_capture_wait_frames = 0;

            if (export_resized_swapchain) {
                gfx.present(1, 0);
            }
            break;
        }
        case ExportState::Done:
        case ExportState::Failed: {
            last_activity_tp = now;
            export_capture_wait_frames = 0;
            export_loading_frames = 0;
            if (control_block->export_state == ExportState::Done) {
                update_window_title(L"ShaderLab - Export Complete!");
                if (control_block->export_status[0] != L'\0') {
                    custom_ui.set_status_message(wide_to_utf8(control_block->export_status), false, 4.0f);
                }
            } else {
                update_window_title(L"ShaderLab - Export Failed!");
                std::wstring err_w = control_block->export_status[0] != L'\0'
                    ? std::wstring(control_block->export_status)
                    : (control_block->host_status[0] != L'\0' ? std::wstring(control_block->host_status) : L"Export failed");
                custom_ui.set_status_message(wide_to_utf8(err_w), true, 6.0f);
            }
            viewport.set_locked(false);
            gfx.set_processing_image(false);
            settle_detector.release_resources();
            export_use_active_doc = false;
            if (export_resized_swapchain) {
                export_resized_swapchain = false;
                RECT cr = {};
                if (GetClientRect(gfx.get_hwnd(), &cr) && cr.right > cr.left && cr.bottom > cr.top) {
                    gfx.resize_buffers(static_cast<uint32_t>(cr.right - cr.left), static_cast<uint32_t>(cr.bottom - cr.top));
                }
            }
            export_is_standalone_static = false;
            control_block->export_state = ExportState::Idle;
            sync_depth_to_ipc();
            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
            break;
        }
        case ExportState::Loading: {
            last_activity_tp = now;
            if (export_is_standalone_static) {
                control_block->export_state = ExportState::Capturing;
                break;
            }
            if (GetForegroundWindow() == gfx.get_hwnd() && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                control_block->export_error = IPC_ERR_CANCELLED;
                wcsncpy_s(control_block->export_status, kMaxPathW, L"Export cancelled by user", _TRUNCATE);
                set_host_status(control_block, L"Export cancelled by user");
                control_block->export_state = ExportState::Failed;
                break;
            }
            export_loading_frames++;
            if (export_loading_frames > 300) {
                control_block->export_error = IPC_ERR_TIMEOUT;
                wcsncpy_s(control_block->export_status, kMaxPathW, L"Export failed: loading timed out", _TRUNCATE);
                control_block->export_state = ExportState::Failed;
                set_host_status(control_block, L"Export failed: loading timed out");
                break;
            }

            gfx.set_depth_render_target();
            gfx.clear_depth_canvas(1.0f);
            if (active_image.has_depth && active_image.depth_srv) {
                if (export_wysiwyg) {
                    blit.render_depth_transformed(
                        gfx.get_context(),
                        active_image.depth_srv.Get(),
                        viewport.get_transform(),
                        static_cast<float>(export_canvas_w),
                        static_cast<float>(export_canvas_h),
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        active_image.far_plane
                    );
                } else {
                    blit.render_depth(gfx.get_context(), active_image.depth_srv.Get(), active_image.far_plane);
                }
            }

            gfx.set_render_target();
            gfx.clear(idle_color);

            if (active_image.srv) {
                if (export_wysiwyg) {
                    blit.render_transformed(
                        gfx.get_context(),
                        active_image.srv.Get(),
                        viewport.get_transform(),
                        static_cast<float>(export_canvas_w),
                        static_cast<float>(export_canvas_h),
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height)
                    );
                } else {
                    blit.render(gfx.get_context(), active_image.srv.Get());
                }
            }

            UINT sync = (control_block->export_flags & EXPORT_FLAG_UNSYNCED) ? 0 : 1;
            gfx.present(sync, 0);

            // Present 2 warmup frames so ReShade and the swapchain settle onto the new canvas size
            if (export_loading_frames >= 2) {
                export_start_effects_ready = control_block->effects_ready;
                export_reload_wait_frames = 0;
                export_effects_initialized = false;
                control_block->export_frame_index = 0;
                control_block->export_converged = 0;
                control_block->export_last_delta = 1.0f;
                flush_frames_remaining = 0;
                settle_detector.reset();
                control_block->export_state = ExportState::Rendering;
            }
            break;
        }
        case ExportState::Idle:
        default: {
            export_capture_wait_frames = 0;
            export_loading_frames = 0;

            DWORD fg_pid = 0;
            HWND fg_hwnd = GetForegroundWindow();
            if (fg_hwnd) GetWindowThreadProcessId(fg_hwnd, &fg_pid);
            bool is_app_focused = (fg_pid == GetCurrentProcessId());
            bool want_text = (control_block->view_interaction_flags & VIEW_FLAG_TEXT_INPUT) != 0;
            bool is_d_pressed = (GetAsyncKeyState('D') & 0x8000) != 0;
            bool depth_peek = active_image.has_depth && active_image.depth_srv && is_d_pressed && is_app_focused && !want_text;
            if (control_block) {
                if (depth_peek) {
                    ipc_set_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_DEPTH_PEEK);
                } else {
                    ipc_clear_view_flag(&control_block->view_interaction_flags, VIEW_FLAG_DEPTH_PEEK);
                }
            }

            if (active_image.srv != nullptr) {
                bool has_project = (control_block->active_project_path[0] != L'\0');
                std::wstring fname;
                if (has_project) {
                    fs::path p(control_block->active_project_path);
                    fname = p.filename().wstring();
                } else {
                    if (!display_image_name.empty()) {
                        fname = display_image_name;
                    } else {
                        fs::path p(control_block->preview_path);
                        fname = p.filename().wstring();
                    }
                }
                if (fname.empty()) fname = L"Image";

                bool is_dirty = has_project && (control_block->project_dirty != 0);
                std::wstring dirty_marker = is_dirty ? L"*" : L"";
                std::wstring title = L"ShaderLab - [" + fname + dirty_marker + L"] (" +
                                     std::to_wstring(active_image.width) + L"x" +
                                     std::to_wstring(active_image.height) + L")";
                if (active_image.has_depth) {
                    title += depth_peek ? L" [Depth Peek Active]" : L" [Depth Active]";
                }
                if (viewport.is_before_after_enabled()) {
                    float a = viewport.get_before_after_angle();
                    const wchar_t *sides = L" [Left: Before | Right: After]";
                    if (a >= 45.0f && a < 135.0f) sides = L" [Top: Before | Bottom: After]";
                    else if (a >= 135.0f && a < 225.0f) sides = L" [Right: Before | Left: After]";
                    else if (a >= 225.0f && a < 315.0f) sides = L" [Bottom: Before | Top: After]";
                    title += sides;
                }
                if (is_dirty) {
                    title += L" [unsaved changes]";
                }
                update_window_title(title);
            } else {
                update_window_title(L"ShaderLab");
            }

            // before canvas (for un-erased comparison in before/after split)
            static bool s_was_depth_processing = false;
            static uint32_t s_depth_target_doc_id = 0;
            static size_t s_depth_target_erase_step = 0;
            static std::wstring s_depth_target_path;
            static bool s_was_erase_processing = false;
            static uint32_t s_erase_target_doc_id = 0;
            static bool s_prev_d_pressed = false;
            if (is_d_pressed != s_prev_d_pressed) {
                s_prev_d_pressed = is_d_pressed;
                last_activity_tp = now;
            }
            bool uncompiled_fx = false;
            bool temporal_fx = has_temporal_or_uncompiled_fx(&uncompiled_fx);
            uint64_t now_tick_ms = GetTickCount64();
            bool hud_fade_active = control_block &&
                ((control_block->view_last_rotate_ms != 0 && now_tick_ms - control_block->view_last_rotate_ms < 2500) ||
                 (control_block->view_last_zoom_ms != 0 && now_tick_ms - control_block->view_last_zoom_ms < 2500) ||
                 (control_block->view_last_lock_ms != 0 && now_tick_ms - control_block->view_last_lock_ms < 2500));
            bool mouse_btn_down = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                                  ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                                  ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
            if (s_pending_ipc_snapshot ||
                (control_block && control_block->addon_heartbeat > 0) ||
                !shaderlab::ReShadeAddonHost::get().get_loaded_addons().empty() ||
                async_shader_scan.active.load() ||
                DepthManager::get().is_processing() || DepthManager::get().is_downloading() ||
                EraseTool::get().is_processing() || EraseTool::get().is_downloading() ||
                UpscaleManager::get().is_running() || UpscaleManager::get().is_downloading() ||
                s_was_depth_processing || s_was_erase_processing ||
                prefs_save_pending ||
                custom_ui.is_unsaved_exit_modal_open() ||
                pending_tab_close.mode != PendingTabCloseMode::None ||
                custom_ui.want_capture_keyboard() ||
                custom_ui.get_active_tool() == CustomUI::ActiveTool::Text ||
                viewport.is_panning() || viewport.is_capturing() ||
                depth_peek ||
                temporal_fx || uncompiled_fx ||
                hud_fade_active || mouse_btn_down) {
                last_activity_tp = now;
            }
            const bool should_render_frame = !device_lost_latched &&
                ((now - last_activity_tp) < std::chrono::milliseconds(500));
            idle_can_wait = !should_render_frame && !device_lost_latched;

            if (should_render_frame) {
                bool ba_enabled = (control_block->view_interaction_flags & VIEW_FLAG_BEFORE_AFTER) != 0;
                if (ba_enabled && original_image.srv && control_block->erase_history_step > 0 && !depth_peek) {
                    gfx.set_before_render_target();
                    gfx.clear_before_canvas(idle_color);
                    blit.render_transformed(
                        gfx.get_context(),
                        original_image.srv.Get(),
                        viewport.get_transform(),
                        static_cast<float>(gfx.get_render_width()),
                        static_cast<float>(gfx.get_render_height()),
                        static_cast<float>(original_image.width),
                        static_cast<float>(original_image.height)
                    );
                    control_block->before_canvas_srv_ptr = reinterpret_cast<uint64_t>(gfx.get_before_canvas_srv());
                } else {
                    control_block->before_canvas_srv_ptr = 0;
                }

                gfx.set_depth_render_target();
                gfx.clear_depth_canvas(1.0f);
                if (active_image.has_depth && active_image.depth_srv) {
                    blit.render_depth_transformed(
                        gfx.get_context(),
                        active_image.depth_srv.Get(),
                        viewport.get_transform(),
                        static_cast<float>(gfx.get_render_width()),
                        static_cast<float>(gfx.get_render_height()),
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        active_image.far_plane
                    );
                }

                gfx.set_render_target();
                gfx.clear(idle_color);
            }

            float menu_h = custom_ui.get_menu_bar_height();
            float tool_options_h = custom_ui.get_tool_options_height();
            float toolbar_w = custom_ui.get_toolbar_width();
            float status_bar_h = custom_ui.get_status_bar_height();
            float left_w = custom_ui.get_left_panel_width(gfx.get_render_width());
            float right_w = custom_ui.get_right_panel_width(gfx.get_render_width());

            float viewable_x = toolbar_w + left_w;
            float viewable_y = menu_h + tool_options_h;
            float viewable_w = static_cast<float>(gfx.get_render_width()) - viewable_x - right_w;
            float viewable_h = static_cast<float>(gfx.get_render_height()) - viewable_y - status_bar_h;
            if (viewable_w < 64.0f) viewable_w = 64.0f;
            if (viewable_h < 64.0f) viewable_h = 64.0f;

            viewport.set_viewable_bounds(viewable_x, viewable_y, viewable_w, viewable_h);
            viewport.set_static_zoom(custom_ui.is_static_zoom_active());
            viewport.set_before_after_enabled(custom_ui.is_before_after_active());
            viewport.set_erase_active(custom_ui.is_erase_active());
            viewport.set_hand_tool_active(custom_ui.get_active_tool() == CustomUI::ActiveTool::Hand);

            std::wstring open_path;
            if (custom_ui.pop_open_image_request(open_path)) {
                open_image_path_as_tab(open_path, true);
            }

            if (custom_ui.pop_autosave_recover_all()) {
                auto entries = custom_ui.get_autosave_recovery_entries();
                int recovered = 0;
                for (const auto &e : entries) {
                    std::error_code rec_ec;
                    if (!fs::exists(e.path, rec_ec)) continue;
                    uint32_t alloc_id = next_doc_id++;
                    fs::path ws_dir = get_workspace_root();
                    fs::path proj_ws = ws_dir.empty() ? fs::path() : (ws_dir / doc_stage_dir_key(alloc_id));
                    if (!proj_ws.empty()) {
                        fs::remove_all(proj_ws, rec_ec);
                        fs::create_directories(proj_ws, rec_ec);
                    }
                    std::wstring out_img_path, out_preset_path, load_err;
                    project_file::ProjectManifest manifest;
                    std::vector<project_file::SerializedLayerEntry> out_layers;
                    project_file::ExtraProjectState out_extra;
                    if (project_file::load_project_v2(e.path, proj_ws.wstring(), out_img_path, out_preset_path, manifest, out_layers, load_err, &out_extra)) {
                        LoadedImage rec_img;
                        if (ImageLoader::load_from_file(gfx.get_device(), out_img_path.c_str(), rec_img)) {
                            add_or_open_document(out_img_path, std::move(rec_img), true, alloc_id, L"");
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                auto &rdoc = app_documents[active_doc_idx];
                                rdoc.project_path.clear(); // force Save As
                                rdoc.display_name = L"Recovered_" + fs::path(e.path).stem().wstring();
                                apply_loaded_project_state(rdoc, manifest, out_layers, out_preset_path, out_extra, true);
                            }
                            recovered++;
                        } else {
                            remove_doc_workspace_dir(doc_stage_dir_key(alloc_id));
                            host_log::warn("Autosave", "Failed to decode recovered image: " + wide_to_utf8(rec_img.error_msg));
                        }
                    } else {
                        remove_doc_workspace_dir(doc_stage_dir_key(alloc_id));
                        host_log::warn("Autosave", "Failed to recover snapshot: " + wide_to_utf8(load_err));
                    }
                }
                custom_ui.set_autosave_recovery_entries({});
                custom_ui.set_status_message("Recovered " + std::to_string(recovered) + " autosave snapshot(s)", recovered == 0, 6.0f);
            }
            if (custom_ui.pop_autosave_discard_all()) {
                auto entries = custom_ui.get_autosave_recovery_entries();
                for (const auto &e : entries) {
                    std::error_code dec;
                    fs::remove(e.path, dec);
                }
                custom_ui.set_autosave_recovery_entries({});
                custom_ui.set_status_message("Discarded autosave recovery snapshots", false, 4.0f);
            }

            if (custom_ui.pop_open_attach_depth_dialog()) {
                std::wstring dp;
                if (gui::open_file_dialog(
                        gfx.get_hwnd(),
                        L"Depth Sources (*.sldepth;*.png;*.jpg;*.jpeg;*.exr;*.bmp;*.tga)\0*.sldepth;*.png;*.jpg;*.jpeg;*.exr;*.bmp;*.tga\0All Files (*.*)\0*.*\0",
                        dp)) {
                    // Route through attach depth handler below
                    SidecarDepthHeader sh = {};
                    std::vector<float> depth_floats;
                    std::string d_err;
                    if (depth_file::read_sidecar(wide_to_utf8(dp), sh, depth_floats, d_err) &&
                        sh.width > 0 && sh.height > 0 &&
                        depth_floats.size() == static_cast<size_t>(sh.width) * static_cast<size_t>(sh.height)) {
                        bool is_flat = false; float min_d = 0.0f, max_d = 1.0f;
                        depth_file::sanitize_and_analyze(depth_floats.data(), depth_floats.size(), is_flat, min_d, max_d);
                        D3D11_TEXTURE2D_DESC dtd = {};
                        dtd.Width = sh.width; dtd.Height = sh.height; dtd.MipLevels = 1; dtd.ArraySize = 1;
                        dtd.Format = DXGI_FORMAT_R32_FLOAT; dtd.SampleDesc.Count = 1;
                        dtd.Usage = D3D11_USAGE_IMMUTABLE; dtd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        D3D11_SUBRESOURCE_DATA init = { depth_floats.data(), sh.width * static_cast<UINT>(sizeof(float)), 0 };
                        ComPtr<ID3D11Texture2D> dtex; ComPtr<ID3D11ShaderResourceView> dsrv;
                        if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&dtd, &init, &dtex)) && dtex &&
                            SUCCEEDED(gfx.get_device()->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv)) && dsrv) {
                            active_image.has_depth = true; active_image.is_flat = is_flat;
                            active_image.depth_texture = dtex; active_image.depth_srv = dsrv;
                            active_image.depth_width = sh.width; active_image.depth_height = sh.height;
                            active_image.depth_pixels = std::move(depth_floats);
                            active_image.far_plane = (sh.far_plane_used > 0.0f) ? sh.far_plane_used : active_image.far_plane;
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                app_documents[active_doc_idx].image = active_image;
                                app_documents[active_doc_idx].is_dirty = true;
                            }
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(true, sh.width, sh.height, active_image.far_plane);
                            custom_ui.set_status_message("Attached depth: " + wide_to_utf8(fs::path(dp).filename().wstring()), false);
                            sync_tabs_to_ui();
                        }
                    } else {
                        LoadedImage dimg;
                        if (ImageLoader::load_from_file(gfx.get_device(), dp.c_str(), dimg)) {
                            active_image.has_depth = true;
                            active_image.depth_srv = dimg.has_depth ? dimg.depth_srv : dimg.srv;
                            active_image.depth_texture = dimg.has_depth ? dimg.depth_texture : dimg.texture;
                            active_image.depth_width = dimg.has_depth ? dimg.depth_width : dimg.width;
                            active_image.depth_height = dimg.has_depth ? dimg.depth_height : dimg.height;
                            if (dimg.has_depth) active_image.depth_pixels = std::move(dimg.depth_pixels);
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                app_documents[active_doc_idx].image = active_image;
                                app_documents[active_doc_idx].is_dirty = true;
                            }
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(true, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                            custom_ui.set_status_message("Attached depth: " + wide_to_utf8(fs::path(dp).filename().wstring()), false);
                            sync_tabs_to_ui();
                        } else {
                            custom_ui.set_status_message("Failed to attach depth file", true, 5.0f);
                        }
                    }
                }
            }
            if (custom_ui.pop_remove_depth_request()) {
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    push_doc_undo(doc, "Remove Depth");
                    active_image.has_depth = false;
                    active_image.is_flat = false;
                    active_image.depth_texture.Reset();
                    active_image.depth_srv.Reset();
                    active_image.depth_pixels.clear();
                    active_image.depth_width = 0;
                    active_image.depth_height = 0;
                    doc.image = active_image;
                    doc.is_dirty = true;
                    sync_depth_to_ipc();
                    custom_ui.set_depth_status(false, 0, 0, active_image.far_plane);
                    custom_ui.set_status_message("Depth map removed", false, 4.0f);
                    sync_tabs_to_ui();
                }
            }
            if (custom_ui.pop_export_depth_png_request() && active_image.has_depth && !active_image.depth_pixels.empty()) {
                std::wstring out_p;
                if (gui::save_file_dialog(gfx.get_hwnd(), L"16-bit PNG (*.png)\0*.png\0", L"png", out_p)) {
                    std::string derr;
                    bool ok = false;
                    // CORE-10: export from live depth buffer first (respects crop/flip/attached depth)
                    if (active_image.depth_width > 0 && active_image.depth_height > 0 &&
                        active_image.depth_pixels.size() == static_cast<size_t>(active_image.depth_width) * active_image.depth_height) {
                        fs::path ws_dir = get_workspace_root();
                        std::error_code tec;
                        if (!ws_dir.empty()) fs::create_directories(ws_dir, tec);
                        fs::path tmp_sc = ws_dir / L"export_depth_tmp.sldepth";
                        SidecarDepthHeader hdr{};
                        hdr.width = active_image.depth_width;
                        hdr.height = active_image.depth_height;
                        hdr.flags = kSidecarFlagValid;
                        hdr.far_plane_used = active_image.far_plane > 0.0f ? active_image.far_plane : 1000.0f;
                        if (depth_file::write_sidecar(wide_to_utf8(tmp_sc.wstring()), hdr, active_image.depth_pixels.data(), active_image.depth_pixels.size(), derr)) {
                            fs::path tmp_png = tmp_sc; tmp_png.replace_extension(L".png");
                            ok = DepthManager::get().export_depth(tmp_png.wstring(), out_p, true, derr);
                            fs::remove(tmp_sc, tec);
                        }
                    }
                    if (!ok) {
                        std::wstring base_p = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) ? app_documents[active_doc_idx].file_path : L"";
                        std::error_code bec;
                        if (!base_p.empty() && fs::exists(base_p, bec)) {
                            ok = DepthManager::get().export_depth(base_p, out_p, true, derr);
                        }
                    }
                    custom_ui.set_status_message(ok ? "Exported 16-bit depth PNG" : ("Depth export failed: " + derr), !ok, 5.0f);
                }
            }
            if (custom_ui.pop_export_depth_sldepth_request() && active_image.has_depth && !active_image.depth_pixels.empty()) {
                std::wstring out_p;
                if (gui::save_file_dialog(gfx.get_hwnd(), L"ShaderLab Depth (*.sldepth)\0*.sldepth\0", L"sldepth", out_p)) {
                    SidecarDepthHeader hdr{};
                    hdr.width = active_image.depth_width;
                    hdr.height = active_image.depth_height;
                    hdr.flags = kSidecarFlagValid;
                    hdr.far_plane_used = active_image.far_plane > 0.0f ? active_image.far_plane : 1000.0f;
                    std::string derr;
                    bool ok = depth_file::write_sidecar(wide_to_utf8(out_p), hdr, active_image.depth_pixels.data(), active_image.depth_pixels.size(), derr);
                    custom_ui.set_status_message(ok ? "Exported .sldepth sidecar" : ("Depth export failed: " + derr), !ok, 5.0f);
                }
            }

            int switch_to_tab = -1;
            if (custom_ui.pop_switch_tab_request(switch_to_tab)) {
                if (switch_to_tab >= 0 && switch_to_tab < static_cast<int>(app_documents.size()) && switch_to_tab != active_doc_idx) {
                    save_active_doc_state(active_doc_idx);
                    active_doc_idx = switch_to_tab;
                    restore_active_doc_state(active_doc_idx, false);
                    sync_tabs_to_ui();
                }
            }

            int close_tab_idx = -1;
            if (custom_ui.pop_close_tab_request(close_tab_idx)) {
                close_document(close_tab_idx);
            }

            int keep_tab_idx = -1;
            if (custom_ui.pop_close_other_tabs_request(keep_tab_idx)) {
                close_other_documents(keep_tab_idx);
            }

            if (custom_ui.pop_close_all_tabs_request()) {
                close_all_documents();
            }

            int dup_tab_idx = -1;
            if (custom_ui.pop_duplicate_tab_request(dup_tab_idx)) {
                duplicate_document(dup_tab_idx);
            }

            std::wstring attach_path;
            if (custom_ui.pop_attach_depth_request(attach_path)) {
                SidecarDepthHeader sh = {};
                std::vector<float> depth_floats;
                std::string d_err;
                bool ok = false;
                if (depth_file::read_sidecar(wide_to_utf8(attach_path), sh, depth_floats, d_err) &&
                    sh.width > 0 && sh.height > 0 &&
                    depth_floats.size() == static_cast<size_t>(sh.width) * static_cast<size_t>(sh.height)) {
                    bool is_flat = false;
                    float min_d = 0.0f, max_d = 1.0f;
                    depth_file::sanitize_and_analyze(depth_floats.data(), depth_floats.size(), is_flat, min_d, max_d);
                    D3D11_TEXTURE2D_DESC dtd = {};
                    dtd.Width = sh.width;
                    dtd.Height = sh.height;
                    dtd.MipLevels = 1;
                    dtd.ArraySize = 1;
                    dtd.Format = DXGI_FORMAT_R32_FLOAT;
                    dtd.SampleDesc.Count = 1;
                    dtd.Usage = D3D11_USAGE_IMMUTABLE;
                    dtd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA init = {};
                    init.pSysMem = depth_floats.data();
                    init.SysMemPitch = sh.width * sizeof(float);
                    ComPtr<ID3D11Texture2D> dtex;
                    ComPtr<ID3D11ShaderResourceView> dsrv;
                    if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&dtd, &init, &dtex)) && dtex &&
                        SUCCEEDED(gfx.get_device()->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv)) && dsrv) {
                        active_image.has_depth = true;
                        active_image.is_flat = is_flat;
                        active_image.depth_texture = dtex;
                        active_image.depth_srv = dsrv;
                        active_image.depth_width = sh.width;
                        active_image.depth_height = sh.height;
                        active_image.depth_pixels = std::move(depth_floats);
                        active_image.far_plane = (sh.far_plane_used > 0.0f) ? sh.far_plane_used : active_image.far_plane;
                        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                            app_documents[active_doc_idx].image = active_image;
                            app_documents[active_doc_idx].is_dirty = true;
                        }
                        sync_depth_to_ipc();
                        custom_ui.set_depth_status(true, sh.width, sh.height, active_image.far_plane);
                        custom_ui.set_status_message("Attached depth: " + wide_to_utf8(fs::path(attach_path).filename().wstring()), false);
                        sync_tabs_to_ui();
                        ok = true;
                    }
                } else {
                    LoadedImage depth_img;
                    if (ImageLoader::load_from_file(gfx.get_device(), attach_path.c_str(), depth_img)) {
                        active_image.has_depth = true;
                        active_image.depth_srv = depth_img.srv;
                        active_image.depth_texture = depth_img.texture;
                        active_image.depth_width = depth_img.width;
                        active_image.depth_height = depth_img.height;
                        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                            app_documents[active_doc_idx].image = active_image;
                            app_documents[active_doc_idx].is_dirty = true;
                        }
                        sync_depth_to_ipc();
                        custom_ui.set_depth_status(true, depth_img.width, depth_img.height, active_image.far_plane);
                        custom_ui.set_status_message("Attached depth image: " + wide_to_utf8(fs::path(attach_path).filename().wstring()), false);
                        sync_tabs_to_ui();
                        ok = true;
                    }
                }
                if (!ok) {
                    std::string err_msg = d_err.empty() ? "Failed to attach depth file" : ("Failed to attach depth: " + d_err);
                    custom_ui.set_status_message(err_msg, true);
                    set_host_status(control_block, utf8_to_wide(err_msg));
                }
            }

            if (custom_ui.pop_reset_view_request()) {
                viewport.reset();
            }
            if (custom_ui.pop_fit_view_request()) {
                viewport.zoom_fit(active_image.width, active_image.height);
            }
            if (custom_ui.pop_100_view_request()) {
                viewport.zoom_100(active_image.width, active_image.height);
            }
            if (custom_ui.pop_200_view_request()) {
                viewport.zoom_200(active_image.width, active_image.height);
            }
            if (custom_ui.pop_zoom_in_request()) {
                viewport.zoom_by(1.25f);
            }
            if (custom_ui.pop_zoom_out_request()) {
                viewport.zoom_by(0.80f);
            }

            if (custom_ui.pop_clear_mask_request()) {
                custom_ui.clear_erase_strokes();
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    app_documents[active_doc_idx].erase_strokes.clear();
                    app_documents[active_doc_idx].erase_undo_stack.clear();
                    app_documents[active_doc_idx].erase_redo_stack.clear();
                    EraseTool::get().save_document_state(app_documents[active_doc_idx].erase_state);
                    sync_tabs_to_ui();
                }
            }

            std::wstring add_shader_p;
            if (custom_ui.pop_add_shader_request(add_shader_p)) {
                ShaderLabEffect new_fx;
                std::string compile_err;
                const uint32_t target_w = active_image.width > 0 ? active_image.width : 1280u;
                const uint32_t target_h = active_image.height > 0 ? active_image.height : 720u;
                if (pipeline.load_and_compile_shader(gfx.get_device(), add_shader_p, target_w, target_h, new_fx, compile_err)) {
                    if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                        push_doc_undo(app_documents[active_doc_idx], "Add " + new_fx.name);
                    }
                    auto fx_list = custom_ui.get_effects();
                    fx_list.push_back(std::move(new_fx));
                    custom_ui.set_effects(fx_list);
                    custom_ui.set_selected_effect_idx(static_cast<int>(fx_list.size()) - 1);
                    custom_ui.select_right_panel_tab(0);
                    if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                        app_documents[active_doc_idx].effects = fx_list;
                        app_documents[active_doc_idx].is_dirty = true;
                        sync_tabs_to_ui();
                    }
                    set_host_status(control_block, L"Loaded shader: " + fs::path(add_shader_p).filename().wstring());
                } else {
                    set_host_status(control_block, L"Shader compile error: " + utf8_to_wide(compile_err));
                }
            }

            // Lifecycle: Save / Save As / Export / Export As / Exit / Preferences / Autosave
            {
                static uint32_t s_last_save_proj = 0;
                static uint32_t s_last_save_proj_as = 0;
                static uint32_t s_last_export_img = 0;
                static uint32_t s_last_export_img_as = 0;
                static auto s_last_autosave_tp = std::chrono::steady_clock::now();

                std::wstring req_path;
                if (custom_ui.pop_save_project_request() ||
                    (control_block && control_block->request_save_project != s_last_save_proj)) {
                    if (control_block) s_last_save_proj = control_block->request_save_project;
                    do_save_project(active_doc_idx, false);
                }
                if (custom_ui.pop_save_project_as_request(req_path) ||
                    (control_block && control_block->request_save_project_as != s_last_save_proj_as)) {
                    if (control_block) s_last_save_proj_as = control_block->request_save_project_as;
                    do_save_project(active_doc_idx, true, req_path);
                }
                if (custom_ui.pop_export_image_request() ||
                    (control_block && control_block->request_export_image != s_last_export_img)) {
                    if (control_block) s_last_export_img = control_block->request_export_image;
                    do_export_image(active_doc_idx, false);
                }
                if (custom_ui.pop_export_image_as_request(req_path) ||
                    (control_block && control_block->request_export_image_as != s_last_export_img_as)) {
                    if (control_block) s_last_export_img_as = control_block->request_export_image_as;
                    do_export_image(active_doc_idx, true, req_path);
                }
                shaderlab::ReShadeAddonHost::get().set_viewport_size(gfx.get_render_width(), gfx.get_render_height());
                CustomUI::NewBlankImageRequest blank_req;
                if (custom_ui.pop_new_blank_image_request(blank_req)) {
                    const uint32_t bw = std::clamp(blank_req.width, 16u, 16384u);
                    const uint32_t bh = std::clamp(blank_req.height, 16u, 16384u);
                    const uint8_t r8 = static_cast<uint8_t>(std::clamp(blank_req.bg_rgba[0], 0.0f, 1.0f) * 255.0f + 0.5f);
                    const uint8_t g8 = static_cast<uint8_t>(std::clamp(blank_req.bg_rgba[1], 0.0f, 1.0f) * 255.0f + 0.5f);
                    const uint8_t b8 = static_cast<uint8_t>(std::clamp(blank_req.bg_rgba[2], 0.0f, 1.0f) * 255.0f + 0.5f);
                    const uint8_t a8 = static_cast<uint8_t>(std::clamp(blank_req.bg_rgba[3], 0.0f, 1.0f) * 255.0f + 0.5f);
                    std::vector<uint8_t> pixels;
                    bool alloc_ok = true;
                    try {
                        pixels.resize(static_cast<size_t>(bw) * static_cast<size_t>(bh) * 4u);
                    } catch (const std::bad_alloc &) {
                        alloc_ok = false;
                    }
                    if (!alloc_ok) {
                        host_log::error("Host", "New Blank Image out of memory for " + std::to_string(bw) + "x" + std::to_string(bh));
                        custom_ui.set_status_message("Failed to allocate blank image (out of memory)", true, 6.0f);
                    } else {
                        for (size_t px = 0; px < static_cast<size_t>(bw) * bh; ++px) {
                            pixels[px * 4u + 0] = r8;
                            pixels[px * 4u + 1] = g8;
                            pixels[px * 4u + 2] = b8;
                            pixels[px * 4u + 3] = a8;
                        }
                        D3D11_TEXTURE2D_DESC td{};
                        td.Width = bw;
                        td.Height = bh;
                        td.MipLevels = 1;
                        td.ArraySize = 1;
                        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                        td.SampleDesc.Count = 1;
                        td.Usage = D3D11_USAGE_DEFAULT;
                        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        D3D11_SUBRESOURCE_DATA init{};
                        init.pSysMem = pixels.data();
                        init.SysMemPitch = bw * 4u;
                        LoadedImage blank_img;
                        blank_img.width = bw;
                        blank_img.height = bh;
                        if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&td, &init, &blank_img.texture)) && blank_img.texture &&
                            SUCCEEDED(gfx.get_device()->CreateShaderResourceView(blank_img.texture.Get(), nullptr, &blank_img.srv)) && blank_img.srv) {
                            add_or_open_document(L"", std::move(blank_img), false, 0, L"");
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                if (!blank_req.name.empty()) {
                                    app_documents[active_doc_idx].display_name = utf8_to_wide(blank_req.name);
                                }
                                app_documents[active_doc_idx].is_dirty = true;
                                sync_tabs_to_ui();
                            }
                        } else {
                            host_log::error("Host", "Failed to create D3D11 texture/SRV for New Blank Image");
                            custom_ui.set_status_message("Failed to create GPU texture for blank image", true, 6.0f);
                        }
                    }
                }
                if (custom_ui.pop_open_prefs_request()) {
                    custom_ui.open_prefs_modal();
                }
                if (custom_ui.pop_reload_shaders_request()) {
                    pipeline.clear_external_runtimes();
                    async_shader_scan.start();
                }
                if (custom_ui.pop_save_and_exit_request()) {
                    bool all_saved = true;
                    save_active_doc_state(active_doc_idx);
                    for (int di = 0; di < static_cast<int>(app_documents.size()); ++di) {
                        if (app_documents[di].is_dirty) {
                            if (!do_save_project(di, false)) {
                                all_saved = false;
                                break;
                            }
                        }
                    }
                    if (all_saved) {
                        confirmed_exit = true;
                        PostMessageW(gfx.get_hwnd(), WM_CLOSE, 0, 0);
                    }
                }
                if (custom_ui.pop_force_exit_without_saving_request()) {
                    confirmed_exit = true;
                    PostMessageW(gfx.get_hwnd(), WM_CLOSE, 0, 0);
                }
                if (prefs.autosave_interval_min > 0 && !app_documents.empty()) {
                    auto elapsed_min = std::chrono::duration_cast<std::chrono::minutes>(now - s_last_autosave_tp).count();
                    if (elapsed_min >= prefs.autosave_interval_min) {
                        s_last_autosave_tp = now;
                        save_active_doc_state(active_doc_idx);
                        fs::path autosave_dir = host_log::get_config_dir() / L"autosave";
                        std::error_code aec;
                        fs::create_directories(autosave_dir, aec);
                        int saved_count = 0;
                        for (int di = 0; di < static_cast<int>(app_documents.size()); ++di) {
                            const auto &adoc = app_documents[di];
                            if (!adoc.is_dirty) continue;
                            fs::path snap_path = autosave_dir / (L"pid_" + std::to_wstring(GetCurrentProcessId()) + L"_doc_" + std::to_wstring(adoc.id) + L".autosave");
                            ProjectSnapshotPayload payload;
                            std::string payload_err;
                            if (!build_project_snapshot_payload(adoc, L"autosave_depth_", payload, payload_err)) {
                                host_log::warn_w("Autosave", L"Snapshot payload failed for doc " + adoc.display_name + L": " + utf8_to_wide(payload_err));
                                continue;
                            }
                            std::wstring aerr;
                            std::wstring src_img = (!adoc.file_path.empty() && fs::exists(adoc.file_path, aec)) ? adoc.file_path : adoc.source_path;
                            if (project_file::save_project_v2(
                                    snap_path.wstring(),
                                    src_img,
                                    payload.preset_ini,
                                    payload.vs,
                                    payload.ds,
                                    payload.layers,
                                    payload.canvas_w,
                                    payload.canvas_h,
                                    adoc.layer_stack.active_index,
                                    aerr,
                                    &payload.extra)) {
                                saved_count++;
                            } else {
                                host_log::warn_w("Autosave", L"Snapshot failed for doc " + adoc.display_name + L": " + aerr);
                            }
                        }
                        if (saved_count > 0) {
                            host_log::info("Autosave", "Saved " + std::to_string(saved_count) + " recovery snapshot(s)");
                        }
                    }
                }
            }

            // Sync active layer status & viewport angle to UI
            custom_ui.sync_viewport_angle(viewport.get_transform().angle);
            {
                gui::LayerStatusView lview;
                gui::TextCaretPreview tpreview;
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    const auto &stack = app_documents[active_doc_idx].layer_stack;
                    if (const auto *al = stack.active_layer()) {
                        lview.valid = true;
                        lview.active_index = stack.active_index;
                        lview.count = static_cast<int>(stack.layers.size());
                        lview.layer_name = al->name;
                        lview.blend_mode_name = blend_mode_name(al->blend_mode);
                        lview.opacity_pct = static_cast<int>(std::lround(al->opacity * 100.0f));
                        lview.fill_pct = static_cast<int>(std::lround(al->fill_opacity * 100.0f));
                        lview.offset_x = al->offset_x;
                        lview.offset_y = al->offset_y;
                        lview.rotation_deg = al->rotation_deg;
                        lview.scale_x = al->scale_x;
                        lview.scale_y = al->scale_y;
                        lview.width = al->width;
                        lview.height = al->height;
                        lview.visible = al->visible;
                        lview.lock_alpha = al->lock_alpha;
                        lview.lock_pixels = al->lock_pixels;
                        lview.lock_position = al->lock_position;

                        tpreview.active = al->is_text_layer;
                        tpreview.doc_x = al->offset_x;
                        tpreview.doc_y = al->offset_y;
                        tpreview.doc_w = static_cast<float>(al->width);
                        tpreview.doc_h = static_cast<float>(al->height);
                        tpreview.editing = (custom_ui.get_right_panel_tab() == 4 ||
                                            custom_ui.get_active_tool() == CustomUI::ActiveTool::Text);
                    }
                }
                custom_ui.set_active_layer_view(lview);
                custom_ui.set_text_caret_preview(tpreview);
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer()) {
                        std::vector<gui::ShaderLabEffect> updated_fx;
                        if (custom_ui.pop_layer_effects_update(updated_fx)) {
                            al->effects = std::move(updated_fx);
                            doc.is_dirty = true;
                        }
                        custom_ui.sync_active_layer_effects(al->id, al->effects);
                    }
                }
            }

            // Canvas Tools: Rotate & Horizon / Flip / Move / Raster Undo-Redo / Crop
            {
                float req_angle = 0.0f;
                bool req_constrain = false;
                if (custom_ui.pop_rotate_angle_request(req_angle, req_constrain)) {
                    ViewportTransform xf = viewport.get_transform();
                    xf.angle = HorizonAlignState::normalize_angle_360(req_angle);
                    if (req_constrain && active_image.width > 0 && active_image.height > 0) {
                        const float min_scale = HorizonAlignState::compute_constrain_zoom_scale(
                            active_image.width, active_image.height, req_angle);
                        if (xf.zoom < min_scale) {
                            xf.zoom = min_scale;
                        }
                    }
                    viewport.set_transform(xf);
                    if (control_block) {
                        viewport.sync_to_block(control_block);
                        last_synced_xform_ver = control_block->view_transform_version;
                    }
                }

                bool flip_h = custom_ui.pop_flip_horizontal_request();
                bool flip_v = custom_ui.pop_flip_vertical_request();
                if ((flip_h || flip_v) && active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    push_doc_undo(doc, flip_h ? "Flip Horizontal" : "Flip Vertical");
                    const uint32_t doc_w = doc.layer_stack.doc_width > 0 ? doc.layer_stack.doc_width : active_image.width;
                    const uint32_t doc_h = doc.layer_stack.doc_height > 0 ? doc.layer_stack.doc_height : active_image.height;
                    bool any_flipped = false;
                    for (auto &layer : doc.layer_stack.layers) {
                        if (layer.lock_pixels || layer.width == 0 || layer.height == 0 ||
                            layer.rgba_pixels.size() != static_cast<size_t>(layer.width) * layer.height * 4) {
                            continue;
                        }
                        const uint32_t lw = layer.width;
                        const uint32_t lh = layer.height;
                        std::vector<uint8_t> flipped(layer.rgba_pixels.size());
                        for (uint32_t y = 0; y < lh; ++y) {
                            const uint32_t sy = flip_v ? (lh - 1 - y) : y;
                            for (uint32_t x = 0; x < lw; ++x) {
                                const uint32_t sx = flip_h ? (lw - 1 - x) : x;
                                const size_t src_i = (static_cast<size_t>(sy) * lw + sx) * 4;
                                const size_t dst_i = (static_cast<size_t>(y) * lw + x) * 4;
                                std::memcpy(&flipped[dst_i], &layer.rgba_pixels[src_i], 4);
                            }
                        }
                        layer.rgba_pixels = std::move(flipped);
                        if (flip_h && doc_w > 0) {
                            layer.offset_x = static_cast<float>(doc_w) - static_cast<float>(lw) - layer.offset_x;
                        }
                        if (flip_v && doc_h > 0) {
                            layer.offset_y = static_cast<float>(doc_h) - static_cast<float>(lh) - layer.offset_y;
                        }
                        if ((flip_h != flip_v) && std::abs(layer.rotation_deg) > 1e-4f) {
                            layer.rotation_deg = -layer.rotation_deg;
                        }
                        layer.mark_dirty();
                        layer.sync_to_gpu(gfx.get_device(), gfx.get_context());
                        any_flipped = true;
                    }
                    if (any_flipped && active_image.has_depth && !active_image.depth_pixels.empty() &&
                        active_image.depth_width > 0 && active_image.depth_height > 0) {
                        const uint32_t dw = active_image.depth_width;
                        const uint32_t dh = active_image.depth_height;
                        std::vector<float> fdepth(active_image.depth_pixels.size());
                        for (uint32_t y = 0; y < dh; ++y) {
                            const uint32_t sy = flip_v ? (dh - 1 - y) : y;
                            for (uint32_t x = 0; x < dw; ++x) {
                                const uint32_t sx = flip_h ? (dw - 1 - x) : x;
                                fdepth[static_cast<size_t>(y) * dw + x] = active_image.depth_pixels[static_cast<size_t>(sy) * dw + sx];
                            }
                        }
                        D3D11_TEXTURE2D_DESC td = {};
                        td.Width = dw; td.Height = dh; td.MipLevels = 1; td.ArraySize = 1;
                        td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1;
                        td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        D3D11_SUBRESOURCE_DATA init = {}; init.pSysMem = fdepth.data(); init.SysMemPitch = dw * sizeof(float);
                        ComPtr<ID3D11Texture2D> dtex; ComPtr<ID3D11ShaderResourceView> dsrv;
                        if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&td, &init, &dtex)) &&
                            SUCCEEDED(gfx.get_device()->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv))) {
                            active_image.depth_texture = dtex;
                            active_image.depth_srv = dsrv;
                            active_image.depth_pixels = std::move(fdepth);
                            doc.image.depth_texture = dtex;
                            doc.image.depth_srv = dsrv;
                            doc.image.depth_pixels = active_image.depth_pixels;
                            sync_depth_to_ipc();
                        }
                    }
                    if (any_flipped) {
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                    }
                }

                float mdx = 0.0f, mdy = 0.0f;
                if (custom_ui.pop_move_delta_request(mdx, mdy) &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer(); al && !al->lock_position) {
                        push_doc_undo(doc, "Move Layer", "move_layer_drag_" + std::to_string(al->id));
                        al->offset_x += mdx;
                        al->offset_y += mdy;
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                    }
                }

                float abs_ox = 0.0f, abs_oy = 0.0f;
                if (custom_ui.pop_set_layer_offset_request(abs_ox, abs_oy) &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer(); al && !al->lock_position) {
                        push_doc_undo(doc, "Set Layer Offset", "set_offset_" + std::to_string(al->id));
                        al->offset_x = abs_ox;
                        al->offset_y = abs_oy;
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                    }
                }

                float abs_sx = 1.0f, abs_sy = 1.0f;
                if (custom_ui.pop_set_layer_scale_request(abs_sx, abs_sy) &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer(); al && !al->lock_position) {
                        push_doc_undo(doc, "Scale Layer", "scale_layer_" + std::to_string(al->id));
                        al->scale_x = abs_sx;
                        al->scale_y = abs_sy;
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                    }
                }

                if (custom_ui.pop_center_layer_request() &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer(); al && !al->lock_position) {
                        push_doc_undo(doc, "Center Layer");
                        al->offset_x = (static_cast<float>(doc.layer_stack.doc_width) - static_cast<float>(al->width)) * 0.5f;
                        al->offset_y = (static_cast<float>(doc.layer_stack.doc_height) - static_cast<float>(al->height)) * 0.5f;
                        doc.is_dirty = true;
                        sync_tabs_to_ui();
                    }
                }

                int cx = 0, cy = 0, cw = 0, ch = 0;
                if (custom_ui.pop_crop_request(cx, cy, cw, ch) && cw > 0 && ch > 0 &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    push_doc_undo(doc, "Crop Document");
                    const uint32_t old_w = active_image.width;
                    const uint32_t old_h = active_image.height;
                    doc.layer_stack.crop_all_layers(
                        static_cast<uint32_t>((std::max)(0, cx)),
                        static_cast<uint32_t>((std::max)(0, cy)),
                        static_cast<uint32_t>(cw),
                        static_cast<uint32_t>(ch),
                        gfx.get_device()
                    );
                    if (active_image.has_depth && !active_image.depth_pixels.empty() &&
                        active_image.depth_width > 0 && active_image.depth_height > 0 && old_w > 0 && old_h > 0) {
                        const float sx = static_cast<float>(active_image.depth_width) / static_cast<float>(old_w);
                        const float sy = static_cast<float>(active_image.depth_height) / static_cast<float>(old_h);
                        const int dcx = static_cast<int>(std::lround(cx * sx));
                        const int dcy = static_cast<int>(std::lround(cy * sy));
                        const int dcw = (std::max)(1, static_cast<int>(std::lround(cw * sx)));
                        const int dch = (std::max)(1, static_cast<int>(std::lround(ch * sy)));
                        std::vector<float> cropped_depth;
                        if (crop_float_buffer(active_image.depth_pixels, active_image.depth_width, active_image.depth_height,
                                              dcx, dcy, dcw, dch, cropped_depth)) {
                            D3D11_TEXTURE2D_DESC td = {};
                            td.Width = static_cast<UINT>(dcw);
                            td.Height = static_cast<UINT>(dch);
                            td.MipLevels = 1;
                            td.ArraySize = 1;
                            td.Format = DXGI_FORMAT_R32_FLOAT;
                            td.SampleDesc.Count = 1;
                            td.Usage = D3D11_USAGE_IMMUTABLE;
                            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                            D3D11_SUBRESOURCE_DATA init = {};
                            init.pSysMem = cropped_depth.data();
                            init.SysMemPitch = static_cast<UINT>(dcw) * sizeof(float);
                            ComPtr<ID3D11Texture2D> dtex;
                            ComPtr<ID3D11ShaderResourceView> dsrv;
                            if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&td, &init, &dtex)) &&
                                SUCCEEDED(gfx.get_device()->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv))) {
                                active_image.depth_texture = dtex;
                                active_image.depth_srv = dsrv;
                                active_image.depth_width = static_cast<uint32_t>(dcw);
                                active_image.depth_height = static_cast<uint32_t>(dch);
                                active_image.depth_pixels = std::move(cropped_depth);
                            }
                        }
                    }
                    active_image.width = static_cast<uint32_t>(cw);
                    active_image.height = static_cast<uint32_t>(ch);
                    // CORE-25: keep active_image/original_image GPU textures synced to cropped layer stack
                    if (!doc.layer_stack.layers.empty() && doc.layer_stack.layers.front().texture && doc.layer_stack.layers.front().srv) {
                        active_image.texture = doc.layer_stack.layers.front().texture;
                        active_image.srv = doc.layer_stack.layers.front().srv;
                    }
                    doc.image = active_image;
                    original_image = active_image;
                    doc.original_image = active_image;
                    doc.is_dirty = true;
                    custom_ui.get_crop_state().reset(active_image.width, active_image.height);
                    viewport.zoom_fit(active_image.width, active_image.height);
                    if (control_block) {
                        control_block->view_image_width = active_image.width;
                        control_block->view_image_height = active_image.height;
                    }
                    sync_depth_to_ipc();
                    custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                    sync_tabs_to_ui();
                }
            }

            // Feature #14: AI Super-Resolution Upscaler
            {
                static fs::path s_pending_upscale_input_png;
                auto &upscaler = UpscaleManager::get();
                if (upscaler.pop_upscale_request() &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    fs::path ws_dir = get_workspace_root() / doc_stage_dir_key(doc.id);
                    std::error_code ec;
                    fs::create_directories(ws_dir, ec);
                    fs::path in_png = ws_dir / L"upscale_input.png";
                    ID3D11ShaderResourceView *comp_srv = render_doc_composite_srv(doc, dt);
                    if (comp_srv && BackbufferDump::save_srv_to_file(
                            gfx.get_device(), gfx.get_context(), comp_srv, in_png.c_str(), true)) {
                        s_pending_upscale_input_png = in_png;
                        fs::path depth_src;
                        if (active_image.has_depth && !doc.file_path.empty()) {
                            fs::path candidate = fs::path(doc.file_path).replace_extension(L".sldepth");
                            if (fs::exists(candidate, ec)) {
                                depth_src = candidate;
                            }
                        }
                        upscaler.start_upscale(in_png, active_image.width, active_image.height, depth_src);
                    }
                }

                fs::path up_img_path, up_depth_path;
                std::string up_err;
                if (upscaler.consume_completed_result(up_img_path, up_depth_path, up_err)) {
                    if (!s_pending_upscale_input_png.empty()) {
                        std::error_code rm_ec;
                        fs::remove(s_pending_upscale_input_png, rm_ec);
                        s_pending_upscale_input_png.clear();
                    }
                    if (up_err.empty() && !up_img_path.empty() && fs::exists(up_img_path) &&
                        active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                        LoadedImage up_loaded;
                        if (ImageLoader::load_from_file(gfx.get_device(), up_img_path.c_str(), up_loaded)) {
                            // P4-T3: reload upscaled .sldepth sidecar if generated
                            std::error_code up_ec;
                            if (!up_depth_path.empty() && fs::exists(up_depth_path, up_ec)) {
                                SidecarDepthHeader dh = {};
                                std::vector<float> dfloats;
                                std::string derr;
                                if (depth_file::read_sidecar(wide_to_utf8(up_depth_path.wstring()), dh, dfloats, derr) &&
                                    dh.width > 0 && dh.height > 0 && dh.width <= 16384 && dh.height <= 16384 &&
                                    dfloats.size() == static_cast<size_t>(dh.width) * static_cast<size_t>(dh.height)) {
                                    bool is_flat = (dh.flags & kSidecarFlagFlat) != 0;
                                    float mn = 1.0f, mx = 0.0f;
                                    depth_file::sanitize_and_analyze(dfloats.data(), dfloats.size(), is_flat, mn, mx);
                                    D3D11_TEXTURE2D_DESC td = {};
                                    td.Width = dh.width; td.Height = dh.height; td.MipLevels = 1; td.ArraySize = 1;
                                    td.Format = DXGI_FORMAT_R32_FLOAT; td.SampleDesc.Count = 1;
                                    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                                    D3D11_SUBRESOURCE_DATA init = {}; init.pSysMem = dfloats.data(); init.SysMemPitch = dh.width * sizeof(float);
                                    ComPtr<ID3D11Texture2D> dtex; ComPtr<ID3D11ShaderResourceView> dsrv;
                                    if (SUCCEEDED(gfx.get_device()->CreateTexture2D(&td, &init, &dtex)) &&
                                        SUCCEEDED(gfx.get_device()->CreateShaderResourceView(dtex.Get(), nullptr, &dsrv))) {
                                        up_loaded.depth_texture = dtex;
                                        up_loaded.depth_srv = dsrv;
                                        up_loaded.depth_width = dh.width;
                                        up_loaded.depth_height = dh.height;
                                        up_loaded.far_plane = dh.far_plane_used > 0.0f ? dh.far_plane_used : 1000.0f;
                                        up_loaded.has_depth = !is_flat;
                                        up_loaded.is_flat = is_flat;
                                        up_loaded.min_depth = mn;
                                        up_loaded.max_depth = mx;
                                        up_loaded.depth_pixels = std::move(dfloats);
                                    }
                                }
                            }
                            auto &doc = app_documents[active_doc_idx];
                            push_doc_undo(doc, "AI Upscale");
                            active_image = up_loaded;
                            doc.image = active_image;
                            doc.file_path = up_img_path.wstring();
                            doc.layer_stack.clear();
                            update_doc_layer0_from_image(doc, active_image);
                            doc.is_dirty = true;
                            custom_ui.get_crop_state().reset(active_image.width, active_image.height);
                            viewport.zoom_fit(active_image.width, active_image.height);
                            if (control_block) {
                                control_block->view_image_width = active_image.width;
                                control_block->view_image_height = active_image.height;
                            }
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                            sync_tabs_to_ui();
                            if (!up_err.empty()) {
                                set_host_status(control_block, L"Upscaled (warning): " + utf8_to_wide(up_err));
                                custom_ui.set_status_message("Upscaled with warning: " + up_err, true, 6.0f);
                            } else {
                                set_host_status(control_block, L"Upscaled to " + std::to_wstring(active_image.width) + L"x" + std::to_wstring(active_image.height));
                            }
                        }
                    } else if (!up_err.empty()) {
                        set_host_status(control_block, L"Upscale failed: " + utf8_to_wide(up_err));
                    }
                }
            }

            // Feature #15: System Text Tool
            {
                auto &text_engine = shaderlab::TextToolEngine::get();
                float tx = 0.0f, ty = 0.0f;
                if (text_engine.pop_create_layer_request(tx, ty) &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    const uint32_t doc_w = doc.layer_stack.doc_width > 0 ? doc.layer_stack.doc_width : active_image.width;
                    const uint32_t doc_h = doc.layer_stack.doc_height > 0 ? doc.layer_stack.doc_height : active_image.height;
                    if (doc_w > 0 && doc_h > 0) {
                        push_doc_undo(doc, "Add Text Layer");
                        int new_idx = doc.layer_stack.add_empty_layer("Text Layer", gfx.get_device());
                        if (new_idx >= 0) {
                            auto &layer = doc.layer_stack.layers[new_idx];
                            layer.is_text_layer = true;
                            text_engine.apply_settings_to_layer(layer);
                            if (text_engine.rasterize_text_layer(gfx.get_device(), layer, doc_w, doc_h, gfx.get_context())) {
                                if (tx >= 0.0f && ty >= 0.0f) {
                                    layer.offset_x = tx;
                                    layer.offset_y = ty;
                                } else {
                                    layer.offset_x = (static_cast<float>(doc_w) - static_cast<float>(layer.width)) * 0.5f;
                                    layer.offset_y = (static_cast<float>(doc_h) - static_cast<float>(layer.height)) * 0.5f;
                                }
                            }
                            doc.is_dirty = true;
                            sync_tabs_to_ui();
                        }
                    }
                }
                if (text_engine.pop_live_update_request() &&
                    active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer(); al && al->is_text_layer) {
                        if (al->lock_pixels) {
                            custom_ui.set_status_message("Cannot edit text: layer is locked", true, 3.0f);
                        } else {
                            push_doc_undo(doc, "Edit Text Layer", "text_layer_" + std::to_string(al->id));
                            const uint32_t doc_w = doc.layer_stack.doc_width > 0 ? doc.layer_stack.doc_width : active_image.width;
                            const uint32_t doc_h = doc.layer_stack.doc_height > 0 ? doc.layer_stack.doc_height : active_image.height;
                            const float prev_w = static_cast<float>(al->width);
                            text_engine.apply_settings_to_layer(*al);
                            if (text_engine.rasterize_text_layer(gfx.get_device(), *al, doc_w, doc_h, gfx.get_context())) {
                                const float dw = static_cast<float>(al->width) - prev_w;
                                if (al->text_align == 1) al->offset_x -= dw * 0.5f;
                                else if (al->text_align == 2) al->offset_x -= dw;
                                doc.is_dirty = true;
                                sync_tabs_to_ui();
                            } else {
                                custom_ui.set_status_message("Text rasterization failed", true, 4.0f);
                            }
                        }
                    }
                }
            }

            std::string depth_enc;
            float depth_far = 1000.0f;
            if (custom_ui.pop_generate_depth_request(depth_enc, depth_far)) {
                std::wstring active_path = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                    ? app_documents[active_doc_idx].file_path : current_image_path;
                size_t cur_erase_step = EraseTool::get().get_current_erase_step();
                if (cur_erase_step > 0) {
                    std::wstring stage_p = EraseTool::get().get_current_stage_path();
                    if (!stage_p.empty() && fs::exists(stage_p)) {
                        active_path = stage_p;
                    }
                }
                if (active_path.empty() || !fs::exists(active_path)) {
                    custom_ui.set_depth_status_text("Save or open an image file before generating depth.", false);
                    if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                        app_documents[active_doc_idx].depth_status_text = custom_ui.get_depth_status_text();
                    }
                } else {
                    s_depth_target_doc_id = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                        ? app_documents[active_doc_idx].id : 0;
                    s_depth_target_erase_step = cur_erase_step;
                    s_depth_target_path = active_path;
                    bool triggered = DepthManager::get().trigger_depth_estimate(
                        active_path,
                        depth_far,
                        false,
                        depth_enc,
                        custom_ui.get_depth_input_size(),
                        custom_ui.get_depth_gamma(),
                        custom_ui.get_depth_near_threshold(),
                        custom_ui.get_depth_sky_threshold(),
                        custom_ui.get_depth_edge_refine(),
                        custom_ui.is_depth_invert(),
                        custom_ui.get_depth_smooth_normals(),
                        custom_ui.get_depth_smooth_radius(),
                        custom_ui.get_depth_smooth_eps()
                    );
                    if (triggered) {
                        s_was_depth_processing = true;
                        custom_ui.set_depth_status_text("Running Depth-Anything-V2 (" + depth_enc + ")...", true);
                    } else {
                        std::string err = DepthManager::get().get_last_error();
                        custom_ui.set_depth_status_text(err.empty() ? "Failed to trigger depth estimation." : err, false);
                        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                            app_documents[active_doc_idx].depth_status_text = custom_ui.get_depth_status_text();
                        }
                    }
                }
            }

            if (DepthManager::get().is_processing()) {
                s_was_depth_processing = true;
                bool on_depth_doc = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()) &&
                    app_documents[active_doc_idx].id == s_depth_target_doc_id);
                if (on_depth_doc) {
                    std::string dst = DepthManager::get().get_status();
                    if (!dst.empty()) custom_ui.set_depth_status_text(dst, true);
                } else {
                    std::string saved_st = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                        ? app_documents[active_doc_idx].depth_status_text : "";
                    custom_ui.set_depth_status_text(saved_st, false);
                }
            } else if (s_was_depth_processing) {
                s_was_depth_processing = false;
                int target_doc_idx = (s_depth_target_doc_id != 0) ? find_doc_by_id(s_depth_target_doc_id) : active_doc_idx;
                bool on_target_doc = (target_doc_idx >= 0 && target_doc_idx == active_doc_idx);
                std::string err = DepthManager::get().get_last_error();
                if (!err.empty()) {
                    if (target_doc_idx >= 0 && target_doc_idx < static_cast<int>(app_documents.size())) {
                        app_documents[target_doc_idx].depth_status_text = err;
                    }
                    if (on_target_doc) {
                        custom_ui.set_depth_status_text(err, false);
                    }
                } else if (target_doc_idx >= 0 && target_doc_idx < static_cast<int>(app_documents.size()) &&
                           !s_depth_target_path.empty() && fs::exists(s_depth_target_path)) {
                    LoadedImage depth_reloaded;
                    if (ImageLoader::load_from_file(gfx.get_device(), s_depth_target_path.c_str(), depth_reloaded) &&
                        depth_reloaded.has_depth && depth_reloaded.depth_srv) {
                        auto apply_depth = [&](LoadedImage &img) {
                            img.has_depth = depth_reloaded.has_depth;
                            img.depth_srv = depth_reloaded.depth_srv;
                            img.depth_texture = depth_reloaded.depth_texture;
                            img.depth_width = depth_reloaded.depth_width;
                            img.depth_height = depth_reloaded.depth_height;
                            img.is_flat = depth_reloaded.is_flat;
                            img.min_depth = depth_reloaded.min_depth;
                            img.max_depth = depth_reloaded.max_depth;
                            img.depth_pixels = std::move(depth_reloaded.depth_pixels);
                            img.far_plane = depth_reloaded.far_plane;
                        };
                        auto &tdoc = app_documents[target_doc_idx];
                        apply_depth(tdoc.image);
                        tdoc.is_dirty = true;
                        tdoc.depth_status_text.clear();
                        if (on_target_doc && control_block) {
                            control_block->project_dirty = 1;
                        }
                        if (s_depth_target_erase_step > 0) {
                            fs::path sc_p = s_depth_target_path;
                            sc_p.replace_extension(L".sldepth");
                            if (fs::exists(sc_p) && s_depth_target_erase_step < tdoc.erase_state.stages.size()) {
                                tdoc.erase_state.stages[s_depth_target_erase_step].sidecar = sc_p.wstring();
                            }
                        }
                        if (on_target_doc) {
                            active_image = tdoc.image;
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                            custom_ui.set_depth_status_text("", false);
                        }
                        sync_tabs_to_ui();
                    } else {
                        app_documents[target_doc_idx].depth_status_text = "Depth generated, but sidecar failed to load.";
                        if (on_target_doc) {
                            custom_ui.set_depth_status_text("Depth generated, but sidecar failed to load.", false);
                        }
                    }
                } else if (on_target_doc) {
                    custom_ui.set_depth_status_text("", false);
                }
            }

            // Apply completed EraseTool stage transitions (from LaMa daemon/CLI worker or Undo/Redo Erase)
            {
                std::vector<StageEvent> stage_events;
                {
                    std::lock_guard<std::mutex> lock(g_pending_stage.mtx);
                    if (!g_pending_stage.queue.empty()) {
                        stage_events = std::move(g_pending_stage.queue);
                        g_pending_stage.queue.clear();
                    }
                }

                for (const auto &ev : stage_events) {
                    if (ev.img_path.empty()) continue;
                    int target_doc_idx = ev.dir_key.empty() ? active_doc_idx : find_doc_by_dir_key(ev.dir_key);
                    if (target_doc_idx < 0 || target_doc_idx >= static_cast<int>(app_documents.size())) {
                        if (!ev.dir_key.empty()) {
                            EraseTool::remove_stage_cache_dir(ev.dir_key);
                        }
                        continue;
                    }

                    auto &tdoc = app_documents[target_doc_idx];
                    bool is_active_doc = (target_doc_idx == active_doc_idx);
                    LoadedImage stage_img;
                    if (ImageLoader::load_from_file(gfx.get_device(), ev.img_path.c_str(), stage_img) && stage_img.srv) {
                        push_doc_undo(tdoc, "AI Object Erase");
                        if (!stage_img.has_depth && tdoc.image.has_depth && tdoc.image.depth_srv) {
                            stage_img.has_depth = tdoc.image.has_depth;
                            stage_img.depth_srv = tdoc.image.depth_srv;
                            stage_img.depth_texture = tdoc.image.depth_texture;
                            stage_img.depth_width = tdoc.image.depth_width;
                            stage_img.depth_height = tdoc.image.depth_height;
                            stage_img.is_flat = tdoc.image.is_flat;
                            stage_img.min_depth = tdoc.image.min_depth;
                            stage_img.max_depth = tdoc.image.max_depth;
                            stage_img.depth_pixels = tdoc.image.depth_pixels;
                            stage_img.far_plane = tdoc.image.far_plane;
                        }
                        tdoc.image = stage_img;
                        update_doc_layer0_from_image(tdoc, stage_img);
                        tdoc.erase_strokes.clear();
                        tdoc.erase_undo_stack.clear();
                        tdoc.erase_redo_stack.clear();
                        tdoc.erase_step = static_cast<uint32_t>(ev.step);
                        tdoc.erase_count = static_cast<uint32_t>(ev.total);
                        tdoc.is_dirty = tdoc.is_dirty || (ev.step > 0);
                        tdoc.inpaint_status_text.clear();

                        if (is_active_doc) {
                            active_image = stage_img;
                            custom_ui.clear_erase_strokes();
                            custom_ui.set_erase_strokes({}, {}, {});
                            EraseTool::get().save_document_state(tdoc.erase_state);
                            if (control_block) {
                                control_block->erase_history_step = static_cast<uint32_t>(ev.step);
                                control_block->erase_history_count = static_cast<uint32_t>(ev.total);
                            }
                            sync_depth_to_ipc();
                            custom_ui.set_depth_status(active_image.has_depth, active_image.depth_width, active_image.depth_height, active_image.far_plane);
                            custom_ui.set_inpaint_status_text("", false);
                        } else {
                            tdoc.erase_state.mask.clear();
                            tdoc.erase_state.mask_white_px = 0;
                            tdoc.erase_state.undo_stack.clear();
                            tdoc.erase_state.redo_stack.clear();
                            tdoc.erase_state.last_error.clear();
                            tdoc.erase_state.stages.resize(ev.step + 1);
                            tdoc.erase_state.stages[ev.step] = { ev.img_path, ev.sidecar_path };
                            tdoc.erase_state.stage_idx = ev.step;
                            tdoc.erase_count = tdoc.erase_state.stages.empty() ? 0u : static_cast<uint32_t>(tdoc.erase_state.stages.size() - 1);
                        }
                        sync_tabs_to_ui();
                        std::cout << "[Inpaint] Reloaded stage " << ev.step << "/" << ev.total << " (" << wide_to_utf8(ev.dir_key.c_str()) << "): " << wide_to_utf8(ev.img_path) << std::endl;
                    } else {
                        std::string load_err = wide_to_utf8(stage_img.error_msg);
                        if (load_err.empty()) load_err = "Failed to load inpainting stage texture.";
                        std::cerr << "[Inpaint] ERROR: " << load_err << std::endl;
                        tdoc.inpaint_status_text = "Failed to load inpainting result: " + load_err;
                        if (is_active_doc) {
                            custom_ui.set_inpaint_status_text(tdoc.inpaint_status_text, false);
                        }
                    }
                }
            }

            if (EraseTool::get().is_processing()) {
                s_was_erase_processing = true;
                std::wstring proc_key = EraseTool::get().get_processing_dir_key();
                std::wstring active_key = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                    ? app_documents[active_doc_idx].erase_state.stage_dir_key : L"";
                if (proc_key.empty() || _wcsicmp(proc_key.c_str(), active_key.c_str()) == 0) {
                    std::string st = EraseTool::get().get_status();
                    custom_ui.set_inpaint_status_text(st.empty() ? "Inpainting with LaMa Big HD..." : st, true);
                } else {
                    std::string saved_st = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                        ? app_documents[active_doc_idx].inpaint_status_text : "";
                    custom_ui.set_inpaint_status_text(saved_st, false);
                }
            } else if (s_was_erase_processing) {
                s_was_erase_processing = false;
                int target_doc_idx = (s_erase_target_doc_id != 0) ? find_doc_by_id(s_erase_target_doc_id) : active_doc_idx;
                bool on_target_doc = (target_doc_idx >= 0 && target_doc_idx == active_doc_idx);
                std::string err = EraseTool::get().get_last_error();
                if (!err.empty()) {
                    if (target_doc_idx >= 0 && target_doc_idx < static_cast<int>(app_documents.size())) {
                        app_documents[target_doc_idx].inpaint_status_text = "Failed: " + err;
                        app_documents[target_doc_idx].erase_state.last_error = err;
                    }
                    if (on_target_doc) {
                        custom_ui.set_inpaint_status_text("Failed: " + err, false);
                    }
                } else if (on_target_doc) {
                    custom_ui.set_inpaint_status_text("", false);
                }
            }

            std::vector<std::vector<ImVec2>> inpaint_strokes;
            float inpaint_rad = 24.0f;
            if (custom_ui.pop_inpaint_request(inpaint_strokes, inpaint_rad)) {
                auto &erase_tool = EraseTool::get();
                if (erase_tool.is_processing()) {
                    custom_ui.set_inpaint_status_text("Inpainting already in progress...", true);
                } else if (!active_image.texture || active_image.width == 0 || active_image.height == 0) {
                    custom_ui.set_inpaint_status_text("No active image to inpaint.", false);
                } else {
                    if (!erase_tool.has_mask_edits() && !inpaint_strokes.empty()) {
                        custom_ui.sync_erase_strokes_to_tool(active_image.width, active_image.height);
                    }
                    if (!erase_tool.has_mask_edits()) {
                        custom_ui.set_inpaint_status_text("Erase mask is empty. Paint a region first.", false);
                    } else if (!erase_tool.is_model_present()) {
                        custom_ui.set_inpaint_status_text("LaMa model weights not found. Click Download.", false);
                    } else if (erase_tool.find_lama_script_path().empty()) {
                        custom_ui.set_inpaint_status_text("Inpaint script not found: tools/lama/run_lama.py", false);
                    } else {
                        std::wstring doc_key = L"default";
                        if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                            doc_key = app_documents[active_doc_idx].erase_state.stage_dir_key;
                            if (doc_key.empty()) {
                                doc_key = doc_stage_dir_key(app_documents[active_doc_idx].id);
                                app_documents[active_doc_idx].erase_state.stage_dir_key = doc_key;
                            }
                        }
                        erase_tool.set_stage_dir_key(doc_key);

                        fs::path ws_dir = get_workspace_root() / doc_key;
                        std::error_code ec;
                        fs::create_directories(ws_dir, ec);

                        std::wstring active_path = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                            ? app_documents[active_doc_idx].file_path : current_image_path;

                        std::wstring tool_base = erase_tool.get_base_image_path();
                        bool needs_tex_export = active_path.empty() || !fs::exists(active_path, ec) ||
                            (control_block && control_block->erase_history_step > 0 && !tool_base.empty() && _wcsicmp(tool_base.c_str(), active_path.c_str()) != 0);
                        if (needs_tex_export) {
                            fs::path base_tmp = ws_dir / L"erase_active_base.png";
                            if (BackbufferDump::save_texture_to_file(gfx.get_device(), gfx.get_context(), active_image.texture.Get(), base_tmp.c_str())) {
                                active_path = base_tmp.wstring();
                            }
                        }

                        fs::path mask_temp = ws_dir / L"erase_mask.png";
                        if (!erase_tool.export_mask_png(mask_temp.wstring(), active_image.width, active_image.height)) {
                            custom_ui.set_inpaint_status_text("Failed to export inpaint mask file.", false);
                        } else if (erase_tool.trigger_erase(active_path, mask_temp.wstring())) {
                            s_was_erase_processing = true;
                            s_erase_target_doc_id = (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size()))
                                ? app_documents[active_doc_idx].id : 0;
                            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                                erase_tool.save_document_state(app_documents[active_doc_idx].erase_state);
                            }
                            custom_ui.set_inpaint_status_text("Inpainting with LaMa Big HD...", true);
                        } else {
                            std::string err = erase_tool.get_last_error();
                            custom_ui.set_inpaint_status_text(err.empty() ? "Failed to start LaMa inpainting." : err, false);
                        }
                    }
                }
            }

            if (!should_render_frame) {
                break;
            }

            bool effective_depth_peek = depth_peek || custom_ui.is_depth_peek_active();
            active_image.far_plane = custom_ui.get_depth_far_plane();
            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                app_documents[active_doc_idx].image.far_plane = active_image.far_plane;
            }

            D3D11_VIEWPORT vp = {};
            vp.TopLeftX = viewable_x;
            vp.TopLeftY = viewable_y;
            vp.Width = viewable_w;
            vp.Height = viewable_h;
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;

            if (effective_depth_peek && active_image.has_depth && active_image.depth_srv) {
                gfx.set_render_target();
                gfx.get_context()->RSSetViewports(1, &vp);
                blit.render_depth_preview(
                    gfx.get_context(),
                    active_image.depth_srv.Get(),
                    viewport.get_transform(),
                    viewable_w,
                    viewable_h,
                    static_cast<float>(active_image.width),
                    static_cast<float>(active_image.height),
                    active_image.far_plane,
                    custom_ui.is_depth_invert()
                );
            } else if (active_image.srv) {
                ID3D11ShaderResourceView *comp_srv = active_image.srv.Get();
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    comp_srv = resolve_doc_base_srv(app_documents[active_doc_idx], dt);
                }

                // FX-06: advance pipeline frame timer once per rendered frame (not per layer pass)
                pipeline.advance_frame(dt);

                ID3D11ShaderResourceView *display_srv = nullptr;
                if (custom_ui.is_master_bypass_active()) {
                    display_srv = comp_srv;
                } else {
                    last_compiled_fx_w = active_image.width;
                    last_compiled_fx_h = active_image.height;
                    display_srv = pipeline.process(
                        gfx.get_context(),
                        comp_srv,
                        active_image.width,
                        active_image.height,
                        custom_ui.get_effects(),
                        active_image.has_depth ? active_image.depth_srv.Get() : nullptr,
                        dt
                    );
                }

                // FX-03: sync async shader compile errors onto UI rows for tooltip/badge feedback
                for (auto &fx : custom_ui.get_effects_mut()) {
                    const std::string key = !fx.file_path.empty() ? fx.file_path : fx.name;
                    fx.compile_error = pipeline.get_compile_error(key);
                }

                gfx.set_render_target();
                gfx.get_context()->RSSetViewports(1, &vp);

                if (custom_ui.is_before_after_active() && scissor_rs) {
                    float split_norm = std::clamp(0.5f + custom_ui.get_before_after_split(), 0.05f, 0.95f);
                    float split_px = viewable_w * split_norm;

                    // 1. Left side (Before / Original)
                    D3D11_RECT scissor_left = {};
                    scissor_left.left = static_cast<LONG>(viewable_x);
                    scissor_left.top = static_cast<LONG>(viewable_y);
                    scissor_left.right = static_cast<LONG>(viewable_x + split_px);
                    scissor_left.bottom = static_cast<LONG>(viewable_y + viewable_h);

                    ID3D11ShaderResourceView *before_srv =
                        (control_block && control_block->erase_history_step > 0 && original_image.srv)
                            ? original_image.srv.Get()
                            : comp_srv;
                    gfx.get_context()->RSSetState(scissor_rs.Get());
                    gfx.get_context()->RSSetScissorRects(1, &scissor_left);
                    blit.render_transformed(
                        gfx.get_context(),
                        before_srv,
                        viewport.get_transform(),
                        viewable_w,
                        viewable_h,
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        true
                    );

                    // 2. Right side (After / Processed)
                    D3D11_RECT scissor_right = {};
                    scissor_right.left = static_cast<LONG>(viewable_x + split_px);
                    scissor_right.top = static_cast<LONG>(viewable_y);
                    scissor_right.right = static_cast<LONG>(viewable_x + viewable_w);
                    scissor_right.bottom = static_cast<LONG>(viewable_y + viewable_h);

                    gfx.get_context()->RSSetScissorRects(1, &scissor_right);
                    blit.render_transformed(
                        gfx.get_context(),
                        display_srv,
                        viewport.get_transform(),
                        viewable_w,
                        viewable_h,
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        true
                    );

                    gfx.get_context()->RSSetState(nullptr);
                } else {
                    blit.render_transformed(
                        gfx.get_context(),
                        display_srv,
                        viewport.get_transform(),
                        viewable_w,
                        viewable_h,
                        static_cast<float>(active_image.width),
                        static_cast<float>(active_image.height),
                        true
                    );
                }
            }

            gfx.reset_viewport();

            if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                bool has_mask = !custom_ui.get_erase_strokes().empty() || EraseTool::get().has_mask_edits();
                if (has_mask && !app_documents[active_doc_idx].is_dirty) {
                    app_documents[active_doc_idx].is_dirty = true;
                    sync_tabs_to_ui();
                }
            }

            {
                gui::LayerStatusView lview;
                gui::TextCaretPreview tpreview;
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    const auto &stack = app_documents[active_doc_idx].layer_stack;
                    if (const auto *al = stack.active_layer()) {
                        lview.valid = true;
                        lview.active_index = stack.active_index;
                        lview.count = static_cast<int>(stack.layers.size());
                        lview.layer_name = al->name;
                        lview.blend_mode_name = blend_mode_name(al->blend_mode);
                        lview.opacity_pct = static_cast<int>(std::lround(al->opacity * 100.0f));
                        lview.fill_pct = static_cast<int>(std::lround(al->fill_opacity * 100.0f));
                        lview.offset_x = al->offset_x;
                        lview.offset_y = al->offset_y;
                        lview.rotation_deg = al->rotation_deg;
                        lview.scale_x = al->scale_x;
                        lview.scale_y = al->scale_y;
                        lview.width = al->width;
                        lview.height = al->height;
                        lview.visible = al->visible;
                        lview.lock_alpha = al->lock_alpha;
                        lview.lock_pixels = al->lock_pixels;
                        lview.lock_position = al->lock_position;

                        tpreview.active = al->is_text_layer;
                        tpreview.doc_x = al->offset_x;
                        tpreview.doc_y = al->offset_y;
                        tpreview.doc_w = static_cast<float>(al->width);
                        tpreview.doc_h = static_cast<float>(al->height);
                        tpreview.editing = (custom_ui.get_right_panel_tab() == 4 ||
                                            custom_ui.get_active_tool() == CustomUI::ActiveTool::Text);
                    }
                }
                custom_ui.set_active_layer_view(lview);
                custom_ui.set_text_caret_preview(tpreview);
                if (active_doc_idx >= 0 && active_doc_idx < static_cast<int>(app_documents.size())) {
                    auto &doc = app_documents[active_doc_idx];
                    if (auto *al = doc.layer_stack.active_layer()) {
                        std::vector<gui::ShaderLabEffect> updated_fx;
                        if (custom_ui.pop_layer_effects_update(updated_fx)) {
                            al->effects = std::move(updated_fx);
                            doc.is_dirty = true;
                        }
                        custom_ui.sync_active_layer_effects(al->id, al->effects);
                    }
                }
            }

            float display_zoom = viewport.get_transform().zoom;
            if (active_image.width > 0 && active_image.height > 0) {
                float view_w = (std::max)(1.0f, static_cast<float>(gfx.get_render_width()) - custom_ui.get_toolbar_width() - custom_ui.get_left_panel_width(gfx.get_render_width()) - custom_ui.get_right_panel_width(gfx.get_render_width()));
                float view_h = (std::max)(1.0f, static_cast<float>(gfx.get_render_height()) - custom_ui.get_menu_bar_height() - custom_ui.get_tab_bar_height() - custom_ui.get_status_bar_height());
                float rad = viewport.get_transform().angle * (3.14159265358979323846f / 180.0f);
                float rot_w = (std::max)(1.0f, std::fabs(std::cos(rad) * active_image.width) + std::fabs(std::sin(rad) * active_image.height));
                float rot_h = (std::max)(1.0f, std::fabs(std::sin(rad) * active_image.width) + std::fabs(std::cos(rad) * active_image.height));
                float fit_scale = (std::min)(view_w / rot_w, view_h / rot_h);
                display_zoom = viewport.get_transform().zoom * fit_scale;
            }
            custom_ui.begin_frame();
            custom_ui.render(
                gfx.get_render_width(),
                gfx.get_render_height(),
                active_image.width,
                active_image.height,
                viewport.get_transform().zoom,
                viewport.get_transform().pan_x,
                viewport.get_transform().pan_y,
                display_zoom
            );
            custom_ui.end_frame();

            if (s_pending_ipc_snapshot) {
                s_pending_ipc_snapshot = false;
                bool ok = BackbufferDump::capture_to_file(gfx, s_pending_snapshot_path, gfx.get_render_width(), gfx.get_render_height());
                control_block->mailbox.status = ok ? 1 : -1;
                if (ok) {
                    swprintf_s(control_block->mailbox.response_text, L"Snapshot captured: %ux%u", gfx.get_render_width(), gfx.get_render_height());
                } else {
                    swprintf_s(control_block->mailbox.response_text, L"Failed to capture snapshot");
                }
                MemoryBarrier();
                control_block->mailbox.seq_handled = control_block->mailbox.seq_request;
            }

            // sync interval: only allow unsynced present during active export,
            // keep vsync on in live preview so gpu doesnt melt at 1000+ fps
            UINT sync = 1;
            if (control_block && control_block->export_state != ExportState::Idle && (control_block->export_flags & EXPORT_FLAG_UNSYNCED)) {
                sync = 0;
            }
            HRESULT phr = gfx.present(sync, 0);
            if (gfx.is_device_lost() || phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
                if (!device_lost_latched) {
                    device_lost_latched = true;
                    wchar_t rbuf[32] = {};
                    swprintf_s(rbuf, L"0x%08lX", static_cast<unsigned long>(gfx.get_device_removed_reason()));
                    std::wstring dmsg = L"GPU device lost (" + std::wstring(rbuf) + L") — save/restart ShaderLab";
                    set_host_status(control_block, dmsg);
                    custom_ui.set_status_message(wide_to_utf8(dmsg), true, 30.0f);
                    update_window_title(L"ShaderLab - [GPU Device Lost - Save & Restart]");
                }
                gfx.clear_device_lost_alert();
            } else if (FAILED(phr) && phr != DXGI_STATUS_OCCLUDED) {
                host_log::warn("GfxDevice", "Present returned hr=" + std::to_string(phr));
            }
            break;
        }
        }
    }

    if (prefs_save_pending) {
        prefs_save_pending = false;
        gui::save_preferences_json(prefs);
    }
    async_shader_scan.stop();
    EraseTool::get().set_stage_callback(nullptr);
    EraseTool::get().stop_worker();
    UpscaleManager::get().shutdown();
    shaderlab::TextToolEngine::get().shutdown();
    layer_compositor.shutdown();
    pipeline.shutdown();
    shaderlab::ReShadeAddonHost::get().shutdown();
    custom_ui.shutdown();
    std::wcout << L"[Host] Shutting down host application.\n";
    control_block->host_flags = 0;
    UnmapViewOfFile(control_block);
    CloseHandle(hMap);
    return 0;
}

int wmain(int argc, wchar_t **argv) {
    return run_app(argc, argv);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int ret = run_app(argc, argv);
    if (argv) {
        LocalFree(argv);
    }
    return ret;
}
