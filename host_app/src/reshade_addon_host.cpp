#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#define ImTextureID ImU64
#include <imgui.h>
#include <imgui_internal.h>

#define RESHADE_API_LIBRARY_EXPORT 1
#include <reshade.hpp>

#include "reshade_addon_host.h"
#include "host_log.h"
#include "GUI/gui_manager.h"
#include "str_utils.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>

namespace {

HMODULE safe_load_library_seh(const wchar_t *path, DWORD *out_exc) {
    __try {
        return LoadLibraryW(path);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (out_exc) *out_exc = GetExceptionCode();
        return nullptr;
    }
}

void safe_call_effects_cb_seh(
    void (*fn)(reshade::api::effect_runtime *, reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view),
    reshade::api::effect_runtime *rt,
    DWORD *out_exc)
{
    __try {
        fn(rt, nullptr, { 0 }, { 0 });
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (out_exc) *out_exc = GetExceptionCode();
    }
}

void safe_call_runtime_cb_seh(
    void (*fn)(reshade::api::effect_runtime *),
    reshade::api::effect_runtime *rt,
    DWORD *out_exc)
{
    __try {
        fn(rt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (out_exc) *out_exc = GetExceptionCode();
    }
}

} // namespace

namespace fs = std::filesystem;

namespace {

#include "imgui_table_19250_impl.inl"

std::string to_lower_str(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

void write_cstr_buf(const std::string &src, char *dst, size_t *dst_size) {
    if (!dst_size) return;
    const size_t needed = src.size() + 1;
    if (!dst || *dst_size == 0) {
        *dst_size = needed;
        return;
    }
    const size_t copy_len = (std::min)(src.size(), *dst_size - 1);
    if (copy_len > 0) {
        std::memcpy(dst, src.data(), copy_len);
    }
    dst[copy_len] = '\0';
    *dst_size = copy_len + 1;
}

uint64_t encode_uniform_handle(size_t fx_idx, size_t u_idx) {
    return (static_cast<uint64_t>(fx_idx + 1) << 32) | static_cast<uint64_t>(u_idx + 1);
}

bool decode_uniform_handle(uint64_t handle, size_t &fx_idx, size_t &u_idx) {
    if (handle == 0) return false;
    uint32_t hi = static_cast<uint32_t>(handle >> 32);
    uint32_t lo = static_cast<uint32_t>(handle & 0xFFFFFFFFu);
    if (hi == 0 || lo == 0) return false;
    fx_idx = static_cast<size_t>(hi - 1);
    u_idx = static_cast<size_t>(lo - 1);
    return true;
}

std::string effect_filename_only(const gui::ShaderLabEffect &fx) {
    if (!fx.file_path.empty()) {
        return fs::path(fx.file_path).filename().string();
    }
    return fx.name;
}

bool match_effect_name(const gui::ShaderLabEffect &fx, const char *effect_name) {
    if (!effect_name || !*effect_name) return true;
    const std::string q = to_lower_str(effect_name);
    if (to_lower_str(fx.name) == q) return true;
    if (to_lower_str(effect_filename_only(fx)) == q) return true;
    if (to_lower_str(fx.file_path) == q) return true;
    return false;
}

class ShaderLabEffectRuntime final : public reshade::api::effect_runtime {
public:
    uint64_t get_native() const override {
        return reinterpret_cast<uint64_t>(shaderlab::ReShadeAddonHost::get().get_hwnd());
    }

    void get_private_data(const uint8_t guid[16], uint64_t *data) const override {
        if (!data) return;
        std::string k(reinterpret_cast<const char *>(guid), 16);
        auto it = m_private_data.find(k);
        *data = (it != m_private_data.end()) ? it->second : 0;
    }

    void set_private_data(const uint8_t guid[16], const uint64_t data) override {
        std::string k(reinterpret_cast<const char *>(guid), 16);
        if (data == 0) m_private_data.erase(k);
        else m_private_data[k] = data;
    }

    reshade::api::device *get_device() override { return nullptr; }
    void *get_hwnd() const override { return shaderlab::ReShadeAddonHost::get().get_hwnd(); }
    reshade::api::resource get_back_buffer(uint32_t) override { return { 0 }; }
    uint32_t get_back_buffer_count() const override { return 1; }
    uint32_t get_current_back_buffer_index() const override { return 0; }
    reshade::api::command_queue *get_command_queue() override { return nullptr; }
    void render_effects(reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view) override {}
    bool capture_screenshot(void *) override { return false; }

    void get_screenshot_width_and_height(uint32_t *out_width, uint32_t *out_height) const override {
        if (out_width) *out_width = shaderlab::ReShadeAddonHost::get().get_width();
        if (out_height) *out_height = shaderlab::ReShadeAddonHost::get().get_height();
    }

    bool is_key_down(uint32_t keycode) const override {
        return (GetAsyncKeyState(static_cast<int>(keycode)) & 0x8000) != 0;
    }
    bool is_key_pressed(uint32_t) const override { return false; }
    bool is_key_released(uint32_t) const override { return false; }
    bool is_mouse_button_down(uint32_t button) const override {
        int vk = (button == 0) ? VK_LBUTTON : (button == 1 ? VK_MBUTTON : VK_RBUTTON);
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }
    bool is_mouse_button_pressed(uint32_t) const override { return false; }
    bool is_mouse_button_released(uint32_t) const override { return false; }

    void get_mouse_cursor_position(uint32_t *out_x, uint32_t *out_y, int16_t *out_wheel_delta) const override {
        POINT pt{};
        GetCursorPos(&pt);
        HWND hwnd = shaderlab::ReShadeAddonHost::get().get_hwnd();
        if (hwnd) ScreenToClient(hwnd, &pt);
        if (out_x) *out_x = static_cast<uint32_t>((std::max)(0L, pt.x));
        if (out_y) *out_y = static_cast<uint32_t>((std::max)(0L, pt.y));
        if (out_wheel_delta) *out_wheel_delta = 0;
    }

    void enumerate_uniform_variables(const char *effect_name,
        void(*callback)(effect_runtime *, reshade::api::effect_uniform_variable, void *),
        void *user_data) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || !callback) return;
        for (size_t i = 0; i < gui->get_effects_mut().size(); ++i) {
            const auto &fx = gui->get_effects_mut()[i];
            if (!match_effect_name(fx, effect_name)) continue;
            for (size_t j = 0; j < fx.uniforms.size(); ++j) {
                callback(this, { encode_uniform_handle(i, j) }, user_data);
            }
        }
    }

