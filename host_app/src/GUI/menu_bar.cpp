#include "menu_bar.h"
#include "gui_manager.h"
#include "theme.h"
#include "../erase_tool.h"
#include "../reshade_addon_host.h"
#include <filesystem>
#include <imgui.h>

namespace gui {

void render_menu_bar(GuiManager &gui) {
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("New Blank Image...", "Ctrl+N")) {
                gui.open_new_image_modal();
            }
            gui.register_dom_last_item("menu_file_new", "New Blank Image...", "menu_item");

            if (ImGui::MenuItem("Open Image or Project...", "Ctrl+O")) {
                std::wstring path;
                if (open_file_dialog(
                        gui.m_hwnd,
                        L"Images & Projects (*.png;*.jpg;*.jpeg;*.bmp;*.tga;*.shaderlab;*.slab)\0*.png;*.jpg;*.jpeg;*.bmp;*.tga;*.shaderlab;*.slab\0"
                        L"ShaderLab Projects (*.shaderlab;*.slab)\0*.shaderlab;*.slab\0"
                        L"Image Files (*.png;*.jpg;*.jpeg;*.bmp;*.tga)\0*.png;*.jpg;*.jpeg;*.bmp;*.tga\0"
                        L"All Files (*.*)\0*.*\0",
                        path)) {
                    gui.m_req_open_image = true;
                    gui.m_open_image_path = path;
                }
            }
            gui.register_dom_last_item("menu_file_open", "Open Image or Project...", "menu_item");

            const bool has_doc = !gui.m_tabs.empty();
            if (ImGui::MenuItem("Save", "Ctrl+S", false, has_doc)) {
                gui.m_req_save_project = true;
            }
            gui.register_dom_last_item("menu_file_save", "Save", "menu_item", false, has_doc);

            if (ImGui::MenuItem("Save As...", "Ctrl+Shift+S", false, has_doc)) {
                std::wstring path;
                if (save_file_dialog(
                        gui.m_hwnd,
                        L"ShaderLab Project (*.shaderlab;*.slab)\0*.shaderlab;*.slab\0All Files (*.*)\0*.*\0",
                        L"shaderlab",
                        path)) {
                    gui.m_save_project_path = path;
                    gui.m_req_save_project_as = true;
                }
            }
            gui.register_dom_last_item("menu_file_save_as", "Save As...", "menu_item", false, has_doc);

            ImGui::Separator();

            if (ImGui::MenuItem("Export", "Ctrl+E", false, has_doc)) {
                gui.m_req_export_image = true;
            }
            gui.register_dom_last_item("menu_file_export", "Export", "menu_item", false, has_doc);

            if (ImGui::MenuItem("Export As...", "Ctrl+Shift+E", false, has_doc)) {
                std::wstring path;
                if (save_file_dialog(
                        gui.m_hwnd,
                        L"PNG Image (*.png)\0*.png\0JPEG Image (*.jpg;*.jpeg)\0*.jpg;*.jpeg\0TGA Image (*.tga)\0*.tga\0All Files (*.*)\0*.*\0",
                        L"png",
                        path)) {
                    gui.m_export_image_path = path;
                    gui.m_req_export_image_as = true;
                }
            }
            gui.register_dom_last_item("menu_file_export_as", "Export As...", "menu_item", false, has_doc);

