#include "right_panel.h"
#include "gui_manager.h"
#include "tool_requirements.h"
#include "../erase_tool.h"
#include "../depth_manager.h"
#include "../upscale_manager.h"
#include "../text_tool.h"
#include "../reshade_addon_host.h"
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace gui {
namespace {

std::string to_lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

void draw_reset_vector_icon(ImDrawList *dl, ImVec2 rmin, ImVec2 rmax, bool enabled, bool hovered) {
    const float cx = (rmin.x + rmax.x) * 0.5f;
    const float cy = (rmin.y + rmax.y) * 0.5f;
    const float r = (std::min)(rmax.x - rmin.x, rmax.y - rmin.y) * 0.30f;
    const ImU32 col = !enabled
        ? IM_COL32(90, 94, 102, 110)
        : (hovered ? IM_COL32(125, 195, 255, 255) : IM_COL32(190, 198, 210, 220));

    constexpr float kPi = 3.14159265f;
    const float a0 = -0.35f * kPi;
    const float a1 = 1.25f * kPi;
    dl->PathClear();
    dl->PathArcTo(ImVec2(cx, cy), r, a0, a1, 14);
    dl->PathStroke(col, ImDrawFlags_None, 1.5f);

    const ImVec2 tip(cx + std::cos(a0) * r, cy + std::sin(a0) * r);
    dl->AddLine(tip, ImVec2(tip.x - 3.6f, tip.y - 1.2f), col, 1.5f);
    dl->AddLine(tip, ImVec2(tip.x + 0.6f, tip.y - 3.8f), col, 1.5f);
}

bool draw_uniform_control(GuiManager &gui, const ShaderLabEffect &fx, int fx_idx, ShaderLabUniform &u, size_t u_idx) {
    const std::string ckey = "param_" + std::to_string(fx_idx) + "_" + u.name;
    const std::string action = "Adjust " + (u.label.empty() ? u.name : u.label);
    bool changed = false;

    auto commit_before_after = [&](auto apply_old, auto apply_new) {
        apply_old();
        gui.notify_before_edit(action, ckey);
        apply_new();
        changed = true;
    };

    ImGui::SetNextItemWidth(-1.0f);
    switch (u.type) {
    case ShaderLabUniform::Type::Bool: {
        bool prev = u.bool_val;
        if (ImGui::Checkbox("##v", &u.bool_val)) {
            bool nxt = u.bool_val;
            commit_before_after([&]() { u.bool_val = prev; }, [&]() { u.bool_val = nxt; });
        }
        break;
    }
    case ShaderLabUniform::Type::Enum: {
        if (u.enum_items.empty()) {
            int prev = u.enum_selected;
            if (ImGui::InputInt("##v", &u.enum_selected)) {
                int nxt = u.enum_selected;
                commit_before_after([&]() { u.enum_selected = prev; }, [&]() { u.enum_selected = nxt; });
            }
        } else if (u.ui_type == "radio" && u.enum_items.size() <= 4) {
            int prev = u.enum_selected;
            for (int e = 0; e < static_cast<int>(u.enum_items.size()); ++e) {
                if (e > 0) ImGui::SameLine(0.0f, 6.0f);
                ImGui::PushID(e);
                if (ImGui::RadioButton(u.enum_items[e].c_str(), &u.enum_selected, e)) {
                    int nxt = u.enum_selected;
                    commit_before_after([&]() { u.enum_selected = prev; }, [&]() { u.enum_selected = nxt; });
                }
                ImGui::PopID();
            }
        } else {
            int prev = u.enum_selected;
            std::vector<const char *> ptrs;
            ptrs.reserve(u.enum_items.size());
            for (const auto &it : u.enum_items) ptrs.push_back(it.c_str());
            if (ImGui::Combo("##v", &u.enum_selected, ptrs.data(), static_cast<int>(ptrs.size()))) {
                int nxt = u.enum_selected;
                commit_before_after([&]() { u.enum_selected = prev; }, [&]() { u.enum_selected = nxt; });
            }
        }
        break;
    }
    case ShaderLabUniform::Type::Int: {
        int imin = static_cast<int>(std::llround(u.min_val));
        int imax = static_cast<int>(std::llround(u.max_val));
        if (imax <= imin) { imin = -1000; imax = 1000; }
        if (u.vec_dim >= 2 && u.vec_dim <= 4) {
            int prev_v[4] = {};
            int cur_v[4] = {};
            for (int c = 0; c < u.vec_dim; ++c) {
                prev_v[c] = cur_v[c] = static_cast<int>(std::llround(u.color_val[c]));
            }
            bool ed = false;
            if (u.vec_dim == 2) ed = ImGui::DragInt2("##v", cur_v, std::max(1.0f, u.step), imin, imax);
            else if (u.vec_dim == 3) ed = ImGui::DragInt3("##v", cur_v, std::max(1.0f, u.step), imin, imax);
            else ed = ImGui::DragInt4("##v", cur_v, std::max(1.0f, u.step), imin, imax);
            if (ed) {
                commit_before_after(
                    [&]() {
                        u.int_val = prev_v[0];
                        for (int c = 0; c < u.vec_dim; ++c) u.color_val[c] = static_cast<float>(prev_v[c]);
                    },
                    [&]() {
                        u.int_val = cur_v[0];
                        for (int c = 0; c < u.vec_dim; ++c) u.color_val[c] = static_cast<float>(cur_v[c]);
                    }
                );
            }
        } else {
            int prev = u.int_val;
            bool ed = false;
            if (u.ui_type == "input") {
                ed = ImGui::InputInt("##v", &u.int_val, static_cast<int>(std::max(1.0f, u.step)));
            } else if (u.ui_type == "drag") {
                ed = ImGui::DragInt("##v", &u.int_val, std::max(1.0f, u.step), imin, imax);
            } else {
                ed = ImGui::SliderInt("##v", &u.int_val, imin, imax);
            }
            if (ed) {
                int nxt = u.int_val;
                commit_before_after([&]() { u.int_val = prev; }, [&]() { u.int_val = nxt; });
            }
        }
        break;
    }
    case ShaderLabUniform::Type::Float: {
        float prev = u.float_val;
        float lo = u.min_val;
        float hi = (u.max_val > u.min_val) ? u.max_val : (u.min_val + 1.0f);
        float spd = (u.step > 0.0001f) ? u.step : std::max(0.001f, (hi - lo) * 0.005f);
        bool ed = false;
        if (u.ui_type == "input") {
            ed = ImGui::InputFloat("##v", &u.float_val, spd, spd * 10.0f, "%.3f");
        } else if (u.ui_type == "drag") {
            ed = ImGui::DragFloat("##v", &u.float_val, spd, lo, hi, "%.3f");
        } else {
            ed = ImGui::SliderFloat("##v", &u.float_val, lo, hi, "%.3f");
        }
        if (ed) {
            float nxt = u.float_val;
            commit_before_after([&]() { u.float_val = prev; }, [&]() { u.float_val = nxt; });
        }
        break;
    }
    case ShaderLabUniform::Type::Color3:
    case ShaderLabUniform::Type::Color4: {
        int dim = (u.type == ShaderLabUniform::Type::Color4) ? 4 : std::clamp(u.vec_dim >= 2 ? u.vec_dim : 3, 2, 4);
        float prev[4] = { u.color_val[0], u.color_val[1], u.color_val[2], u.color_val[3] };
        bool is_color_ui = (u.ui_type == "color") || (u.ui_type.empty() && u.vec_dim < 2 && dim >= 3);
        float lo = u.min_val;
        float hi = (u.max_val > u.min_val) ? u.max_val : (u.min_val + 1.0f);
        float spd = (u.step > 0.0001f) ? u.step : std::max(0.001f, (hi - lo) * 0.005f);
        bool ed = false;
        if (is_color_ui && dim == 3) {
            ed = ImGui::ColorEdit3("##v", u.color_val);
        } else if (is_color_ui && dim == 4) {
            ed = ImGui::ColorEdit4("##v", u.color_val, ImGuiColorEditFlags_AlphaBar);
        } else if (u.ui_type == "slider") {
            if (dim == 2) ed = ImGui::SliderFloat2("##v", u.color_val, lo, hi, "%.2f");
            else if (dim == 3) ed = ImGui::SliderFloat3("##v", u.color_val, lo, hi, "%.2f");
            else ed = ImGui::SliderFloat4("##v", u.color_val, lo, hi, "%.2f");
        } else if (u.ui_type == "input") {
            if (dim == 2) ed = ImGui::InputFloat2("##v", u.color_val, "%.3f");
            else if (dim == 3) ed = ImGui::InputFloat3("##v", u.color_val, "%.3f");
            else ed = ImGui::InputFloat4("##v", u.color_val, "%.3f");
        } else {
            if (dim == 2) ed = ImGui::DragFloat2("##v", u.color_val, spd, lo, hi, "%.3f");
            else if (dim == 3) ed = ImGui::DragFloat3("##v", u.color_val, spd, lo, hi, "%.3f");
            else ed = ImGui::DragFloat4("##v", u.color_val, spd, lo, hi, "%.3f");
        }
        if (ed) {
            float nxt[4] = { u.color_val[0], u.color_val[1], u.color_val[2], u.color_val[3] };
            commit_before_after(
                [&]() { for (int c = 0; c < 4; ++c) u.color_val[c] = prev[c]; },
                [&]() { for (int c = 0; c < 4; ++c) u.color_val[c] = nxt[c]; }
            );
        }
        break;
    }
    }

    (void)fx;
    (void)u_idx;
    if (changed) gui.mark_active_document_dirty();
    return changed;
}

} // namespace

void render_right_panel(GuiManager &gui, float right_offset, float top_offset, float panel_width, float panel_height) {
    ImGui::SetNextWindowPos(ImVec2(right_offset, top_offset));
    ImGui::SetNextWindowSize(ImVec2(panel_width, panel_height));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
    ImGui::Begin("##RightParametersPanel", nullptr, flags);

    const float content_h = (std::max)(260.0f, ImGui::GetContentRegionAvail().y);
    const float splitter_h = 6.0f;
    const float top_h = std::clamp(
        content_h * gui.m_right_split_ratio,
        140.0f,
        (std::max)(140.0f, content_h - 140.0f - splitter_h)
    );

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyle().Colors[ImGuiCol_WindowBg]);
    ImGui::BeginChild("##TopContextSection", ImVec2(0.0f, top_h), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const bool is_hand = (gui.m_active_tool == ActiveTool::Hand);
    const bool show_shaders = gui.m_inspector_force_shaders || (is_hand && !gui.m_inspector_force_tool);
    const char *tool_tab_label = "Tool";
    switch (gui.m_active_tool) {
    case ActiveTool::Move:        tool_tab_label = "Move"; break;
    case ActiveTool::Rotate:      tool_tab_label = "Rotate"; break;
    case ActiveTool::Crop:        tool_tab_label = "Crop"; break;
    case ActiveTool::RasterErase: tool_tab_label = "Eraser"; break;
    case ActiveTool::AiInpaint:   tool_tab_label = "Inpaint"; break;
    case ActiveTool::Text:        tool_tab_label = "Text"; break;
    case ActiveTool::Upscale:     tool_tab_label = "Upscale"; break;
    case ActiveTool::Depth:       tool_tab_label = "Depth"; break;
    case ActiveTool::Split:       tool_tab_label = "Split"; break;
    default:                      tool_tab_label = "View"; break;
    }

    // Header bar with clean Shader | Tool mode tabs
    const ImGuiStyle &hdr_style = ImGui::GetStyle();
    const float insp_w = ImGui::CalcTextSize("INSPECTOR").x;
    const float shader_tab_w = (std::max)(52.0f, ImGui::CalcTextSize("Shader").x + hdr_style.FramePadding.x * 2.0f);
    const float tool_tab_w = (std::max)(52.0f, ImGui::CalcTextSize(tool_tab_label).x + hdr_style.FramePadding.x * 2.0f);
    const float tabs_total_w = shader_tab_w + tool_tab_w + hdr_style.ItemSpacing.x;
    const float hdr_avail_w = ImGui::GetContentRegionAvail().x;

    ImGui::AlignTextToFramePadding();
    ImGui::TextDisabled("INSPECTOR");

    if (hdr_avail_w >= insp_w + tabs_total_w + 8.0f) {
        const float min_tabs_x = ImGui::GetCursorPosX() + insp_w + 6.0f;
        const float right_tabs_x = ImGui::GetWindowContentRegionMax().x - tabs_total_w;
        ImGui::SameLine((std::max)(min_tabs_x, right_tabs_x));
    }

    auto draw_mode_tab = [&](const char *lbl, const char *dom_id, bool active, auto on_click) {
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Header));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Button));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_ButtonHovered));
        }
        if (ImGui::SmallButton(lbl)) {
            on_click();
        }
        ImGui::PopStyleColor(2);
        gui.register_dom_last_item(dom_id, lbl, "tab", active);
    };
    draw_mode_tab("Shader##insp_tab_shader", "tab_shaders", show_shaders, [&]() {
        gui.m_inspector_force_shaders = true;
        gui.m_inspector_force_tool = false;
    });
    ImGui::SameLine(0.0f, 4.0f);
    std::string tool_btn_id = std::string(tool_tab_label) + "##insp_tab_tool";
    draw_mode_tab(tool_btn_id.c_str(), "tab_tool", !show_shaders, [&]() {
        gui.m_inspector_force_shaders = false;
        gui.m_inspector_force_tool = true;
    });
    ImGui::Separator();

    {
        const bool has_bottom_btn = show_shaders ||
            gui.m_active_tool == ActiveTool::Depth ||
            gui.m_active_tool == ActiveTool::AiInpaint ||
            gui.m_active_tool == ActiveTool::Upscale ||
            gui.m_active_tool == ActiveTool::Text;
        float bottom_btn_h = has_bottom_btn ? 24.0f : 0.0f;
        float spacing_y = has_bottom_btn ? ImGui::GetStyle().ItemSpacing.y : 0.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 8.0f));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyle().Colors[ImGuiCol_ChildBg]);
        ImGui::BeginChild("##PropertiesScrollArea", ImVec2(0.0f, has_bottom_btn ? -(bottom_btn_h + spacing_y) : 0.0f), ImGuiChildFlags_AlwaysUseWindowPadding);

        auto &fx_list = gui.m_edit_layer_effects ? gui.m_layer_effects : gui.m_effects;
        int sel_idx = gui.m_edit_layer_effects ? gui.m_selected_layer_effect_idx : gui.m_selected_effect_idx;

        if (show_shaders) {
        // --- SHADERS PROPERTY INSPECTOR ---
        if (sel_idx >= 0 && sel_idx < static_cast<int>(fx_list.size())) {
            auto &fx = fx_list[sel_idx];

            bool prev_en = fx.enabled;
            if (ImGui::Checkbox("##insp_fx_enable", &fx.enabled)) {
                bool nxt_en = fx.enabled;
                fx.enabled = prev_en;
                gui.notify_before_edit((nxt_en ? "Enable " : "Disable ") + fx.name);
                fx.enabled = nxt_en;
                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("insp_shader_enable", fx.name + " Enable", "checkbox", fx.enabled);
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(fx.enabled ? ImGui::GetStyleColorVec4(ImGuiCol_CheckMark) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled), "%s", fx.name.c_str());

            const char *eng = fx.engine_type.empty() ? "Shader" : fx.engine_type.c_str();
            const float eng_w = ImGui::CalcTextSize(eng).x + 12.0f;
            const float badge_x = ImGui::GetWindowContentRegionMax().x - eng_w;
            if (badge_x > ImGui::GetCursorPosX() + 8.0f) {
                ImGui::SameLine(badge_x);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("[%s]", eng);
            }

            // Compile status / passes / warnings summary
            ImGui::PushTextWrapPos(0.0f);
            if (!fx.compile_error.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.42f, 0.40f, 1.0f), "Compile Error (%zu params)", fx.uniforms.size());
                ImGui::SameLine(0.0f, 6.0f);
                if (ImGui::SmallButton(gui.m_inspector_show_errors ? "Hide##err" : "Details##err")) {
                    gui.m_inspector_show_errors = !gui.m_inspector_show_errors;
                }
                if (gui.m_inspector_show_errors) {
                    ImGui::TextColored(ImVec4(0.95f, 0.62f, 0.58f, 1.0f), "%s", fx.compile_error.c_str());
                }
            } else {
                const int pcnt = fx.pass_count > 0 ? fx.pass_count : 1;
                const size_t wcnt = fx.warnings.size();
                if (wcnt > 0) {
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextDisabled("%d %s | %zu params |", pcnt, pcnt == 1 ? "pass" : "passes", fx.uniforms.size());
                    ImGui::SameLine(0.0f, 4.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.76f, 0.38f, 1.0f));
                    char warn_lbl[48];
                    std::snprintf(warn_lbl, sizeof(warn_lbl), "%zu warn%s##warn_tog", wcnt, wcnt == 1 ? "" : "s");
                    if (ImGui::SmallButton(warn_lbl)) {
                        gui.m_inspector_show_errors = !gui.m_inspector_show_errors;
                    }
                    ImGui::PopStyleColor();
                    if (gui.m_inspector_show_errors) {
                        for (const auto &w : fx.warnings) {
                            ImGui::TextColored(ImVec4(0.90f, 0.78f, 0.48f, 0.95f), "%s", w.c_str());
                        }
                    }
                } else {
                    ImGui::TextDisabled("%d %s | %zu params", pcnt, pcnt == 1 ? "pass" : "passes", fx.uniforms.size());
                }
            }
            ImGui::PopTextWrapPos();

            if (!fx.uniforms.empty()) {
                const bool has_q = (gui.m_param_search_buffer[0] != '\0');
                const float clear_w = has_q ? 22.0f : 0.0f;
                const float bar_w = has_q ? -(clear_w + 4.0f) : -1.0f;
                ImGui::SetNextItemWidth(bar_w);
                ImGui::InputTextWithHint("##ParamSearch", "Search parameters...", gui.m_param_search_buffer, sizeof(gui.m_param_search_buffer));
                gui.register_dom_last_item("filter_params", "Search parameters", "input");
                if (has_q) {
                    ImGui::SameLine(0.0f, 4.0f);
                    if (ImGui::SmallButton("X##clr_param_q")) {
                        gui.m_param_search_buffer[0] = '\0';
                    }
                }
            }
            ImGui::Separator();

            std::string q = to_lower_str(gui.m_param_search_buffer);

            struct CatGroup {
                std::string title;
                bool default_closed = false;
                std::vector<size_t> indices;
            };
            std::vector<CatGroup> groups;
            std::unordered_map<std::string, size_t> group_map;

            for (size_t u_idx = 0; u_idx < fx.uniforms.size(); ++u_idx) {
                const auto &u = fx.uniforms[u_idx];
                if (!q.empty()) {
                    if (to_lower_str(u.label).find(q) == std::string::npos &&
                        to_lower_str(u.name).find(q) == std::string::npos &&
                        to_lower_str(u.category).find(q) == std::string::npos) {
                        continue;
                    }
                }
                const std::string cat_key = u.category.empty() ? "General" : u.category;
                auto it = group_map.find(cat_key);
                if (it == group_map.end()) {
                    size_t gi = groups.size();
                    group_map[cat_key] = gi;
                    groups.push_back({ cat_key, u.category_closed, { u_idx } });
                } else {
                    groups[it->second].indices.push_back(u_idx);
                    if (!u.category_closed) groups[it->second].default_closed = false;
                }
            }

            if (groups.empty()) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled(fx.uniforms.empty() ? "No editable parameters." : "No parameters match filter.");
                ImGui::PopTextWrapPos();
            } else {
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f, 3.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(3.0f, 2.0f));

                for (size_t gi = 0; gi < groups.size(); ++gi) {
                    const auto &grp = groups[gi];
                    const bool skip_header = (groups.size() == 1 && grp.title == "General" && !grp.default_closed);
                    bool open = true;
                    if (!skip_header) {
                        if (!q.empty()) {
                            ImGui::SetNextItemOpen(true, ImGuiCond_Always);
                        } else {
                            ImGui::SetNextItemOpen(!grp.default_closed, ImGuiCond_Once);
                        }
                        std::string hdr_id = grp.title + "##cat_" + std::to_string(sel_idx) + "_" + std::to_string(gi);
                        open = ImGui::CollapsingHeader(hdr_id.c_str());
                    }
                    if (!open) continue;

                    int tbl_seq = 0;
                    bool tbl_open = false;
                    auto ensure_table = [&]() -> bool {
                        if (!tbl_open) {
                            std::string tbl_id = "##propgrid_" + std::to_string(sel_idx) + "_" + std::to_string(gi) + "_" + std::to_string(tbl_seq++);
                            tbl_open = ImGui::BeginTable(tbl_id.c_str(), 3, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX);
                            if (tbl_open) {
                                ImGui::TableSetupColumn("Param", ImGuiTableColumnFlags_WidthStretch, 0.42f);
                                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 0.58f);
                                ImGui::TableSetupColumn("Rst", ImGuiTableColumnFlags_WidthFixed, 20.0f);
                            }
                        }
                        return tbl_open;
                    };
                    auto close_table = [&]() {
                        if (tbl_open) {
                            ImGui::EndTable();
                            tbl_open = false;
                        }
                    };

                    for (size_t u_idx : grp.indices) {
                        auto &u = fx.uniforms[u_idx];

                        if (!u.ui_text.empty()) {
                            close_table();
                            ImGui::PushTextWrapPos(0.0f);
                            ImGui::TextDisabled("%s", u.ui_text.c_str());
                            ImGui::PopTextWrapPos();
                            ImGui::Spacing();
                            bool label_blank = true;
                            for (char ch : u.label) {
                                if (!std::isspace(static_cast<unsigned char>(ch))) { label_blank = false; break; }
                            }
                            if (label_blank && (u.ui_type == "text" || u.enum_items.empty())) {
                                continue;
                            }
                        }

                        const char *lbl = u.label.empty() ? u.name.c_str() : u.label.c_str();
                        if (u.type == ShaderLabUniform::Type::Bool) {
                            close_table();
                            ImGui::PushID(static_cast<int>(u_idx));
                            const float rst_w = 18.0f;
                            const float cb_max_w = (std::max)(60.0f, ImGui::GetContentRegionAvail().x - rst_w - ImGui::GetStyle().ItemSpacing.x);
                            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + cb_max_w);
                            bool prev = u.bool_val;
                            if (ImGui::Checkbox(lbl, &u.bool_val)) {
                                bool nxt = u.bool_val;
                                u.bool_val = prev;
                                gui.notify_before_edit("Adjust " + (u.label.empty() ? u.name : u.label),
                                                       "param_" + std::to_string(sel_idx) + "_" + u.name);
                                u.bool_val = nxt;
                                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                                gui.mark_active_document_dirty();
                            }
                            ImGui::PopTextWrapPos();
                            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                                if (!u.tooltip.empty()) {
                                    ImGui::SetTooltip("%s\n\n%s", lbl, u.tooltip.c_str());
                                } else {
                                    ImGui::SetTooltip("%s (%s)", lbl, u.name.c_str());
                                }
                            }
                            ImGui::SameLine((std::max)(ImGui::GetCursorPosX() + 4.0f, ImGui::GetWindowContentRegionMax().x - rst_w));
                            const bool is_def = u.is_default();
                            const float fh = ImGui::GetFrameHeight();
                            if (ImGui::InvisibleButton("##rst_param", ImVec2(rst_w, fh)) && !is_def) {
                                gui.notify_before_edit("Reset " + (u.label.empty() ? u.name : u.label));
                                u.reset_to_default();
                                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                                gui.mark_active_document_dirty();
                            }
                            bool rst_hov = ImGui::IsItemHovered();
                            draw_reset_vector_icon(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), !is_def, rst_hov);
                            if (rst_hov && !is_def) ImGui::SetTooltip("Reset to default");
                            ImGui::PopID();
                            continue;
                        }

                        if (ensure_table()) {
                            ImGui::TableNextRow();
                            ImGui::PushID(static_cast<int>(u_idx));
                            ImGui::TableSetColumnIndex(0);
                            ImGui::AlignTextToFramePadding();
                            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x);
                            ImGui::TextUnformatted(lbl);
                            ImGui::PopTextWrapPos();
                            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                                if (!u.tooltip.empty()) {
                                    ImGui::SetTooltip("%s\n\n%s", lbl, u.tooltip.c_str());
                                } else {
                                    ImGui::SetTooltip("%s (%s)", lbl, u.name.c_str());
                                }
                            }

                            ImGui::TableSetColumnIndex(1);
                            if (draw_uniform_control(gui, fx, sel_idx, u, u_idx) && gui.m_edit_layer_effects) {
                                gui.m_layer_effects_dirty = true;
                            }

                            ImGui::TableSetColumnIndex(2);
                            const bool is_def = u.is_default();
                            const float fh = ImGui::GetFrameHeight();
                            if (ImGui::InvisibleButton("##rst_param", ImVec2(18.0f, fh)) && !is_def) {
                                gui.notify_before_edit("Reset " + (u.label.empty() ? u.name : u.label));
                                u.reset_to_default();
                                if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                                gui.mark_active_document_dirty();
                            }
                            bool rst_hov = ImGui::IsItemHovered();
                            draw_reset_vector_icon(ImGui::GetWindowDrawList(), ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), !is_def, rst_hov);
                            if (rst_hov && !is_def) {
                                ImGui::SetTooltip("Reset to default");
                            }
                            ImGui::PopID();
                        }
                    }
                    close_table();
                }
                ImGui::PopStyleVar(2);
            }
        } else {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("Select an effect on the left to configure its parameters.");
            ImGui::PopTextWrapPos();
        }
        } else if (gui.m_active_tool == ActiveTool::Hand) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "VIEWPORT & NAVIGATION");
            ImGui::PopTextWrapPos();
            ImGui::Separator();

            const float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (ImGui::Button("Fit Canvas", ImVec2(half_w, 24.0f))) gui.m_req_fit_view = true;
            ImGui::SameLine();
            if (ImGui::Button("100% Zoom", ImVec2(half_w, 24.0f))) gui.m_req_100_view = true;
            if (ImGui::Button("200% Zoom", ImVec2(half_w, 24.0f))) gui.m_req_200_view = true;
            ImGui::SameLine();
            if (ImGui::Button("Reset View", ImVec2(half_w, 24.0f))) gui.m_req_reset_view = true;

            ImGui::Spacing();
            ImGui::Checkbox("Static Zoom (Center-anchored)", &gui.m_static_zoom);
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("Drag on canvas to pan, scroll wheel to zoom.");
            ImGui::PopTextWrapPos();
        } else if (gui.m_active_tool == ActiveTool::Depth) {
        // --- TAB 1: 3D DEPTH ---
        if (!gui.m_has_depth) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("No 3D depth map.");
            ImGui::PopTextWrapPos();
            ImGui::Spacing();
        }

        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "CALIBRATION & PREVIEW");
        ImGui::PopTextWrapPos();
        ImGui::Separator();

        bool depth_peek = gui.is_live_depth_peek();
        if (ImGui::Checkbox("Pin Depth Preview", &depth_peek)) {
            gui.set_depth_peek_active(depth_peek);
        }
        gui.register_dom_last_item("depth_checkbox_peek", "Pin Depth Preview", "checkbox", depth_peek);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Keep depth map visible when switching to other tabs");

        ImGui::Checkbox("Invert Depth Buffer", &gui.m_depth_invert);
        gui.register_dom_last_item("depth_checkbox_invert", "Invert Depth Buffer", "checkbox", gui.m_depth_invert);
        ImGui::Spacing();

        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Far Clipping Plane");
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::SliderFloat("##FarPlane", &gui.m_depth_far_plane, 10.0f, 5000.0f, "%.0f");
        gui.register_dom_last_item("depth_slider_far", "Far Clipping Plane", "slider");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Adjusts far depth distance calibration");
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) gui.m_depth_far_plane = 1000.0f;
        ImGui::Spacing();

        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "MACHINE LEARNING ESTIMATION");
        ImGui::PopTextWrapPos();
        ImGui::Separator();

        ImGui::SetNextItemWidth(-1.0f);
        const char *models[] = { "Large (~1.3GB ViT-L)", "Base (~390MB ViT-B)", "Small (~100MB ViT-S)" };
        static int selected_model = 0;
        if (ImGui::Combo("##AIModel", &selected_model, models, 3)) {
            if (selected_model == 0) gui.m_depth_encoder = "vitl";
            else if (selected_model == 1) gui.m_depth_encoder = "vitb";
            else gui.m_depth_encoder = "vits";
        }
        gui.register_dom_last_item("depth_combo_model", "Machine Learning Depth Estimation", "combo");
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Select Depth-Anything-V2 neural encoder checkpoint:\nViT-L: Maximum depth precision (1.3GB)\nViT-B: Balanced accuracy/speed (390MB)\nViT-S: Fastest inference (100MB)");

        ImGui::Spacing();
        const float half_dw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        if (ImGui::Button("Attach Depth...", ImVec2(half_dw, 22.0f))) {
            gui.m_req_open_attach_depth_dialog = true;
        }
        gui.register_dom_last_item("depth_btn_attach", "Attach Depth...", "button");
        ImGui::SameLine();
        ImGui::BeginDisabled(!gui.m_has_depth);
        if (ImGui::Button("Remove Depth", ImVec2(half_dw, 22.0f))) {
            gui.m_req_remove_depth = true;
        }
        ImGui::EndDisabled();
        gui.register_dom_last_item("depth_btn_remove", "Remove Depth", "button", false, gui.m_has_depth);

        if (ImGui::CollapsingHeader("Advanced Depth Options")) {
            ImGui::BeginDisabled(!gui.m_has_depth);
            if (ImGui::Button("Export 16-bit PNG", ImVec2(half_dw, 22.0f))) {
                gui.m_req_export_depth_png = true;
            }
            gui.register_dom_last_item("depth_btn_export_png", "Export 16-bit PNG", "button", false, gui.m_has_depth);
            ImGui::SameLine();
            if (ImGui::Button("Export .sldepth", ImVec2(half_dw, 22.0f))) {
                gui.m_req_export_depth_sldepth = true;
            }
            gui.register_dom_last_item("depth_btn_export_sldepth", "Export .sldepth", "button", false, gui.m_has_depth);
            ImGui::EndDisabled();
            ImGui::Spacing();

            ImGui::TextUnformatted("Inference Resolution");
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::SliderInt("##depth_input_sz", &gui.m_depth_input_size, 518, 2520, "%d px");
            ImGui::TextUnformatted("Gamma Curve");
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::SliderFloat("##depth_gamma", &gui.m_depth_gamma, 0.25f, 3.0f, "%.2f");
            ImGui::TextUnformatted("Near Clip Threshold");
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::SliderFloat("##depth_near_th", &gui.m_depth_near_thresh, 0.0f, 0.5f, "%.3f");
            ImGui::TextUnformatted("Sky Threshold");
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::SliderFloat("##depth_sky_th", &gui.m_depth_sky_thresh, 0.0f, 1.0f, "%.3f");
            ImGui::Checkbox("Edge Refinement", &gui.m_depth_edge_refine);
            ImGui::Checkbox("Smooth Normals (Guided Filter)", &gui.m_depth_smooth_normals);
            if (gui.m_depth_smooth_normals) {
                ImGui::TextUnformatted("Smooth Radius");
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::SliderInt("##depth_smooth_r", &gui.m_depth_smooth_radius, 1, 32);
                ImGui::TextUnformatted("Smooth Epsilon");
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::SliderFloat("##depth_smooth_eps", &gui.m_depth_smooth_eps, 0.0001f, 0.05f, "%.4f");
            }
        }

        auto &req = ToolRequirements::get();
        auto &dmgr = DepthManager::get();
        if (dmgr.is_downloading()) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%s", dmgr.get_download_status_text().c_str());
            ImGui::PopTextWrapPos();
        } else if (!dmgr.get_download_error().empty()) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(0.95f, 0.40f, 0.35f, 1.0f), "%s", dmgr.get_download_error().c_str());
            ImGui::PopTextWrapPos();
        } else if (req.is_depth_downloading()) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "%s", req.get_depth_download_status().c_str());
            ImGui::PopTextWrapPos();
        } else if (!gui.m_depth_status_text.empty() && !gui.m_depth_is_busy) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.40f, 1.0f), "%s", gui.m_depth_status_text.c_str());
            ImGui::PopTextWrapPos();
        }
        } else if (gui.m_active_tool == ActiveTool::AiInpaint) {
        // --- TAB 2: AI INPAINT ---
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "AI INPAINT TOOL (LAMA)");
        ImGui::PopTextWrapPos();
        ImGui::Separator();

        bool erase_active = (gui.m_active_tool == ActiveTool::AiInpaint && gui.m_erase_active);
        if (ImGui::Checkbox("Activate AI Inpaint Brush (J)", &erase_active)) {
            gui.set_active_tool(erase_active ? ActiveTool::AiInpaint : ActiveTool::Hand);
        }
        gui.register_dom_last_item("erase_checkbox_activate", "Activate AI Inpaint Brush", "checkbox", erase_active);
        ImGui::Spacing();

        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Brush Radius ( [ / ] )");
        ImGui::PopTextWrapPos();
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderFloat("##Radius", &gui.m_erase_radius, 4.0f, 128.0f, "%.0f px")) {
            EraseTool::get().brush_radius = gui.m_erase_radius;
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(0)) {
            gui.m_erase_radius = 24.0f;
            EraseTool::get().brush_radius = 24.0f;
        }
        gui.register_dom_last_item("erase_slider_radius", "Brush Radius", "slider");

        ImGui::Checkbox("Subtract Mask Mode (Alt)", &gui.m_erase_subtract);
        gui.register_dom_last_item("erase_checkbox_subtract", "Subtract Mask Mode", "checkbox", gui.m_erase_subtract);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Erase/subtract from current painted mask.\nHold Alt while painting to invert brush temporarily.");

        auto &erase_tool = EraseTool::get();
        ImGui::Checkbox("Auto-apply on stroke release", &erase_tool.auto_apply);
        gui.register_dom_last_item("erase_checkbox_auto_apply", "Auto-apply on stroke release", "checkbox", erase_tool.auto_apply);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Automatically run LaMa inpainting right after releasing a mask stroke.\nTurn off to paint multiple strokes or press Enter / Inpaint manually.");
        ImGui::Spacing();

        bool is_erasing_busy = gui.m_inpaint_is_busy || erase_tool.is_processing();
        float half_btn = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        bool can_undo = erase_tool.can_undo_stroke() && !is_erasing_busy;
        if (!can_undo) ImGui::BeginDisabled();
        if (ImGui::Button("Undo Stroke (Ctrl+Z)", ImVec2(half_btn, 24.0f))) {
            gui.undo_erase_stroke();
        }
        gui.register_dom_last_item("erase_btn_undo", "Undo Stroke", "button", false, can_undo);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Undo last painted mask stroke (Ctrl+Z)");
        if (!can_undo) ImGui::EndDisabled();
        ImGui::SameLine();
        bool has_mask_edits = erase_tool.has_mask_edits() && !is_erasing_busy;
        if (!has_mask_edits) ImGui::BeginDisabled();
        if (ImGui::Button("Clear Mask (Esc)", ImVec2(half_btn, 24.0f))) {
            gui.notify_before_edit("Clear Mask");
            gui.clear_erase_strokes();
            gui.m_req_clear_mask = true;
        }
        gui.register_dom_last_item("erase_btn_clear", "Clear Mask", "button", false, has_mask_edits);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Clear the entire painted mask (Esc)");
        if (!has_mask_edits) ImGui::EndDisabled();
        ImGui::Spacing();

        auto &req = ToolRequirements::get();
        if (erase_tool.is_processing()) {
            float p = erase_tool.get_progress();
            std::string st = erase_tool.get_status();
            ImGui::ProgressBar(p >= 0.0f ? p : -1.0f, ImVec2(-1.0f, 20.0f), st.empty() ? "Inpainting..." : st.c_str());
            ImGui::Spacing();
        } else if (erase_tool.is_downloading() || req.is_lama_downloading()) {
            float dp = erase_tool.is_downloading() ? erase_tool.get_download_progress() : req.get_lama_download_progress();
            std::string dl_st = erase_tool.is_downloading() ? erase_tool.get_download_status() : req.get_lama_download_status();
            ImGui::ProgressBar(dp > 0.0f ? dp : -1.0f, ImVec2(-1.0f, 20.0f), dl_st.empty() ? "Downloading LaMa Big HD..." : dl_st.c_str());
            ImGui::Spacing();
        } else {
            std::string last_err = erase_tool.get_last_error();
            if (!last_err.empty()) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Error: %s", last_err.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
            } else if (!gui.m_inpaint_status_text.empty() && !gui.m_inpaint_is_busy) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", gui.m_inpaint_status_text.c_str());
                ImGui::PopTextWrapPos();
                ImGui::Spacing();
            }
        }
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "ERASE HISTORY");
        ImGui::PopTextWrapPos();
        ImGui::Separator();

        size_t cur_step = erase_tool.get_current_erase_step();
        size_t total_steps = erase_tool.get_total_erase_steps();
        ImGui::PushTextWrapPos(0.0f);
        if (total_steps > 0) {
            ImGui::Text("Stage %u of %u", static_cast<unsigned>(cur_step), static_cast<unsigned>(total_steps));
        } else {
            ImGui::TextDisabled("No erase edits yet.");
        }
        ImGui::PopTextWrapPos();

        bool can_undo_erase = erase_tool.can_undo_erase() && !is_erasing_busy;
        if (!can_undo_erase) ImGui::BeginDisabled();
        if (ImGui::Button("Undo Erase", ImVec2(half_btn, 24.0f))) {
            erase_tool.undo_erase();
        }
        gui.register_dom_last_item("erase_btn_undo_erase", "Undo Erase", "button", false, can_undo_erase);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Step backward to previous image stage");
        if (!can_undo_erase) ImGui::EndDisabled();
        ImGui::SameLine();

        bool can_redo_erase = erase_tool.can_redo_erase() && !is_erasing_busy;
        if (!can_redo_erase) ImGui::BeginDisabled();
        if (ImGui::Button("Redo Erase", ImVec2(half_btn, 24.0f))) {
            erase_tool.redo_erase();
        }
        gui.register_dom_last_item("erase_btn_redo_erase", "Redo Erase", "button", false, can_redo_erase);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Step forward to next image stage");
        if (!can_redo_erase) ImGui::EndDisabled();

        if (gui.m_has_depth) {
            ImGui::Spacing();
            ImGui::Separator();
            bool depth_busy = gui.m_depth_is_busy || DepthManager::get().is_processing();
            if (depth_busy) ImGui::BeginDisabled();
            if (ImGui::Button("Re-generate Depth Buffer", ImVec2(-1.0f, 24.0f))) {
                gui.m_req_generate_depth = true;
                gui.m_depth_status_text = "Running Depth-Anything-V2 (" + gui.m_depth_encoder + ")...";
                gui.m_depth_is_busy = true;
            }
            gui.register_dom_last_item("erase_btn_regen_depth", "Re-generate Depth Buffer", "button", false, !depth_busy);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) ImGui::SetTooltip("Update 3D depth map after erasing objects");
            if (depth_busy) ImGui::EndDisabled();
        }
        } else if (gui.m_active_tool == ActiveTool::Upscale) {
            if (gui.render_upscale_tab_fn) {
                gui.render_upscale_tab_fn();
            } else {
                UpscaleManager::get().render_upscale_tab(
                    gui, gui.has_loaded_image(), gui.m_last_img_w, gui.m_last_img_h, gui.m_has_depth, false);
            }
        } else if (gui.m_active_tool == ActiveTool::Text) {
            if (gui.render_text_tab_fn) {
                gui.render_text_tab_fn();
            } else {
                shaderlab::TextToolEngine::get().render_text_tab(
                    gui, gui.has_loaded_image(), gui.get_text_caret_preview().active, false);
            }
        } else if (gui.m_active_tool == ActiveTool::Move) {
            float ox = gui.m_active_layer_view.offset_x;
            float oy = gui.m_active_layer_view.offset_y;
            float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            ImGui::BeginDisabled(gui.m_active_layer_view.lock_position);
            ImGui::TextDisabled("Position");
            ImGui::SetNextItemWidth(half_w);
            if (ImGui::DragFloat("##move_x", &ox, 1.0f, -8192.0f, 8192.0f, "X: %.1f px")) {
                gui.notify_before_edit("Move Layer", "move_drag_x_panel");
                gui.m_active_layer_view.offset_x = ox;
                gui.m_has_pending_abs_offset = true;
                gui.m_pending_abs_offset_x = ox;
                gui.m_pending_abs_offset_y = oy;
                if (gui.on_set_layer_offset) gui.on_set_layer_offset(ox, oy);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_input_x", "X Offset", "slider", false, !gui.m_active_layer_view.lock_position);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(half_w);
            if (ImGui::DragFloat("##move_y", &oy, 1.0f, -8192.0f, 8192.0f, "Y: %.1f px")) {
                gui.notify_before_edit("Move Layer", "move_drag_y_panel");
                gui.m_active_layer_view.offset_y = oy;
                gui.m_has_pending_abs_offset = true;
                gui.m_pending_abs_offset_x = ox;
                gui.m_pending_abs_offset_y = oy;
                if (gui.on_set_layer_offset) gui.on_set_layer_offset(ox, oy);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_input_y", "Y Offset", "slider", false, !gui.m_active_layer_view.lock_position);

            if (ImGui::Button("Center Layer", ImVec2(-1.0f, 24.0f))) {
                gui.notify_before_edit("Center Layer");
                gui.m_active_layer_view.offset_x = 0.0f;
                gui.m_active_layer_view.offset_y = 0.0f;
                gui.m_req_center_layer = true;
                if (gui.on_center_layer) gui.on_center_layer();
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_btn_center", "Center Layer", "button", false, !gui.m_active_layer_view.lock_position);

            float sx_pct = gui.m_active_layer_view.scale_x * 100.0f;
            float sy_pct = gui.m_active_layer_view.scale_y * 100.0f;
            ImGui::TextDisabled("Scale");
            ImGui::SetNextItemWidth(half_w);
            if (ImGui::DragFloat("##scale_x", &sx_pct, 0.5f, 5.0f, 3200.0f, "W: %.1f%%")) {
                gui.notify_before_edit("Scale Layer", "move_scale_x_panel");
                gui.m_active_layer_view.scale_x = sx_pct * 0.01f;
                gui.m_has_pending_layer_scale = true;
                gui.m_pending_scale_x = gui.m_active_layer_view.scale_x;
                gui.m_pending_scale_y = gui.m_active_layer_view.scale_y;
                if (gui.on_set_layer_scale) gui.on_set_layer_scale(gui.m_pending_scale_x, gui.m_pending_scale_y);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_input_scale_x", "Scale X", "slider", false, !gui.m_active_layer_view.lock_position);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(half_w);
            if (ImGui::DragFloat("##scale_y", &sy_pct, 0.5f, 5.0f, 3200.0f, "H: %.1f%%")) {
                gui.notify_before_edit("Scale Layer", "move_scale_y_panel");
                gui.m_active_layer_view.scale_y = sy_pct * 0.01f;
                gui.m_has_pending_layer_scale = true;
                gui.m_pending_scale_x = gui.m_active_layer_view.scale_x;
                gui.m_pending_scale_y = gui.m_active_layer_view.scale_y;
                if (gui.on_set_layer_scale) gui.on_set_layer_scale(gui.m_pending_scale_x, gui.m_pending_scale_y);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_input_scale_y", "Scale Y", "slider", false, !gui.m_active_layer_view.lock_position);
            if (ImGui::Button("Reset Scale (100%)", ImVec2(-1.0f, 24.0f))) {
                gui.notify_before_edit("Reset Scale");
                gui.m_active_layer_view.scale_x = 1.0f;
                gui.m_active_layer_view.scale_y = 1.0f;
                gui.m_has_pending_layer_scale = true;
                gui.m_pending_scale_x = 1.0f;
                gui.m_pending_scale_y = 1.0f;
                if (gui.on_set_layer_scale) gui.on_set_layer_scale(1.0f, 1.0f);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("move_btn_reset_scale", "Reset Scale", "button", false, !gui.m_active_layer_view.lock_position);
            ImGui::EndDisabled();

            ImGui::Checkbox("Show Layer Bounds", &gui.m_show_layer_bounds);
            gui.register_dom_last_item("move_chk_bounds", "Show Layer Bounds", "checkbox", gui.m_show_layer_bounds, true);
            if (gui.m_active_layer_view.lock_position) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.55f, 0.35f, 1.0f), "Layer position is locked.");
                ImGui::PopTextWrapPos();
            } else {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("Shift: constrain axis | Arrows: nudge");
                ImGui::PopTextWrapPos();
            }
        } else if (gui.m_active_tool == ActiveTool::Rotate) {
            static float s_drag_base_quad = 0.0f;
            if (!gui.m_is_dragging_angle_slider) {
                s_drag_base_quad = std::round(HorizonAlignState::normalize_angle_signed180(gui.m_last_angle) / 90.0f) * 90.0f;
            }
            float fine_angle = HorizonAlignState::normalize_angle_signed180(gui.m_last_angle - s_drag_base_quad);
            ImGui::TextUnformatted("Fine Angle");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderFloat("##rot_angle", &fine_angle, -45.0f, 45.0f, "%.2f deg")) {
                gui.apply_rotation_delta(s_drag_base_quad + fine_angle, "Rotate", "rot_slider_right");
            }
            gui.m_is_dragging_angle_slider = ImGui::IsItemActive();
            gui.register_dom_last_item("rot_slider_angle", "Angle", "slider", gui.m_is_dragging_angle_slider, true);

            ImGui::Spacing();
            float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (ImGui::Button("90 CCW", ImVec2(half_w, 24.0f))) gui.apply_rotation_delta(gui.m_last_angle - 90.0f, "Rotate 90 CCW");
            gui.register_dom_last_item("rot_btn_ccw90", "90 CCW", "button", false, true);
            ImGui::SameLine();
            if (ImGui::Button("90 CW", ImVec2(half_w, 24.0f))) gui.apply_rotation_delta(gui.m_last_angle + 90.0f, "Rotate 90 CW");
            gui.register_dom_last_item("rot_btn_cw90", "90 CW", "button", false, true);

            if (ImGui::Button("Flip H", ImVec2(half_w, 24.0f))) {
                gui.notify_before_edit("Flip Horizontal");
                gui.m_horizon_state.flip_horizontal = !gui.m_horizon_state.flip_horizontal;
                gui.m_req_flip_horizontal = true;
                if (gui.on_flip_layer) gui.on_flip_layer(true, false);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("rot_btn_flip_h", "Flip H", "button", gui.m_horizon_state.flip_horizontal, true);
            ImGui::SameLine();
            if (ImGui::Button("Flip V", ImVec2(half_w, 24.0f))) {
                gui.notify_before_edit("Flip Vertical");
                gui.m_horizon_state.flip_vertical = !gui.m_horizon_state.flip_vertical;
                gui.m_req_flip_vertical = true;
                if (gui.on_flip_layer) gui.on_flip_layer(false, true);
                gui.mark_active_document_dirty();
            }
            gui.register_dom_last_item("rot_btn_flip_v", "Flip V", "button", gui.m_horizon_state.flip_vertical, true);

            ImGui::Spacing();
            if (ImGui::Button("Reset Rotation", ImVec2(-1.0f, 24.0f))) {
                gui.apply_rotation_delta(0.0f, "Reset Rotation");
                if (gui.m_horizon_state.flip_horizontal) {
                    gui.m_horizon_state.flip_horizontal = false;
                    gui.m_req_flip_horizontal = true;
                    if (gui.on_flip_layer) gui.on_flip_layer(true, false);
                }
                if (gui.m_horizon_state.flip_vertical) {
                    gui.m_horizon_state.flip_vertical = false;
                    gui.m_req_flip_vertical = true;
                    if (gui.on_flip_layer) gui.on_flip_layer(false, true);
                }
            }
            gui.register_dom_last_item("rot_btn_reset", "Reset", "button", false, true);

            ImGui::Spacing();
            if (ImGui::Checkbox("Constrain to Image", &gui.m_horizon_state.auto_scale_to_fit)) {
                gui.m_req_set_viewport_angle = true;
                gui.m_target_viewport_angle = gui.m_last_angle;
                if (gui.on_rotate_apply) gui.on_rotate_apply(gui.m_last_angle, gui.m_horizon_state.auto_scale_to_fit);
            }
            gui.register_dom_last_item("rot_chk_constrain", "Constrain to Image", "checkbox", gui.m_horizon_state.auto_scale_to_fit, true);
        } else if (gui.m_active_tool == ActiveTool::Crop) {
            const char *preset_names[CropToolState::kPresetCount] = {
                "Freeform (Unconstrained)", "Original Ratio", "1:1 (Square)",
                "16:9 (Widescreen)", "9:16 (Vertical / Reel)", "4:3 (Standard Photo)",
                "3:2 (35mm DSLR)", "4:5 (Portrait Social)", "21:9 (Ultrawide Cinema)"
            };
            int preset_idx = static_cast<int>(gui.m_crop_state.preset);
            ImGui::TextUnformatted("Aspect Ratio");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::Combo("##crop_preset", &preset_idx, preset_names, CropToolState::kPresetCount)) {
                gui.m_crop_state.preset = static_cast<CropToolState::Preset>(preset_idx);
                gui.m_crop_state.aspect_swapped = false;
                gui.m_crop_state.apply_preset_ratio(gui.m_last_img_w, gui.m_last_img_h);
            }
            gui.register_dom_last_item("crop_combo_preset", CropToolState::get_preset_name(gui.m_crop_state.preset), "combo", false, true);

            const auto prect = gui.m_crop_state.get_pixel_rect(gui.m_last_img_w, gui.m_last_img_h);
            ImGui::TextWrapped("Size: %d x %d px", prect.w, prect.h);
            ImGui::Spacing();

            float half_w = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (ImGui::Button("Swap W/H", ImVec2(half_w, 24.0f))) gui.m_crop_state.swap_orientation(gui.m_last_img_w, gui.m_last_img_h);
            gui.register_dom_last_item("crop_btn_swap", "Swap W/H", "button", gui.m_crop_state.aspect_swapped, true);
            ImGui::SameLine();
            if (ImGui::Button("Reset", ImVec2(half_w, 24.0f))) gui.m_crop_state.reset(gui.m_last_img_w, gui.m_last_img_h);
            gui.register_dom_last_item("crop_btn_reset", "Reset", "button", false, true);

            if (ImGui::Button("Cancel (Esc)", ImVec2(half_w, 24.0f))) gui.cancel_crop_tool();
            gui.register_dom_last_item("crop_btn_cancel", "Cancel (Esc)", "button", false, true);
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.22f, 0.50f, 0.30f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.62f, 0.38f, 1.00f));
            if (ImGui::Button("Apply (Enter)", ImVec2(half_w, 24.0f))) gui.trigger_apply_crop();
            ImGui::PopStyleColor(2);
            gui.register_dom_last_item("crop_btn_apply", "Apply Crop (Enter)", "button", false, gui.m_last_img_w > 0 && gui.m_last_img_h > 0);
        } else if (gui.m_active_tool == ActiveTool::RasterErase) {
            ImGui::TextUnformatted("Brush Size");
            ImGui::SetNextItemWidth(-1.0f);
            ImGui::SliderFloat("##eraser_size", &gui.m_raster_eraser.brush_size, 1.0f, 500.0f, "%.0f px");
            gui.register_dom_last_item("eraser_slider_size", "Brush Size", "slider", ImGui::IsItemActive(), true);

            ImGui::TextUnformatted("Hardness");
            float hard_pct = gui.m_raster_eraser.brush_hardness * 100.0f;
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderFloat("##eraser_hard", &hard_pct, 0.0f, 100.0f, "%.0f%%")) {
                gui.m_raster_eraser.brush_hardness = std::clamp(hard_pct * 0.01f, 0.0f, 1.0f);
            }
            gui.register_dom_last_item("eraser_slider_hardness", "Hardness", "slider", ImGui::IsItemActive(), true);

            ImGui::TextUnformatted("Opacity");
            float opac_pct = gui.m_raster_eraser.brush_opacity * 100.0f;
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderFloat("##eraser_opac", &opac_pct, 1.0f, 100.0f, "%.0f%%")) {
                gui.m_raster_eraser.brush_opacity = std::clamp(opac_pct * 0.01f, 0.01f, 1.0f);
            }
            gui.register_dom_last_item("eraser_slider_opacity", "Opacity", "slider", ImGui::IsItemActive(), true);

            if (gui.m_active_layer_view.lock_pixels || gui.m_active_layer_view.lock_alpha) {
                ImGui::Spacing();
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.45f, 1.0f), "Layer Alpha/Pixels Locked");
                ImGui::PopTextWrapPos();
            }
        } else if (gui.m_active_tool == ActiveTool::Split) {
            ImGui::TextUnformatted("Divider Position");
            ImGui::SetNextItemWidth(-1.0f);
            float split_pct = (0.5f + gui.m_before_after_split) * 100.0f;
            if (ImGui::SliderFloat("##split_pos", &split_pct, 5.0f, 95.0f, "%.0f%%")) {
                gui.m_before_after_split = std::clamp(split_pct / 100.0f - 0.5f, -0.45f, 0.45f);
            }
            if (ImGui::Button("Center Divider", ImVec2(-1.0f, 24.0f))) {
                gui.m_before_after_split = 0.0f;
            }
            gui.register_dom_last_item("split_btn_center", "Center Divider", "button", false, true);
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextDisabled("Drag the vertical amber bar on the canvas.");
            ImGui::PopTextWrapPos();
        }

        if (shaderlab::ReShadeAddonHost::get().has_docked_addons(shaderlab::AddonDockTarget::RightPanelTop)) {
            ImGui::Spacing();
            ImGui::Separator();
            shaderlab::ReShadeAddonHost::get().render_docked_addons(shaderlab::AddonDockTarget::RightPanelTop);
        }

        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();

        // Pinned Bottom Action Button (24px height, matches left panel buttons)
        if (show_shaders) {
            bool has_effect = (sel_idx >= 0 && sel_idx < static_cast<int>(fx_list.size()));
            if (!has_effect) ImGui::BeginDisabled();
            if (ImGui::Button("Reset Parameters to Default", ImVec2(-1.0f, bottom_btn_h))) {
                if (has_effect) {
                    gui.notify_before_edit("Reset " + fx_list[sel_idx].name + " Parameters");
                    fx_list[sel_idx].reset_uniforms();
                    if (gui.m_edit_layer_effects) gui.m_layer_effects_dirty = true;
                    gui.mark_active_document_dirty();
                }
            }
            gui.register_dom_last_item("btn_reset_defaults", "Reset Parameters to Default", "button", false, has_effect);
            if (!has_effect) ImGui::EndDisabled();
        } else if (gui.m_active_tool == ActiveTool::Depth) {
            auto &depth_mgr = DepthManager::get();
            auto &req = ToolRequirements::get();
            bool is_downloading = depth_mgr.is_downloading() || req.is_depth_downloading();
            bool model_present = depth_mgr.is_model_present(gui.m_depth_encoder) || req.is_depth_model_present(gui.m_depth_encoder);
            bool is_busy = gui.m_depth_is_busy || depth_mgr.is_processing();

            if (is_busy) {
                ImGui::BeginDisabled();
                std::string status = !depth_mgr.get_status().empty() ? depth_mgr.get_status() : gui.m_depth_status_text;
                if (status.empty()) status = "Generating Depth...";
                ImGui::Button(status.c_str(), ImVec2(-1.0f, bottom_btn_h));
                ImGui::EndDisabled();
                gui.register_dom_last_item("depth_btn_generate", "Generating Depth...", "button", false, false);
            } else if (is_downloading) {
                float p = depth_mgr.is_downloading() ? depth_mgr.get_download_progress() : req.get_depth_download_progress();
                char dl_buf[128];
                if (p > 0.0f) snprintf(dl_buf, sizeof(dl_buf), "Downloading: %.0f%%", p * 100.0f);
                else snprintf(dl_buf, sizeof(dl_buf), "Downloading Depth Model...");
                ImGui::BeginDisabled();
                ImGui::Button(dl_buf, ImVec2(-1.0f, bottom_btn_h));
                ImGui::EndDisabled();
                gui.register_dom_last_item("depth_btn_generate", dl_buf, "button", false, false);
            } else if (!model_present) {
                const char *dl_label = "Download Depth (1.3GB)";
                if (gui.m_depth_encoder == "vitb") dl_label = "Download Depth (390MB)";
                else if (gui.m_depth_encoder == "vits") dl_label = "Download Depth (100MB)";

                if (ImGui::Button(dl_label, ImVec2(-1.0f, bottom_btn_h))) {
                    depth_mgr.trigger_model_download(gui.m_depth_encoder);
                }
                gui.register_dom_last_item("depth_btn_generate", dl_label, "button");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Download Depth Anything V2 (%s) model checkpoint", gui.m_depth_encoder.c_str());
            } else {
                if (ImGui::Button("Generate 3D Depth Map", ImVec2(-1.0f, bottom_btn_h))) {
                    gui.m_req_generate_depth = true;
                    gui.m_depth_status_text = "Running Depth-Anything-V2 (" + gui.m_depth_encoder + ")...";
                    gui.m_depth_is_busy = true;
                }
                gui.register_dom_last_item("depth_btn_generate", "Generate 3D Depth Map", "button");
            }
        } else if (gui.m_active_tool == ActiveTool::AiInpaint) {
            auto &erase_tool = EraseTool::get();
            auto &req = ToolRequirements::get();
            bool is_downloading = erase_tool.is_downloading() || req.is_lama_downloading();
            bool model_present = erase_tool.is_model_present() || req.is_lama_model_present();
            bool is_busy = gui.m_inpaint_is_busy || erase_tool.is_processing();

            if (is_busy) {
                ImGui::BeginDisabled();
                std::string status = !erase_tool.get_status().empty() ? erase_tool.get_status() : gui.m_inpaint_status_text;
                if (status.empty()) status = "Inpainting...";
                ImGui::Button(status.c_str(), ImVec2(-1.0f, bottom_btn_h));
                ImGui::EndDisabled();
                gui.register_dom_last_item("erase_btn_inpaint", "Inpainting...", "button", false, false);
            } else if (is_downloading) {
                float p = erase_tool.is_downloading() ? erase_tool.get_download_progress() : req.get_lama_download_progress();
                char dl_buf[128];
                if (p > 0.0f) snprintf(dl_buf, sizeof(dl_buf), "Downloading: %.0f%%", p * 100.0f);
                else snprintf(dl_buf, sizeof(dl_buf), "Downloading LaMa Big HD (~196MB)...");
                ImGui::BeginDisabled();
                ImGui::Button(dl_buf, ImVec2(-1.0f, bottom_btn_h));
                ImGui::EndDisabled();
                gui.register_dom_last_item("erase_btn_inpaint", dl_buf, "button", false, false);
            } else if (!model_present) {
                if (ImGui::Button("Download LaMa Big HD (196MB)", ImVec2(-1.0f, bottom_btn_h))) {
                    erase_tool.trigger_model_download();
                }
                gui.register_dom_last_item("erase_btn_inpaint", "Download LaMa Big HD (196MB)", "button");
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("Download neural inpainting model (common/big-lama.pt) required for object erasing");
            } else {
                bool has_mask = erase_tool.has_mask_edits();
                if (!has_mask) ImGui::BeginDisabled();
                if (ImGui::Button("Inpaint Selection (LaMa)", ImVec2(-1.0f, bottom_btn_h))) {
                    gui.request_inpaint();
                }
                gui.register_dom_last_item("erase_btn_inpaint", "Inpaint Selection", "button", false, has_mask);
                if (!has_mask) ImGui::EndDisabled();
            }
        } else if (gui.m_active_tool == ActiveTool::Upscale) {
            UpscaleManager::get().render_upscale_bottom_button(gui, gui.has_loaded_image());
        } else if (gui.m_active_tool == ActiveTool::Text) {
            shaderlab::TextToolEngine::get().render_text_bottom_button(
                gui, gui.has_loaded_image(), gui.get_text_caret_preview().active);
        }
    }

    ImGui::EndChild(); // ##TopContextSection
    ImGui::PopStyleColor();

    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_Separator));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::GetStyleColorVec4(ImGuiCol_HeaderHovered));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::GetStyleColorVec4(ImGuiCol_HeaderActive));
    ImGui::Button("##right_panel_splitter", ImVec2(-1.0f, splitter_h));
    if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
    }
    if (ImGui::IsItemActive()) {
        float dy = ImGui::GetIO().MouseDelta.y;
        if (std::abs(dy) > 0.0f && content_h > 1.0f) {
            gui.set_right_split_ratio(gui.get_right_split_ratio() + dy / content_h);
        }
    }
    ImGui::PopStyleColor(3);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyle().Colors[ImGuiCol_WindowBg]);
    ImGui::BeginChild("##BottomLayersSection", ImVec2(0.0f, 0.0f), false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (gui.render_layers_panel_fn) {
        gui.render_layers_panel_fn();
    } else {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("Layers panel unavailable.");
        ImGui::PopTextWrapPos();
    }
    if (shaderlab::ReShadeAddonHost::get().has_docked_addons(shaderlab::AddonDockTarget::RightPanelBottom)) {
        ImGui::Separator();
        shaderlab::ReShadeAddonHost::get().render_docked_addons(shaderlab::AddonDockTarget::RightPanelBottom);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    // Left border drawn in panel window draw list
    ImDrawList *draw = ImGui::GetWindowDrawList();
    draw->AddLine(ImVec2(right_offset + 0.5f, top_offset),
                  ImVec2(right_offset + 0.5f, top_offset + panel_height),
                  gui.m_resizing_right ? IM_COL32(75, 140, 220, 240) : IM_COL32(36, 36, 40, 220), gui.m_resizing_right ? 2.0f : 1.0f);

    ImGui::End();
    ImGui::PopStyleVar();
}

} // namespace gui