    reshade::api::effect_uniform_variable find_uniform_variable(const char *effect_name, const char *variable_name) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || !variable_name) return { 0 };
        for (size_t i = 0; i < gui->get_effects_mut().size(); ++i) {
            const auto &fx = gui->get_effects_mut()[i];
            if (!match_effect_name(fx, effect_name)) continue;
            for (size_t j = 0; j < fx.uniforms.size(); ++j) {
                if (fx.uniforms[j].name == variable_name) {
                    return { encode_uniform_handle(i, j) };
                }
            }
        }
        return { 0 };
    }

    void get_uniform_variable_type(reshade::api::effect_uniform_variable variable,
        reshade::api::format *out_base_type, uint32_t *out_rows, uint32_t *out_columns, uint32_t *out_array_length) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) {
            if (out_base_type) *out_base_type = reshade::api::format::unknown;
            if (out_rows) *out_rows = 0;
            if (out_columns) *out_columns = 0;
            if (out_array_length) *out_array_length = 0;
            return;
        }
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        reshade::api::format fmt = reshade::api::format::r32_float;
        uint32_t rows = 1;
        switch (u.type) {
        case gui::ShaderLabUniform::Type::Bool:   fmt = reshade::api::format::r32_uint; rows = 1; break;
        case gui::ShaderLabUniform::Type::Int:
        case gui::ShaderLabUniform::Type::Enum:   fmt = reshade::api::format::r32_sint; rows = 1; break;
        case gui::ShaderLabUniform::Type::Color3: fmt = reshade::api::format::r32_float; rows = 3; break;
        case gui::ShaderLabUniform::Type::Color4: fmt = reshade::api::format::r32_float; rows = 4; break;
        default:                                  fmt = reshade::api::format::r32_float; rows = 1; break;
        }
        if (out_base_type) *out_base_type = fmt;
        if (out_rows) *out_rows = rows;
        if (out_columns) *out_columns = 1;
        if (out_array_length) *out_array_length = 0;
    }

    void get_uniform_variable_name(reshade::api::effect_uniform_variable variable, char *name, size_t *name_size) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) {
            write_cstr_buf("", name, name_size);
            return;
        }
        write_cstr_buf(gui->get_effects_mut()[fi].uniforms[ui].name, name, name_size);
    }

    bool get_annotation_bool_from_uniform_variable(reshade::api::effect_uniform_variable, const char *, bool *, size_t, size_t) const override { return false; }
    bool get_annotation_float_from_uniform_variable(reshade::api::effect_uniform_variable variable, const char *name, float *values, size_t count, size_t) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !name || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return false;
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        if (std::strcmp(name, "ui_min") == 0) { values[0] = u.min_val; return true; }
        if (std::strcmp(name, "ui_max") == 0) { values[0] = u.max_val; return true; }
        if (std::strcmp(name, "ui_step") == 0) { values[0] = u.step; return true; }
        return false;
    }
    bool get_annotation_int_from_uniform_variable(reshade::api::effect_uniform_variable, const char *, int32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_uint_from_uniform_variable(reshade::api::effect_uniform_variable, const char *, uint32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_string_from_uniform_variable(reshade::api::effect_uniform_variable variable, const char *name, char *value, size_t *value_size) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !name || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return false;
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        if (std::strcmp(name, "ui_label") == 0) { write_cstr_buf(u.label, value, value_size); return true; }
        if (std::strcmp(name, "ui_tooltip") == 0) { write_cstr_buf(u.tooltip, value, value_size); return true; }
        if (std::strcmp(name, "ui_category") == 0) { write_cstr_buf(u.category, value, value_size); return true; }
        return false;
    }

    void get_uniform_value_bool(reshade::api::effect_uniform_variable variable, bool *values, size_t count, size_t) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        values[0] = (u.type == gui::ShaderLabUniform::Type::Bool) ? u.bool_val : (u.float_val > 0.5f);
    }
    void get_uniform_value_float(reshade::api::effect_uniform_variable variable, float *values, size_t count, size_t) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        if (u.type == gui::ShaderLabUniform::Type::Color3 || u.type == gui::ShaderLabUniform::Type::Color4) {
            size_t n = (std::min)(count, size_t(4));
            for (size_t k = 0; k < n; ++k) values[k] = u.color_val[k];
        } else if (u.type == gui::ShaderLabUniform::Type::Int) {
            if (u.vec_dim > 1) {
                size_t n = (std::min)(count, static_cast<size_t>(u.vec_dim));
                for (size_t k = 0; k < n; ++k) values[k] = u.color_val[k];
            } else {
                values[0] = static_cast<float>(u.int_val);
            }
        } else if (u.type == gui::ShaderLabUniform::Type::Enum) {
            values[0] = static_cast<float>(u.enum_selected);
        } else if (u.type == gui::ShaderLabUniform::Type::Bool) {
            values[0] = u.bool_val ? 1.0f : 0.0f;
        } else {
            values[0] = u.float_val;
        }
    }
    void get_uniform_value_int(reshade::api::effect_uniform_variable variable, int32_t *values, size_t count, size_t) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        const auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        if (u.type == gui::ShaderLabUniform::Type::Enum) values[0] = u.enum_selected;
        else if (u.type == gui::ShaderLabUniform::Type::Bool) values[0] = u.bool_val ? 1 : 0;
        else if (u.type == gui::ShaderLabUniform::Type::Int) {
            if (u.vec_dim > 1) {
                size_t n = (std::min)(count, static_cast<size_t>(u.vec_dim));
                for (size_t k = 0; k < n; ++k) values[k] = static_cast<int32_t>(std::llround(u.color_val[k]));
            } else {
                values[0] = u.int_val;
            }
        }
        else values[0] = static_cast<int32_t>(u.float_val);
    }
    void get_uniform_value_uint(reshade::api::effect_uniform_variable variable, uint32_t *values, size_t count, size_t) const override {
        int32_t v = 0;
        get_uniform_value_int(variable, &v, 1, 0);
        if (values && count > 0) values[0] = static_cast<uint32_t>((std::max)(0, v));
    }

    void set_uniform_value_bool(reshade::api::effect_uniform_variable variable, const bool *values, size_t count, size_t) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        u.bool_val = values[0];
        u.float_val = values[0] ? 1.0f : 0.0f;
        gui->mark_active_document_dirty();
    }
    void set_uniform_value_float(reshade::api::effect_uniform_variable variable, const float *values, size_t count, size_t) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        if (u.type == gui::ShaderLabUniform::Type::Color3 || u.type == gui::ShaderLabUniform::Type::Color4) {
            size_t n = (std::min)(count, size_t(4));
            for (size_t k = 0; k < n; ++k) u.color_val[k] = values[k];
        } else {
            u.float_val = values[0];
            u.int_val = static_cast<int>(values[0]);
        }
        gui->mark_active_document_dirty();
    }
    void set_uniform_value_int(reshade::api::effect_uniform_variable variable, const int32_t *values, size_t count, size_t) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !values || count == 0 || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        u.int_val = values[0];
        u.enum_selected = values[0];
        u.float_val = static_cast<float>(values[0]);
        u.bool_val = (values[0] != 0);
        if (u.type == gui::ShaderLabUniform::Type::Int && u.vec_dim > 1) {
            size_t n = (std::min)(count, static_cast<size_t>(u.vec_dim));
            for (size_t k = 0; k < n; ++k) u.color_val[k] = static_cast<float>(values[k]);
        }
        gui->mark_active_document_dirty();
    }
    void set_uniform_value_uint(reshade::api::effect_uniform_variable variable, const uint32_t *values, size_t count, size_t) override {
        if (!values || count == 0) return;
        int32_t v = static_cast<int32_t>(values[0]);
        set_uniform_value_int(variable, &v, 1, 0);
    }

    void enumerate_texture_variables(const char *, void(*)(effect_runtime *, reshade::api::effect_texture_variable, void *), void *) override {}
    reshade::api::effect_texture_variable find_texture_variable(const char *, const char *) const override { return { 0 }; }
    void get_texture_variable_name(reshade::api::effect_texture_variable, char *name, size_t *name_size) const override { write_cstr_buf("", name, name_size); }
    bool get_annotation_bool_from_texture_variable(reshade::api::effect_texture_variable, const char *, bool *, size_t, size_t) const override { return false; }
    bool get_annotation_float_from_texture_variable(reshade::api::effect_texture_variable, const char *, float *, size_t, size_t) const override { return false; }
    bool get_annotation_int_from_texture_variable(reshade::api::effect_texture_variable, const char *, int32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_uint_from_texture_variable(reshade::api::effect_texture_variable, const char *, uint32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_string_from_texture_variable(reshade::api::effect_texture_variable, const char *, char *, size_t *) const override { return false; }
    void update_texture(reshade::api::effect_texture_variable, const uint32_t, const uint32_t, const void *) override {}
    void get_texture_binding(reshade::api::effect_texture_variable, reshade::api::resource_view *out_srv, reshade::api::resource_view *out_srv_srgb) const override {
        if (out_srv) *out_srv = { 0 };
        if (out_srv_srgb) *out_srv_srgb = { 0 };
    }
    void update_texture_bindings(const char *, reshade::api::resource_view, reshade::api::resource_view) override {}

    void enumerate_techniques(const char *effect_name,
        void(*callback)(effect_runtime *, reshade::api::effect_technique, void *), void *user_data) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || !callback) return;
        for (size_t i = 0; i < gui->get_effects_mut().size(); ++i) {
            if (!match_effect_name(gui->get_effects_mut()[i], effect_name)) continue;
            callback(this, { static_cast<uint64_t>(i + 1) }, user_data);
        }
    }

    reshade::api::effect_technique find_technique(const char *effect_name, const char *technique_name) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui) return { 0 };
        for (size_t i = 0; i < gui->get_effects_mut().size(); ++i) {
            const auto &fx = gui->get_effects_mut()[i];
            if (!match_effect_name(fx, effect_name)) continue;
            if (!technique_name || to_lower_str(fx.name) == to_lower_str(technique_name)) {
                return { static_cast<uint64_t>(i + 1) };
            }
        }
        return { 0 };
    }

    void get_technique_name(reshade::api::effect_technique technique, char *name, size_t *name_size) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || technique.handle == 0 || technique.handle > gui->get_effects_mut().size()) {
            write_cstr_buf("", name, name_size);
            return;
        }
        write_cstr_buf(gui->get_effects_mut()[technique.handle - 1].name, name, name_size);
    }

    bool get_annotation_bool_from_technique(reshade::api::effect_technique, const char *, bool *, size_t, size_t) const override { return false; }
    bool get_annotation_float_from_technique(reshade::api::effect_technique, const char *, float *, size_t, size_t) const override { return false; }
    bool get_annotation_int_from_technique(reshade::api::effect_technique, const char *, int32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_uint_from_technique(reshade::api::effect_technique, const char *, uint32_t *, size_t, size_t) const override { return false; }
    bool get_annotation_string_from_technique(reshade::api::effect_technique, const char *, char *, size_t *) const override { return false; }

    bool get_technique_state(reshade::api::effect_technique technique) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || technique.handle == 0 || technique.handle > gui->get_effects_mut().size()) return false;
        return gui->get_effects_mut()[technique.handle - 1].enabled;
    }

    void set_technique_state(reshade::api::effect_technique technique, bool enabled) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || technique.handle == 0 || technique.handle > gui->get_effects_mut().size()) return;
        gui->get_effects_mut()[technique.handle - 1].enabled = enabled;
        gui->mark_active_document_dirty();
    }

    bool get_preprocessor_definition(const char *name, char *value, size_t *value_size) const override {
        if (!name) return false;
        auto it = m_preproc.find(name);
        if (it == m_preproc.end()) return false;
        write_cstr_buf(it->second, value, value_size);
        return true;
    }

    void set_preprocessor_definition(const char *name, const char *value) override {
        if (!name) return;
        if (!value || !*value) m_preproc.erase(name);
        else m_preproc[name] = value;
    }

    void render_technique(reshade::api::effect_technique, reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view) override {}

    bool get_effects_state() const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        return gui ? !gui->is_master_bypass_active() : true;
    }

    void set_effects_state(bool enabled) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (gui) gui->set_master_bypass(!enabled);
    }

    void get_current_preset_path(char *path, size_t *path_size) const override { write_cstr_buf(m_preset_path, path, path_size); }
    void set_current_preset_path(const char *path) override { m_preset_path = path ? path : ""; }
    void reorder_techniques(size_t, const reshade::api::effect_technique *) override {}
    void block_input_next_frame() override {}
    uint32_t last_key_pressed() const override { return 0; }
    uint32_t last_key_released() const override { return 0; }

    void get_uniform_variable_effect_name(reshade::api::effect_uniform_variable variable, char *effect_name, size_t *effect_name_size) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !decode_uniform_handle(variable.handle, fi, ui) || fi >= gui->get_effects_mut().size()) {
            write_cstr_buf("", effect_name, effect_name_size);
            return;
        }
        write_cstr_buf(effect_filename_only(gui->get_effects_mut()[fi]), effect_name, effect_name_size);
    }

    void get_texture_variable_effect_name(reshade::api::effect_texture_variable, char *effect_name, size_t *effect_name_size) const override {
        write_cstr_buf("", effect_name, effect_name_size);
    }

    void get_technique_effect_name(reshade::api::effect_technique technique, char *effect_name, size_t *effect_name_size) const override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        if (!gui || technique.handle == 0 || technique.handle > gui->get_effects_mut().size()) {
            write_cstr_buf("", effect_name, effect_name_size);
            return;
        }
        write_cstr_buf(effect_filename_only(gui->get_effects_mut()[technique.handle - 1]), effect_name, effect_name_size);
    }

    void save_current_preset() const override {}
    bool get_preprocessor_definition_for_effect(const char *, const char *name, char *value, size_t *value_size) const override {
        return get_preprocessor_definition(name, value, value_size);
    }
    void set_preprocessor_definition_for_effect(const char *, const char *name, const char *value) override {
        set_preprocessor_definition(name, value);
    }
    bool open_overlay(bool, reshade::api::input_source) override { return false; }
    void set_color_space(reshade::api::color_space) override {}
    void reset_uniform_value(reshade::api::effect_uniform_variable variable) override {
        auto *gui = shaderlab::ReShadeAddonHost::get().get_gui_manager();
        size_t fi = 0, ui = 0;
        if (!gui || !decode_uniform_handle(variable.handle, fi, ui) ||
            fi >= gui->get_effects_mut().size() || ui >= gui->get_effects_mut()[fi].uniforms.size()) return;
        auto &u = gui->get_effects_mut()[fi].uniforms[ui];
        u.float_val = u.default_float;
        u.int_val = u.default_int;
        u.bool_val = u.default_bool;
        u.enum_selected = u.default_enum;
        for (int c = 0; c < 4; ++c) u.color_val[c] = u.default_color[c];
        gui->mark_active_document_dirty();
    }
    void reload_effect_next_frame(const char *) override {
        shaderlab::ReShadeAddonHost::get().trigger_reload_effects();
    }
    void export_current_preset(const char *) const override {}
    void save_screenshot(const char *) override {}

    const std::unordered_map<std::string, std::string> &get_preproc_map() const { return m_preproc; }