            ImGui::Separator();
            if (ImGui::MenuItem("Close Tab", "Ctrl+W", false, has_doc)) {
                gui.m_req_close_tab = gui.m_active_tab;
            }
            if (ImGui::MenuItem("Close All Tabs", nullptr, false, has_doc)) {
                gui.m_req_close_all_tabs = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Attach .sldepth File...")) {
                std::wstring path;
                if (open_file_dialog(gui.m_hwnd, L"Depth Sources (*.sldepth;*.png;*.jpg;*.jpeg;*.exr;*.bmp;*.tga)\0*.sldepth;*.png;*.jpg;*.jpeg;*.exr;*.bmp;*.tga\0All Files (*.*)\0*.*\0", path)) {
                    gui.m_req_attach_depth = true;
                    gui.m_attach_depth_path = path;
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Exit", "Alt+F4")) {
                PostMessageW(gui.m_hwnd, WM_CLOSE, 0, 0);
            }
            gui.register_dom_last_item("menu_file_exit", "Exit", "menu_item");
            ImGui::EndMenu();
        } else {
            const bool has_doc = !gui.m_tabs.empty();
            gui.m_dom.register_item("menu_file_open", "Open Image or Project...", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, true);
            gui.m_dom.register_item("menu_file_save", "Save", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, has_doc);
            gui.m_dom.register_item("menu_file_save_as", "Save As...", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, has_doc);
            gui.m_dom.register_item("menu_file_export", "Export", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, has_doc);
            gui.m_dom.register_item("menu_file_export_as", "Export As...", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, has_doc);
            gui.m_dom.register_item("menu_file_exit", "Exit", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, true);
        }

        if (ImGui::BeginMenu("Edit")) {
            std::string undo_text = gui.can_undo()
                ? (gui.get_undo_label().empty() ? "Undo" : ("Undo " + gui.get_undo_label()))
                : "Undo";
            if (ImGui::MenuItem(undo_text.c_str(), "Ctrl+Z", false, gui.can_undo())) {
                gui.request_undo();
            }
            gui.register_dom_last_item("menu_edit_undo", undo_text, "menu_item", false, gui.can_undo());

            std::string redo_text = gui.can_redo()
                ? (gui.get_redo_label().empty() ? "Redo" : ("Redo " + gui.get_redo_label()))
                : "Redo";
            if (ImGui::MenuItem(redo_text.c_str(), "Ctrl+Y / Ctrl+Shift+Z", false, gui.can_redo())) {
                gui.request_redo();
            }
            gui.register_dom_last_item("menu_edit_redo", redo_text, "menu_item", false, gui.can_redo());

            ImGui::Separator();
            bool has_mask = !gui.m_erase_strokes.empty() || EraseTool::get().has_mask_edits();
            if (ImGui::MenuItem("Clear Erase Mask", "Esc", false, has_mask)) {
                gui.notify_before_edit("Clear Mask");
                gui.clear_erase_strokes();
                gui.m_req_clear_mask = true;
            }
            ImGui::EndMenu();
        } else {
            gui.m_dom.register_item("menu_edit_undo", "Undo", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, gui.can_undo());
            gui.m_dom.register_item("menu_edit_redo", "Redo", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, gui.can_redo());
        }

