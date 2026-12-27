#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "GUI/types.h"
#include "hlsl_parser.h"

using Microsoft::WRL::ComPtr;
using gui::ShaderLabEffect;
using gui::ShaderLabUniform;

class EffectPipeline {
public:
    EffectPipeline();
    ~EffectPipeline();

    bool initialize(ID3D11Device *device);
    void shutdown();

    bool ensure_targets(ID3D11Device *device, uint32_t width, uint32_t height);

    bool load_and_compile_shader(
        ID3D11Device *device,
        const std::filesystem::path &path,
        uint32_t width,
        uint32_t height,
        ShaderLabEffect &out_effect,
        std::string &out_error
    );

    bool has_runtime(const std::string &effect_key) const;
    void enqueue_precompile(const std::filesystem::path &path, uint32_t width, uint32_t height, bool high_priority = false);
    void clear_external_runtimes();
    void invalidate_cache();
    void advance_frame(float frametime_sec);
    std::string get_compile_error(const std::string &effect_key) const;

    static std::vector<std::filesystem::path> discover_shader_files();

    ID3D11ShaderResourceView *process(
        ID3D11DeviceContext *context,
        ID3D11ShaderResourceView *input_srv,
        uint32_t width,
        uint32_t height,
        const std::vector<ShaderLabEffect> &effects,
        ID3D11ShaderResourceView *depth_srv = nullptr,
        float frametime_sec = 1.0f / 60.0f
    );

private:
    bool compile_builtin_shaders(ID3D11Device *device);
    bool create_states_and_fallbacks(ID3D11Device *device);
    void blit_passthrough(
        ID3D11DeviceContext *context,
        ID3D11ShaderResourceView *src_srv,
        ID3D11RenderTargetView *dst_rtv,
        uint32_t width,
        uint32_t height
    );
    void execute_runtime_effect(
        ID3D11DeviceContext *context,
        const ShaderLabEffect &effect,
        shaderlab::CompiledEffectRuntime &runtime,
        ID3D11ShaderResourceView *&current_srv,
        bool &use_a,
        uint32_t width,
        uint32_t height,
        ID3D11ShaderResourceView *depth_srv,
        float frametime_sec
    );
    static std::string make_runtime_key(const ShaderLabEffect &effect);
    ID3D11SamplerState *select_sampler(int filter_mode, int address_u, int address_v) const;
    ID3D11ShaderResourceView *prepare_reshade_depth(
        ID3D11DeviceContext *context,
        ID3D11ShaderResourceView *depth_srv,
        uint32_t width,
        uint32_t height
    );

    ComPtr<ID3D11Device> m_device;
    ComPtr<ID3D11VertexShader> m_vs;
    ComPtr<ID3D11SamplerState> m_sampler_linear;
    ComPtr<ID3D11SamplerState> m_sampler_point;
    ComPtr<ID3D11SamplerState> m_sampler_linear_wrap;
    ComPtr<ID3D11SamplerState> m_sampler_point_wrap;
    ComPtr<ID3D11SamplerState> m_sampler_linear_mirror;
    ComPtr<ID3D11SamplerState> m_sampler_linear_border;
    mutable std::unordered_map<uint32_t, ComPtr<ID3D11SamplerState>> m_sampler_cache;
    ComPtr<ID3D11Buffer> m_param_cbuffer;
    ComPtr<ID3D11BlendState> m_blend_all;
    ComPtr<ID3D11BlendState> m_blend_rgb_only;
    ComPtr<ID3D11RasterizerState> m_raster_state;
    ComPtr<ID3D11ShaderResourceView> m_dummy_white_srv;

    struct PingPongPair {
        uint32_t w = 0;
        uint32_t h = 0;
        uint64_t last_used_tick = 0;
        ComPtr<ID3D11Texture2D> tex_a;
        ComPtr<ID3D11RenderTargetView> rtv_a;
        ComPtr<ID3D11ShaderResourceView> srv_a;
        ComPtr<ID3D11Texture2D> tex_b;
        ComPtr<ID3D11RenderTargetView> rtv_b;
        ComPtr<ID3D11ShaderResourceView> srv_b;
    };
    std::unordered_map<uint64_t, PingPongPair> m_rt_pool;
    uint64_t m_rt_pool_tick = 0;

    uint32_t m_target_w = 0;
    uint32_t m_target_h = 0;
    ID3D11Texture2D *m_tex_a = nullptr;
    ID3D11RenderTargetView *m_rtv_a = nullptr;
    ID3D11ShaderResourceView *m_srv_a = nullptr;

    ID3D11Texture2D *m_tex_b = nullptr;
    ID3D11RenderTargetView *m_rtv_b = nullptr;
    ID3D11ShaderResourceView *m_srv_b = nullptr;

    ComPtr<ID3D11PixelShader> m_ps_sharpen;
    ComPtr<ID3D11PixelShader> m_ps_vignette;
    ComPtr<ID3D11PixelShader> m_ps_filmgrain;
    ComPtr<ID3D11PixelShader> m_ps_passthrough;
    ComPtr<ID3D11PixelShader> m_ps_linear_to_srgb;
    ComPtr<ID3D11PixelShader> m_ps_depth_encode;

    uint32_t m_depth_w = 0;
    uint32_t m_depth_h = 0;
    ComPtr<ID3D11Texture2D> m_reshade_depth_tex;
    ComPtr<ID3D11RenderTargetView> m_reshade_depth_rtv;
    ComPtr<ID3D11ShaderResourceView> m_reshade_depth_srv;

    struct CompileRequest {
        std::string key;
        std::filesystem::path path;
        uint32_t width = 1280;
        uint32_t height = 720;
        uint64_t generation = 0;
    };
    struct CompileResult {
        std::string key;
        std::filesystem::path path;
        std::unique_ptr<shaderlab::CompiledEffectRuntime> runtime;
        std::string error;
        uint64_t generation = 0;
        bool ok = false;
    };
    void start_compiler_thread();
    void stop_compiler_thread();
    void enqueue_compile_internal(const std::string &key, const std::filesystem::path &path, uint32_t width, uint32_t height, bool high_priority);
    void drain_completed_compiles();

    shaderlab::SharedRtPool m_shared_rts;
    mutable std::mutex m_compile_mtx;
    std::condition_variable m_compile_cv;
    std::deque<CompileRequest> m_compile_queue;
    std::unordered_set<std::string> m_queued_or_compiling_keys;
    std::vector<CompileResult> m_completed_compiles;
    std::thread m_compile_thread;
    bool m_stop_compiler = false;
    std::atomic<uint64_t> m_generation{1};

    std::unordered_map<std::string, std::unique_ptr<shaderlab::CompiledEffectRuntime>> m_runtimes;
    struct FailedCompileInfo {
        std::string error;
        std::filesystem::file_time_type mtime{};
        bool has_mtime = false;
    };
    std::unordered_map<std::string, FailedCompileInfo> m_failed_compiles;

    uint32_t m_frame_count = 0;
    float m_elapsed_timer_ms = 0.0f;
    bool m_frame_advanced_this_tick = false;
    bool m_initialized = false;

    bool m_cache_valid = false;
    uint64_t m_cached_chain_hash = 0;
    uint32_t m_cached_w = 0;
    uint32_t m_cached_h = 0;
    ID3D11ShaderResourceView *m_cached_input_srv = nullptr;
    ID3D11ShaderResourceView *m_cached_depth_srv = nullptr;
    ID3D11ShaderResourceView *m_cached_output_srv = nullptr;
};