private:
    std::unordered_map<std::string, uint64_t> m_private_data;
    std::unordered_map<std::string, std::string> m_preproc;
    std::string m_preset_path;
};

ShaderLabEffectRuntime g_runtime;

struct EventSlot {
    void *module = nullptr;
    void *callback = nullptr;
};

std::mutex g_addon_mutex;
std::unordered_map<uint32_t, std::vector<EventSlot>> g_event_callbacks;

void render_dock_context_menu(shaderlab::LoadedAddonOverlay &ov) {
    if (ImGui::BeginPopupContextItem(("##addon_dock_ctx_" + ov.id).c_str())) {
        ImGui::TextDisabled("Dock Location");
        ImGui::Separator();
        if (ImGui::MenuItem("Floating Window", nullptr, ov.dock_target == shaderlab::AddonDockTarget::Floating)) {
            ov.dock_target = shaderlab::AddonDockTarget::Floating;
        }
        if (ImGui::MenuItem("Left Panel (Shaders & Effects)", nullptr, ov.dock_target == shaderlab::AddonDockTarget::LeftPanel)) {
            ov.dock_target = shaderlab::AddonDockTarget::LeftPanel;
        }
        if (ImGui::MenuItem("Right Panel (Inspector)", nullptr, ov.dock_target == shaderlab::AddonDockTarget::RightPanelTop)) {
            ov.dock_target = shaderlab::AddonDockTarget::RightPanelTop;
        }
        if (ImGui::MenuItem("Right Panel (Bottom / Layers)", nullptr, ov.dock_target == shaderlab::AddonDockTarget::RightPanelBottom)) {
            ov.dock_target = shaderlab::AddonDockTarget::RightPanelBottom;
        }
        ImGui::Separator();
        if (ImGui::MenuItem("Close")) {
            ov.open = false;
        }
        ImGui::EndPopup();
    }
}

} // namespace