        if (ImGui::BeginMenu("Settings")) {
            if (ImGui::MenuItem("Static Zoom (Center-anchored)", nullptr, &gui.m_static_zoom)) {}
            gui.register_dom_last_item("menu_opt_static_zoom", "Static Zoom (Center-anchored)", "menu_item", gui.m_static_zoom);
            gui.register_dom_last_item("opt_static_zoom", "Static Zoom", "menu_item", gui.m_static_zoom);

            ImGui::Separator();
            if (ImGui::MenuItem("Invert Depth Buffer", nullptr, &gui.m_depth_invert)) {}
            ImGui::Separator();
            if (ImGui::MenuItem("Preferences...", "Ctrl+,")) {
                gui.open_prefs_modal();
            }
            gui.register_dom_last_item("menu_settings_prefs", "Preferences...", "menu_item");
            ImGui::EndMenu();
        } else {
            gui.m_dom.register_item("opt_static_zoom", "Static Zoom", "setting", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), gui.m_static_zoom, true);
            gui.m_dom.register_item("menu_settings_prefs", "Preferences...", "menu_item", ImVec2(0.0f, 0.0f), ImVec2(0.0f, 0.0f), false, true);
        }

        if (ImGui::BeginMenu("Shaders")) {
            if (ImGui::MenuItem("Add ReShade Shader (.fx)...")) {
                std::wstring path;
                if (open_file_dialog(gui.m_hwnd, L"ReShade FX Files (*.fx)\0*.fx\0All Files (*.*)\0*.*\0", path)) {
                    gui.m_req_add_shader = true;
                    gui.m_add_shader_path = path;
                }
            }
            if (ImGui::MenuItem("Import Unity Shader (.shader)...")) {
                std::wstring path;
                if (open_file_dialog(gui.m_hwnd, L"Unity Shaders (*.shader)\0*.shader\0All Files (*.*)\0*.*\0", path)) {
                    gui.m_req_add_shader = true;
                    gui.m_add_shader_path = path;
                }
            }
            if (ImGui::MenuItem("Import Godot Shader (.gdshader)...")) {
                std::wstring path;
                if (open_file_dialog(gui.m_hwnd, L"Godot Shaders (*.gdshader)\0*.gdshader\0All Files (*.*)\0*.*\0", path)) {
                    gui.m_req_add_shader = true;
                    gui.m_add_shader_path = path;
                }
            }
            if (ImGui::MenuItem("Import Raw HLSL (.hlsl)...")) {
                std::wstring path;
                if (open_file_dialog(gui.m_hwnd, L"Shader Files (*.fx;*.shader;*.gdshader;*.hlsl)\0*.fx;*.shader;*.gdshader;*.hlsl\0All Files (*.*)\0*.*\0", path)) {
                    gui.m_req_add_shader = true;
                    gui.m_add_shader_path = path;
                }
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Enable All Shaders")) {
                auto &fx_list = gui.m_edit_layer_effects ? gui.m_layer_effects : gui.m_effects;
                gui.notify_before_edit("Enable All Shaders");
                for (auto &fx : fx_list) {
                    fx.enabled = true;
                }
                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                gui.mark_active_document_dirty();
            }
            if (ImGui::MenuItem("Disable All Shaders")) {
                auto &fx_list = gui.m_edit_layer_effects ? gui.m_layer_effects : gui.m_effects;
                gui.notify_before_edit("Disable All Shaders");
                for (auto &fx : fx_list) {
                    fx.enabled = false;
                }
                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                gui.mark_active_document_dirty();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Reload All Shaders", "F5")) {
                gui.m_req_reload_shaders = true;
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("View")) {
            if (ImGui::MenuItem("Zoom In", "Ctrl++ / Ctrl+=")) {
                gui.m_req_zoom_in = true;
            }
            if (ImGui::MenuItem("Zoom Out", "Ctrl+-")) {
                gui.m_req_zoom_out = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Fit Canvas to Screen", "Ctrl+0")) {
                gui.m_req_fit_view = true;
            }
            if (ImGui::MenuItem("Actual Size (100%)", "Ctrl+1")) {
                gui.m_req_100_view = true;
            }
            if (ImGui::MenuItem("Zoom 200%", "Ctrl+2")) {
                gui.m_req_200_view = true;
            }
            if (ImGui::MenuItem("Reset View", "Home")) {
                gui.m_req_reset_view = true;
            }
            ImGui::Separator();
            bool split_active = (gui.m_active_tool == ActiveTool::Split);
            if (ImGui::MenuItem("Before / After Split (B)", nullptr, &split_active)) {
                gui.set_active_tool(split_active ? ActiveTool::Split : ActiveTool::Hand);
            }
            bool depth_active = (gui.m_active_tool == ActiveTool::Depth);
            if (ImGui::MenuItem("3D Depth Calibration", "Hold D to peek", &depth_active)) {
                gui.set_active_tool(depth_active ? ActiveTool::Depth : ActiveTool::Hand);
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Toggle Side Panels", "Tab", &gui.m_hide_panels)) {}
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Extensions")) {
            auto &addon_host = shaderlab::ReShadeAddonHost::get();
            if (ImGui::MenuItem("Add Extension...")) {
                std::wstring path;
                if (open_file_dialog(
                        gui.m_hwnd,
                        L"ReShade Addons (*.addon;*.addon64;*.dll)\0*.addon;*.addon64;*.dll\0All Files (*.*)\0*.*\0",
                        path)) {
                    std::filesystem::path src_path(path);
                    std::filesystem::path load_path = src_path;
                    wchar_t exe_buf[MAX_PATH] = {};
                    if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
                        std::error_code ec;
                        const std::filesystem::path addons_dir = std::filesystem::path(exe_buf).parent_path() / "addons";
                        std::filesystem::create_directories(addons_dir, ec);
                        const std::filesystem::path dst_path = addons_dir / src_path.filename();
                        if (!std::filesystem::equivalent(src_path, dst_path, ec)) {
                            ec.clear();
                            if (std::filesystem::copy_file(src_path, dst_path,
                                    std::filesystem::copy_options::overwrite_existing, ec)) {
                                load_path = dst_path;
                            } else {
                                gui.set_status_message("Failed to copy extension to addons folder: " + ec.message(), true, 7.0f);
                                load_path.clear();
                            }
                        } else {
                            load_path = dst_path;
                        }
                    }
                    if (!load_path.empty()) {
                        size_t prev_ov_count = addon_host.get_overlays().size();
                        std::string err;
                        if (addon_host.load_addon_from_path(load_path, &err)) {
                            auto &ovs = addon_host.get_overlays();
                            for (size_t k = prev_ov_count; k < ovs.size(); ++k) {
                                ovs[k].open = true;
                            }
                            gui.set_status_message("Loaded extension: " + load_path.filename().string(), false, 4.0f);
                        } else {
                            gui.set_status_message("Add Extension failed: " + (err.empty() ? "unknown error" : err), true, 7.0f);
                        }
                    }
                }
            }
            if (ImGui::MenuItem("Rescan Addons Folder")) {
                wchar_t exe_buf[MAX_PATH] = {};
                if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
                    size_t prev_ov_count = addon_host.get_overlays().size();
                    addon_host.scan_and_load_addons(std::filesystem::path(exe_buf).parent_path());
                    auto &ovs = addon_host.get_overlays();
                    for (size_t k = prev_ov_count; k < ovs.size(); ++k) {
                        ovs[k].open = true;
                    }
                }
            }
            ImGui::Separator();

            auto &overlays = addon_host.get_overlays();
            const auto &addons = addon_host.get_loaded_addons();
            if (overlays.empty() && addons.empty()) {
                ImGui::TextDisabled("No ReShade extensions loaded");
            } else {
                for (size_t i = 0; i < overlays.size(); ++i) {
                    auto &ov = overlays[i];
                    std::string item_label = ov.title + "##ext_" + std::to_string(i);
                    if (ImGui::MenuItem(item_label.c_str(), nullptr, ov.open)) {
                        ov.open = !ov.open;
                    }
                }
                for (size_t i = 0; i < addons.size(); ++i) {
                    const auto &a = addons[i];
                    bool has_ov = false;
                    for (const auto &ov : overlays) {
                        if (ov.module == a.module) { has_ov = true; break; }
                    }
                    if (!has_ov) {
                        std::string label = (a.name.empty() ? a.path.filename().string() : a.name) +
                                            (a.registered ? " (no overlay)" : " (unregistered)");
                        ImGui::MenuItem((label + "##addon_" + std::to_string(i)).c_str(), nullptr, a.registered, false);
                    }
                }
            }
            ImGui::EndMenu();
        }

        if (ImGui::BeginMenu("Help")) {
            if (ImGui::MenuItem("Keyboard Shortcuts", "F1")) {
                gui.m_show_shortcuts_dialog = true;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("About ShaderLab")) {
                gui.m_show_about_dialog = true;
            }
            ImGui::EndMenu();
        }

        ImGui::EndMainMenuBar();
    }
}

} // namespace gui
