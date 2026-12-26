#pragma once

#include <windows.h>
#include <d3d11.h>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace gui {
class GuiManager;
}

namespace shaderlab {

enum class AddonDockTarget {
    Floating = 0,
    LeftPanel,
    RightPanelTop,
    RightPanelBottom
};

struct LoadedAddonOverlay {
    std::string id;
    std::string addon_name;
    std::string title;
    void *module = nullptr;
    void *callback = nullptr; // void(*)(reshade::api::effect_runtime *)
    bool open = false;
    AddonDockTarget dock_target = AddonDockTarget::Floating;
};

struct LoadedAddonInfo {
    void *module = nullptr;
    std::filesystem::path path;
    std::string name;
    std::string description;
    bool registered = false;
};

class ReShadeAddonHost {
public:
    static ReShadeAddonHost &get();

    void initialize(
        HWND hwnd,
        ID3D11Device *device,
        ID3D11DeviceContext *context,
        gui::GuiManager *gui_mgr
    );
    void shutdown();

    // Scans exe_dir (*.addon, *.addon64) and exe_dir/addons recursively (*.addon, *.addon64, *.dll)
    void scan_and_load_addons(const std::filesystem::path &exe_dir);
    bool load_addon_from_path(const std::filesystem::path &path, std::string *out_error = nullptr);
    void unload_all_addons();

    // Runtime state updates
    void set_viewport_size(uint32_t w, uint32_t h);
    void set_reload_callback(std::function<void()> cb);
    std::vector<std::pair<std::string, std::string>> get_preprocessor_definitions() const;

    // Event dispatchers
    void dispatch_begin_effects(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv);
    void dispatch_finish_effects(ID3D11DeviceContext *ctx, ID3D11RenderTargetView *rtv);
    void dispatch_reloaded_effects();
    void dispatch_overlay_events();

    // UI rendering
    void render_floating_addon_windows();
    void render_docked_addons(AddonDockTarget target);
    bool has_docked_addons(AddonDockTarget target) const;

    const std::vector<LoadedAddonInfo> &get_loaded_addons() const { return m_addons; }
    std::vector<LoadedAddonOverlay> &get_overlays() { return m_overlays; }
    const std::vector<LoadedAddonOverlay> &get_overlays() const { return m_overlays; }

    // Internal hooks called by exported C ReShade API functions
    bool api_register_addon(void *module, uint32_t api_version);
    void api_unregister_addon(void *module);
    void api_register_event(void *module, uint32_t ev, void *callback);
    void api_unregister_event(void *module, uint32_t ev, void *callback);
    void api_register_overlay(void *module, const char *title, void *callback);
    void api_unregister_overlay(void *module, const char *title, void *callback);
    void api_log(void *module, int level, const char *message);
    void api_get_base_path(char *path, size_t *path_size);
    bool api_get_config_value(void *module, const char *section, const char *key, char *value, size_t *value_size);
    void api_set_config_value(void *module, const char *section, const char *key, const char *value);

    gui::GuiManager *get_gui_manager() const { return m_gui; }
    ID3D11Device *get_d3d_device() const { return m_device; }
    ID3D11DeviceContext *get_d3d_context() const { return m_context; }
    HWND get_hwnd() const { return m_hwnd; }
    uint32_t get_width() const { return m_width; }
    uint32_t get_height() const { return m_height; }
    void trigger_reload_effects() { if (m_reload_cb) m_reload_cb(); }

private:
    ReShadeAddonHost() = default;
    ~ReShadeAddonHost() = default;

    std::string resolve_addon_name(void *module) const;

    HWND m_hwnd = nullptr;
    ID3D11Device *m_device = nullptr;
    ID3D11DeviceContext *m_context = nullptr;
    gui::GuiManager *m_gui = nullptr;
    uint32_t m_width = 1920;
    uint32_t m_height = 1080;
    std::filesystem::path m_exe_dir;
    std::filesystem::path m_ini_path;
    std::function<void()> m_reload_cb;

    std::vector<LoadedAddonInfo> m_addons;
    std::vector<LoadedAddonOverlay> m_overlays;
};

} // namespace shaderlab