// Exported ReShade C API functions for loaded C++ addons
extern "C" {

__declspec(dllexport) void ReShadeLogMessage(void *module, int level, const char *message) {
    shaderlab::ReShadeAddonHost::get().api_log(module, level, message);
}

__declspec(dllexport) void ReShadeGetBasePath(char *path, size_t *path_size) {
    shaderlab::ReShadeAddonHost::get().api_get_base_path(path, path_size);
}

__declspec(dllexport) bool ReShadeGetConfigValue(void *module, reshade::api::effect_runtime *, const char *section, const char *key, char *value, size_t *value_size) {
    return shaderlab::ReShadeAddonHost::get().api_get_config_value(module, section, key, value, value_size);
}

__declspec(dllexport) void ReShadeSetConfigValue(void *module, reshade::api::effect_runtime *, const char *section, const char *key, const char *value) {
    shaderlab::ReShadeAddonHost::get().api_set_config_value(module, section, key, value);
}

__declspec(dllexport) void ReShadeSetConfigArray(void *module, reshade::api::effect_runtime *, const char *section, const char *key, const char *value, size_t value_size) {
    if (!value || value_size == 0) return;
    std::string s(value, value_size);
    shaderlab::ReShadeAddonHost::get().api_set_config_value(module, section, key, s.c_str());
}

__declspec(dllexport) bool ReShadeRegisterAddon(void *module, uint32_t api_version) {
    return shaderlab::ReShadeAddonHost::get().api_register_addon(module, api_version);
}

__declspec(dllexport) void ReShadeUnregisterAddon(void *module) {
    shaderlab::ReShadeAddonHost::get().api_unregister_addon(module);
}

__declspec(dllexport) void ReShadeRegisterEvent(reshade::addon_event ev, void *callback) {
    shaderlab::ReShadeAddonHost::get().api_register_event(nullptr, static_cast<uint32_t>(ev), callback);
}

__declspec(dllexport) void ReShadeRegisterEventForAddon(void *module, reshade::addon_event ev, void *callback) {
    shaderlab::ReShadeAddonHost::get().api_register_event(module, static_cast<uint32_t>(ev), callback);
}

__declspec(dllexport) void ReShadeUnregisterEvent(reshade::addon_event ev, void *callback) {
    shaderlab::ReShadeAddonHost::get().api_unregister_event(nullptr, static_cast<uint32_t>(ev), callback);
}

__declspec(dllexport) void ReShadeUnregisterEventForAddon(void *module, reshade::addon_event ev, void *callback) {
    shaderlab::ReShadeAddonHost::get().api_unregister_event(module, static_cast<uint32_t>(ev), callback);
}

__declspec(dllexport) void ReShadeRegisterOverlay(const char *title, void(*callback)(reshade::api::effect_runtime *)) {
    shaderlab::ReShadeAddonHost::get().api_register_overlay(nullptr, title, reinterpret_cast<void *>(callback));
}

__declspec(dllexport) void ReShadeRegisterOverlayForAddon(void *module, const char *title, void(*callback)(reshade::api::effect_runtime *)) {
    shaderlab::ReShadeAddonHost::get().api_register_overlay(module, title, reinterpret_cast<void *>(callback));
}

__declspec(dllexport) void ReShadeUnregisterOverlay(const char *title, void(*callback)(reshade::api::effect_runtime *)) {
    shaderlab::ReShadeAddonHost::get().api_unregister_overlay(nullptr, title, reinterpret_cast<void *>(callback));
}

__declspec(dllexport) void ReShadeUnregisterOverlayForAddon(void *module, const char *title, void(*callback)(reshade::api::effect_runtime *)) {
    shaderlab::ReShadeAddonHost::get().api_unregister_overlay(module, title, reinterpret_cast<void *>(callback));
}

__declspec(dllexport) const imgui_function_table_19250 *ReShadeGetImGuiFunctionTable(uint32_t imgui_version) {
    if (imgui_version != IMGUI_VERSION_NUM) {
        return nullptr;
    }
    return &get_shaderlab_imgui_function_table();
}

__declspec(dllexport) bool ReShadeCreateEffectRuntime(reshade::api::device_api, void *, void *, void *, const char *, reshade::api::effect_runtime **out_runtime) {
    if (out_runtime) *out_runtime = &g_runtime;
    return true;
}

__declspec(dllexport) void ReShadeDestroyEffectRuntime(reshade::api::effect_runtime *) {}
__declspec(dllexport) void ReShadeUpdateAndPresentEffectRuntime(reshade::api::effect_runtime *) {}

} // extern "C"

