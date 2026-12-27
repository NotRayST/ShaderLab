#include "status_bar.h"
#include "gui_manager.h"
#include "theme.h"

#include <cstdio>

namespace gui {

void render_bottom_status_bar(GuiManager &gui, float top_offset, float width, float height,
                              uint32_t img_w, uint32_t img_h,
                              float zoom_level, float pan_x, float pan_y,
                              float display_zoom) {
    ImGui::SetNextWindowPos(ImVec2(0.0f, top_offset));
    ImGui::SetNextWindowSize(ImVec2(width, height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 3.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.0f);

    constexpr ImGuiWindowFlags kFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse;

    if (ImGui::Begin("##BottomStatusBar", nullptr, kFlags)) {
        ImGui::AlignTextToFramePadding();

        const ImGuiStyle &style = ImGui::GetStyle();
        const float btn_gap = 4.0f * gui.get_dpi_scale();
        const float fit_w = ImGui::CalcTextSize("Fit").x + style.FramePadding.x * 2.0f;
        const float p100_w = ImGui::CalcTextSize("100%").x + style.FramePadding.x * 2.0f;
        const float p200_w = ImGui::CalcTextSize("200%").x + style.FramePadding.x * 2.0f;
        const float btn_area_w = fit_w + p100_w + p200_w + btn_gap * 2.0f + style.WindowPadding.x;
        const float win_x = ImGui::GetWindowPos().x;
        const float win_w = ImGui::GetWindowWidth();
        const float left_clip_max_x = win_x + (std::max)(10.0f, win_w - btn_area_w - 6.0f);
        ImGui::PushClipRect(ImVec2(win_x, top_offset), ImVec2(left_clip_max_x, top_offset + height), true);

        const float shown_zoom = (display_zoom > 0.0f) ? display_zoom : zoom_level;
        const auto &layer_view = gui.get_active_layer_view();
        if (img_w > 0 && img_h > 0) {
            if (layer_view.valid) {
                ImGui::Text("Canvas: %ux%u | Layer: %s (%s %d%%) | Zoom: %.0f%% | Pan: (%.0f, %.0f)",
                            img_w, img_h,
                            layer_view.layer_name.c_str(),
                            layer_view.blend_mode_name.c_str(),
                            layer_view.opacity_pct,
                            shown_zoom * 100.0f, pan_x, pan_y);
            } else {
                ImGui::Text("Canvas: %ux%u | Zoom: %.0f%% | Pan: (%.0f, %.0f)",
                            img_w, img_h, shown_zoom * 100.0f, pan_x, pan_y);
            }
        } else {
            ImGui::TextDisabled("No Image Loaded");
        }

        auto badge = [](ImVec4 color, const char *fmt, ...) {
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            va_list args;
            va_start(args, fmt);
            char buf[192] = {};
            vsnprintf(buf, sizeof(buf), fmt, args);
            va_end(args);
            ImGui::TextColored(color, "%s", buf);
        };

        if (gui.m_master_bypass) {
            badge(theme_error_color(), "BYPASS ACTIVE");
        }
        if (gui.is_depth_peek_active()) {
            badge(theme_info_color(), "3D DEPTH PEEK");
        }
        if (gui.m_before_after) {
            badge(theme_warning_color(), "SPLIT COMPARE");
        }

        switch (gui.m_active_tool) {
        case ActiveTool::Move:
            badge(theme_info_color(),
                  "MOVE (X: %.0f, Y: %.0f)",
                  layer_view.offset_x, layer_view.offset_y);
            break;
        case ActiveTool::Rotate:
            badge(theme_warning_color(),
                  "ROTATE (%.2f deg)",
                  gui.m_last_angle);
            break;
        case ActiveTool::Crop: {
            const auto rect = gui.get_crop_state().get_pixel_rect(img_w, img_h);
            badge(ImGui::GetStyleColorVec4(ImGuiCol_Text),
                  "CROP (%dx%d px)", rect.w, rect.h);
            break;
        }
        case ActiveTool::RasterErase: {
            const auto &re = gui.get_raster_eraser();
            badge(theme_warning_color(),
                  "ERASER (%.0fpx | H:%.0f%% | O:%.0f%%)",
                  re.brush_size, re.brush_hardness * 100.0f, re.brush_opacity * 100.0f);
            break;
        }
        case ActiveTool::AiInpaint:
            badge(theme_error_color(),
                  "AI OBJECT ERASE (%s, %.0fpx)",
                  gui.is_erase_subtract() ? "Sub -" : "Add +", gui.m_erase_radius);
            break;
        case ActiveTool::Text:
            badge(theme_info_color(), "TEXT TOOL");
            break;
        case ActiveTool::Upscale:
            badge(theme_success_color(), "AI UPSCALER");
            break;
        default:
            break;
        }

        if (!gui.m_status_msg.empty() && ImGui::GetTime() < gui.m_status_msg_until) {
            badge(gui.m_status_msg_error ? theme_error_color() : theme_success_color(),
                  "%s", gui.m_status_msg.c_str());
        }

        ImGui::PopClipRect();

        const float right_pos = win_w - btn_area_w;
        ImGui::SameLine(right_pos);

        if (ImGui::SmallButton("Fit")) gui.m_req_fit_view = true;
        gui.register_dom_last_item("status_btn_fit", "Fit", "button", false, true);
        ImGui::SameLine(0.0f, btn_gap);
        if (ImGui::SmallButton("100%")) gui.m_req_100_view = true;
        gui.register_dom_last_item("status_btn_100", "100%", "button", false, true);
        ImGui::SameLine(0.0f, btn_gap);
        if (ImGui::SmallButton("200%")) gui.m_req_200_view = true;
        gui.register_dom_last_item("status_btn_200", "200%", "button", false, true);
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
}

} // namespace gui
