#pragma once
#include "types.h"

namespace gui {

void apply_photoshop_gray_theme();

inline bool is_light_theme() {
    const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    return (0.2126f * bg.x + 0.7152f * bg.y + 0.0722f * bg.z) > 0.5f;
}

inline ImVec4 theme_error_color() {
    return is_light_theme() ? ImVec4(0.76f, 0.16f, 0.16f, 1.0f) : ImVec4(0.95f, 0.42f, 0.40f, 1.0f);
}

inline ImVec4 theme_warning_color() {
    return is_light_theme() ? ImVec4(0.72f, 0.45f, 0.05f, 1.0f) : ImVec4(0.95f, 0.76f, 0.32f, 1.0f);
}

inline ImVec4 theme_success_color() {
    return is_light_theme() ? ImVec4(0.12f, 0.54f, 0.24f, 1.0f) : ImVec4(0.45f, 0.90f, 0.58f, 1.0f);
}

inline ImVec4 theme_info_color() {
    return ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
}

} // namespace gui