namespace shaderlab {

ReShadeAddonHost &ReShadeAddonHost::get() {
    static ReShadeAddonHost instance;
    return instance;
}

void ReShadeAddonHost::initialize(HWND hwnd, ID3D11Device *device, ID3D11DeviceContext *context, gui::GuiManager *gui_mgr) {
    m_hwnd = hwnd;
    m_device = device;
    m_context = context;
    m_gui = gui_mgr;

    wchar_t exe_buf[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) > 0) {
        m_exe_dir = fs::path(exe_buf).parent_path();
        m_ini_path = m_exe_dir / "ShaderLab_addons.ini";
    }
}

void ReShadeAddonHost::shutdown() {
    unload_all_addons();
    m_hwnd = nullptr;
    m_device = nullptr;
    m_context = nullptr;
    m_gui = nullptr;
}

void ReShadeAddonHost::set_viewport_size(uint32_t w, uint32_t h) {
    if (w > 0) m_width = w;
    if (h > 0) m_height = h;
}

void ReShadeAddonHost::set_reload_callback(std::function<void()> cb) {
    m_reload_cb = std::move(cb);
}

std::vector<std::pair<std::string, std::string>> ReShadeAddonHost::get_preprocessor_definitions() const {
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    std::vector<std::pair<std::string, std::string>> out;
    const auto &m = g_runtime.get_preproc_map();
    out.reserve(m.size());
    for (const auto &kv : m) {
        out.emplace_back(kv.first, kv.second);
    }
    return out;
}

std::string ReShadeAddonHost::resolve_addon_name(void *module) const {
    if (module) {
        HMODULE hm = static_cast<HMODULE>(module);
        auto *name_ptr = reinterpret_cast<const char *const *>(GetProcAddress(hm, "NAME"));
        if (name_ptr && *name_ptr && **name_ptr) {
            return *name_ptr;
        }
        wchar_t mod_path[MAX_PATH] = {};
        if (GetModuleFileNameW(hm, mod_path, MAX_PATH) > 0) {
            return str_utils::wide_to_utf8(fs::path(mod_path).stem().wstring());
        }
    }
    return "ReShade Addon";
}

bool ReShadeAddonHost::load_addon_from_path(const fs::path &path, std::string *out_error) {
    std::error_code ec;
    fs::path canon = fs::weakly_canonical(path, ec);
    const fs::path &use_path = ec ? path : canon;

    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        for (const auto &existing : m_addons) {
            if (existing.path == use_path) {
                return true;
            }
        }
    }

    // Avoid loading ShaderLab's own internal IPC addons automatically if they expect a game process
    const std::string fname_low = to_lower_str(use_path.filename().u8string().empty() ? use_path.filename().string() : std::string(reinterpret_cast<const char *>(use_path.filename().u8string().data()), use_path.filename().u8string().size()));
    if (fname_low == "dxcompiler.dll" || fname_low == "dxil.dll" || fname_low == "onnxruntime.dll") {
        if (out_error) *out_error = "Skipped runtime dependency DLL";
        return false;
    }

    DWORD load_exc = 0;
    HMODULE mod = safe_load_library_seh(use_path.c_str(), &load_exc);
    if (load_exc != 0) {
        std::string err = "Addon crashed during LoadLibraryW (exception 0x" + std::to_string(load_exc) + ")";
        host_log::error("AddonHost", err + ": " + str_utils::wide_to_utf8(use_path.wstring()));
        if (out_error) *out_error = err;
        return false;
    }
    if (!mod) {
        if (out_error) {
            const DWORD gle = GetLastError();
            char msg_buf[256] = {};
            FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                           nullptr, gle, 0, msg_buf, sizeof(msg_buf), nullptr);
            *out_error = "LoadLibraryW failed (" + std::to_string(gle) + "): " + msg_buf;
            host_log::error("AddonHost", *out_error);
        }
        return false;
    }

    bool registered = false;
    std::string addon_name = str_utils::wide_to_utf8(use_path.stem().wstring());
    std::string addon_desc;

    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        for (auto &a : m_addons) {
            if (a.module == mod) {
                a.path = use_path;
                registered = a.registered;
                break;
            }
        }
    }

    auto *name_ptr = reinterpret_cast<const char *const *>(GetProcAddress(mod, "NAME"));
    if (name_ptr && *name_ptr && **name_ptr) addon_name = *name_ptr;
    auto *desc_ptr = reinterpret_cast<const char *const *>(GetProcAddress(mod, "DESCRIPTION"));
    if (desc_ptr && *desc_ptr) addon_desc = *desc_ptr;

    if (!registered) {
        // Purge any callbacks, overlays, or addon entries registered before returning false to prevent UAF after FreeLibrary
        api_unregister_addon(mod);
        FreeLibrary(mod);
        if (out_error) *out_error = "Module did not register as a ReShade addon (or unsupported API version < 10)";
        host_log::warn("AddonHost", "Rejected addon: " + str_utils::wide_to_utf8(use_path.wstring()));
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        for (auto &a : m_addons) {
            if (a.module == mod) {
                a.name = addon_name;
                a.description = addon_desc;
            }
        }
        for (auto &ov : m_overlays) {
            if (ov.module == mod && ov.addon_name.empty()) {
                ov.addon_name = addon_name;
                if (ov.title.empty()) ov.title = addon_name;
            }
        }
    }
    return true;
}

void ReShadeAddonHost::scan_and_load_addons(const fs::path &exe_dir) {
    if (exe_dir.empty()) return;
    std::error_code ec;

    auto is_addon_ext = [](const fs::path &p) {
        std::string ext = to_lower_str(str_utils::wide_to_utf8(p.extension().wstring()));
        return ext == ".addon" || ext == ".addon64";
    };

    if (fs::exists(exe_dir, ec) && fs::is_directory(exe_dir, ec)) {
        for (const auto &entry : fs::directory_iterator(exe_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (entry.is_regular_file(ec) && is_addon_ext(entry.path())) {
                load_addon_from_path(entry.path());
            }
        }
    }

    const fs::path addons_dir = exe_dir / "addons";
    if (fs::exists(addons_dir, ec) && fs::is_directory(addons_dir, ec)) {
        for (const auto &entry : fs::directory_iterator(addons_dir, fs::directory_options::skip_permission_denied, ec)) {
            if (entry.is_regular_file(ec) && is_addon_ext(entry.path())) {
                load_addon_from_path(entry.path());
            }
        }
    }
}

void ReShadeAddonHost::unload_all_addons() {
    std::vector<void *> modules;
    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        for (const auto &a : m_addons) {
            if (a.module) modules.push_back(a.module);
        }
        m_addons.clear();
        m_overlays.clear();
        g_event_callbacks.clear();
    }
    for (void *mod : modules) {
        FreeLibrary(static_cast<HMODULE>(mod));
    }
}

bool ReShadeAddonHost::api_register_addon(void *module, uint32_t api_version) {
    if (!module || api_version < 10) {
        host_log::warn("AddonHost", "Rejected addon registration with api_version=" + std::to_string(api_version));
        return false;
    }
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    for (auto &a : m_addons) {
        if (a.module == module) {
            a.registered = true;
            return true;
        }
    }
    LoadedAddonInfo info;
    info.module = module;
    info.name = resolve_addon_name(module);
    info.registered = true;
    m_addons.push_back(std::move(info));
    return true;
}

void ReShadeAddonHost::api_unregister_addon(void *module) {
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    m_addons.erase(
        std::remove_if(m_addons.begin(), m_addons.end(),
            [module](const LoadedAddonInfo &a) { return a.module == module; }),
        m_addons.end());
    m_overlays.erase(
        std::remove_if(m_overlays.begin(), m_overlays.end(),
            [module](const LoadedAddonOverlay &ov) { return ov.module == module; }),
        m_overlays.end());
    for (auto &kv : g_event_callbacks) {
        auto &vec = kv.second;
        vec.erase(
            std::remove_if(vec.begin(), vec.end(),
                [module](const EventSlot &s) { return s.module == module; }),
            vec.end());
    }
}

void ReShadeAddonHost::api_register_event(void *module, uint32_t ev, void *callback) {
    if (!callback) return;
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    g_event_callbacks[ev].push_back({ module, callback });
}

void ReShadeAddonHost::api_unregister_event(void *, uint32_t ev, void *callback) {
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    auto it = g_event_callbacks.find(ev);
    if (it == g_event_callbacks.end()) return;
    auto &vec = it->second;
    vec.erase(std::remove_if(vec.begin(), vec.end(),
        [callback](const EventSlot &s) { return s.callback == callback; }), vec.end());
}

void ReShadeAddonHost::api_register_overlay(void *module, const char *title, void *callback) {
    if (!callback) return;
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    std::string t = (title && *title) ? title : resolve_addon_name(module);
    for (auto &ov : m_overlays) {
        if (ov.callback == callback && ov.title == t) return;
    }
    LoadedAddonOverlay entry;
    entry.module = module;
    entry.addon_name = resolve_addon_name(module);
    entry.title = t;
    entry.callback = callback;
    static uint64_t s_overlay_seq = 1;
    entry.id = "addon_ov_" + std::to_string(s_overlay_seq++) + "_" + t;
    entry.open = false;
    entry.dock_target = AddonDockTarget::Floating;
    m_overlays.push_back(std::move(entry));
}

void ReShadeAddonHost::api_unregister_overlay(void *, const char *title, void *callback) {
    std::lock_guard<std::mutex> lock(g_addon_mutex);
    m_overlays.erase(
        std::remove_if(m_overlays.begin(), m_overlays.end(),
            [&](const LoadedAddonOverlay &ov) {
                if (ov.callback != callback) return false;
                if (!title) return true;
                return ov.title == title;
            }),
        m_overlays.end());
}

void ReShadeAddonHost::api_log(void *, int level, const char *message) {
    if (message) {
        if (level <= 1) host_log::error("ReShadeAddon", message);
        else if (level == 2) host_log::warn("ReShadeAddon", message);
        else host_log::info("ReShadeAddon", message);
    }
}

void ReShadeAddonHost::api_get_base_path(char *path, size_t *path_size) {
    write_cstr_buf(str_utils::wide_to_utf8(m_exe_dir.wstring()), path, path_size);
}

bool ReShadeAddonHost::api_get_config_value(void *, const char *section, const char *key, char *value, size_t *value_size) {
    if (!section || !key || m_ini_path.empty()) return false;
    wchar_t buf[1024] = {};
    std::wstring wsec = str_utils::utf8_to_wide(section);
    std::wstring wkey = str_utils::utf8_to_wide(key);
    DWORD n = GetPrivateProfileStringW(wsec.c_str(), wkey.c_str(), L"__SHADRLAB_MISS__", buf, 1024, m_ini_path.c_str());
    if (n == 0 || std::wcscmp(buf, L"__SHADRLAB_MISS__") == 0) {
        return false;
    }
    write_cstr_buf(str_utils::wide_to_utf8(buf), value, value_size);
    return true;
}

void ReShadeAddonHost::api_set_config_value(void *, const char *section, const char *key, const char *value) {
    if (!section || !key || m_ini_path.empty()) return;
    std::wstring wsec = str_utils::utf8_to_wide(section);
    std::wstring wkey = str_utils::utf8_to_wide(key);
    std::wstring wval = value ? str_utils::utf8_to_wide(value) : L"";
    WritePrivateProfileStringW(wsec.c_str(), wkey.c_str(), wval.c_str(), m_ini_path.c_str());
}

void ReShadeAddonHost::dispatch_begin_effects(ID3D11DeviceContext *, ID3D11RenderTargetView *) {
    std::vector<EventSlot> slots;
    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        auto it = g_event_callbacks.find(static_cast<uint32_t>(reshade::addon_event::reshade_begin_effects));
        if (it != g_event_callbacks.end()) slots = it->second;
    }
    for (const auto &s : slots) {
        auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *, reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view)>(s.callback);
        if (fn) {
            DWORD exc = 0;
            safe_call_effects_cb_seh(fn, &g_runtime, &exc);
            if (exc != 0) host_log::error("AddonHost", "Addon threw SEH exception in begin_effects: " + std::to_string(exc));
        }
    }
}

void ReShadeAddonHost::dispatch_finish_effects(ID3D11DeviceContext *, ID3D11RenderTargetView *) {
    std::vector<EventSlot> slots;
    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        auto it = g_event_callbacks.find(static_cast<uint32_t>(reshade::addon_event::reshade_finish_effects));
        if (it != g_event_callbacks.end()) slots = it->second;
    }
    for (const auto &s : slots) {
        auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *, reshade::api::command_list *, reshade::api::resource_view, reshade::api::resource_view)>(s.callback);
        if (fn) {
            DWORD exc = 0;
            safe_call_effects_cb_seh(fn, &g_runtime, &exc);
            if (exc != 0) host_log::error("AddonHost", "Addon threw SEH exception in finish_effects: " + std::to_string(exc));
        }
    }
}

void ReShadeAddonHost::dispatch_reloaded_effects() {
    std::vector<EventSlot> slots;
    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        auto it = g_event_callbacks.find(static_cast<uint32_t>(reshade::addon_event::reshade_reloaded_effects));
        if (it != g_event_callbacks.end()) slots = it->second;
    }
    for (const auto &s : slots) {
        auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *)>(s.callback);
        if (fn) {
            DWORD exc = 0;
            safe_call_runtime_cb_seh(fn, &g_runtime, &exc);
            if (exc != 0) host_log::error("AddonHost", "Addon threw SEH exception in reloaded_effects: " + std::to_string(exc));
        }
    }
}

void ReShadeAddonHost::dispatch_overlay_events() {
    std::vector<EventSlot> slots;
    {
        std::lock_guard<std::mutex> lock(g_addon_mutex);
        auto it = g_event_callbacks.find(static_cast<uint32_t>(reshade::addon_event::reshade_overlay));
        if (it != g_event_callbacks.end()) slots = it->second;
    }
    for (const auto &s : slots) {
        auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *)>(s.callback);
        if (fn) {
            DWORD exc = 0;
            safe_call_runtime_cb_seh(fn, &g_runtime, &exc);
            if (exc != 0) host_log::error("AddonHost", "Addon threw SEH exception in overlay event: " + std::to_string(exc));
        }
    }
}

void ReShadeAddonHost::render_floating_addon_windows() {
    for (auto &ov : m_overlays) {
        if (!ov.open || ov.dock_target != AddonDockTarget::Floating) continue;
        ImGui::SetNextWindowSize(ImVec2(360.0f, 320.0f), ImGuiCond_FirstUseEver);
        std::string win_label = ov.title + "###" + ov.id;
        if (ImGui::Begin(win_label.c_str(), &ov.open)) {
            render_dock_context_menu(ov);
            if (ImGui::SmallButton("Dock...")) {
                ImGui::OpenPopup(("##dock_btn_" + ov.id).c_str());
            }
            if (ImGui::BeginPopup(("##dock_btn_" + ov.id).c_str())) {
                if (ImGui::MenuItem("Dock in Left Panel (Shaders & Effects)")) ov.dock_target = AddonDockTarget::LeftPanel;
                if (ImGui::MenuItem("Dock in Right Panel (Inspector)")) ov.dock_target = AddonDockTarget::RightPanelTop;
                if (ImGui::MenuItem("Dock in Right Panel (Bottom / Layers)")) ov.dock_target = AddonDockTarget::RightPanelBottom;
                ImGui::EndPopup();
            }
            ImGui::SameLine();
            ImGui::TextDisabled("(%s)", ov.addon_name.c_str());
            ImGui::Separator();

            auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *)>(ov.callback);
            if (fn) {
                DWORD exc = 0;
                safe_call_runtime_cb_seh(fn, &g_runtime, &exc);
                if (exc != 0) ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "Addon crashed (SEH 0x%08lX)", exc);
            }
        }
        ImGui::End();
    }
}

bool ReShadeAddonHost::has_docked_addons(AddonDockTarget target) const {
    for (const auto &ov : m_overlays) {
        if (ov.open && ov.dock_target == target) return true;
    }
    return false;
}

void ReShadeAddonHost::render_docked_addons(AddonDockTarget target) {
    for (auto &ov : m_overlays) {
        if (!ov.open || ov.dock_target != target) continue;
        ImGui::PushID(ov.id.c_str());
        bool header_open = ImGui::CollapsingHeader(ov.title.c_str(), ImGuiTreeNodeFlags_DefaultOpen);
        render_dock_context_menu(ov);
        if (header_open) {
            if (ImGui::SmallButton("Undock")) {
                ov.dock_target = AddonDockTarget::Floating;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Close")) {
                ov.open = false;
            }
            ImGui::Separator();
            auto fn = reinterpret_cast<void(*)(reshade::api::effect_runtime *)>(ov.callback);
            if (fn) {
                DWORD exc = 0;
                safe_call_runtime_cb_seh(fn, &g_runtime, &exc);
                if (exc != 0) ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "Addon crashed (SEH 0x%08lX)", exc);
            }
            ImGui::Spacing();
        }
        ImGui::PopID();
    }
}

} // namespace shaderlab
