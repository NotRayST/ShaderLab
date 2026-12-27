#include "effect_pipeline.h"
#include "reshade_addon_host.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>

namespace {

struct alignas(16) BuiltinEffectParams {
    float p0 = 0.0f;
    float p1 = 0.0f;
    float p2 = 0.0f;
    float p3 = 0.0f;
    float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    float dims[4] = { 1920.0f, 1080.0f, 1.0f / 1920.0f, 1.0f / 1080.0f };
};

const char *kBuiltinVS = R"HLSL(
void VSMain(in uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0)
{
    uv.x = (id == 2) ? 2.0 : 0.0;
    uv.y = (id == 1) ? 2.0 : 0.0;
    pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)HLSL";

const char *kBuiltinPassthroughPS = R"HLSL(
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    return g_Tex.Sample(g_Smp, uv);
}
)HLSL";

const char *kBuiltinLinearToSrgbPS = R"HLSL(
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = g_Tex.Sample(g_Smp, uv);
    float3 rgb = max(c.rgb, 0.0);
    float3 lo = rgb * 12.92;
    float3 hi = 1.055 * pow(rgb, 1.0 / 2.4) - 0.055;
    c.rgb = lerp(lo, hi, step(0.0031308, rgb));
    return c;
}
)HLSL";

const char *kBuiltinDepthEncodePS = R"HLSL(
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float d = saturate(g_Tex.Sample(g_Smp, uv).r);
    return (d * 1000.0) / (1.0 + d * 999.0);
}
)HLSL";

const char *kBuiltinSharpenPS = R"HLSL(
cbuffer Params : register(b0)
{
    float p0; // curve_height
    float p1; // video_level_out
    float p2;
    float p3;
    float4 color;
    float4 dims; // xy=(w,h), zw=(1/w,1/h)
};
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = g_Tex.Sample(g_Smp, uv);
    float2 px = dims.zw;
    float3 n = g_Tex.Sample(g_Smp, uv + float2(0.0, -px.y)).rgb;
    float3 s = g_Tex.Sample(g_Smp, uv + float2(0.0,  px.y)).rgb;
    float3 e = g_Tex.Sample(g_Smp, uv + float2( px.x, 0.0)).rgb;
    float3 w = g_Tex.Sample(g_Smp, uv + float2(-px.x, 0.0)).rgb;

    float3 blur = (n + s + e + w) * 0.25;
    float3 detail = c.rgb - blur;
    float luma_c = dot(c.rgb, float3(0.2126, 0.7152, 0.0722));
    float luma_b = dot(blur, float3(0.2126, 0.7152, 0.0722));
    float edge_weight = saturate(1.0 - abs(luma_c - luma_b) * 4.0);
    float3 out_rgb = saturate(c.rgb + detail * (p0 * 1.45 * (0.4 + 0.6 * edge_weight)));
    if (p1 > 0.5)
    {
        out_rgb = saturate(out_rgb * (219.0 / 255.0) + (16.0 / 255.0));
    }
    return float4(out_rgb, c.a);
}
)HLSL";

const char *kBuiltinVignettePS = R"HLSL(
cbuffer Params : register(b0)
{
    float p0; // _VignetteIntensity
    float p1; // chromatic strength
    float p2;
    float p3;
    float4 color; // _VignetteColor
    float4 dims;
};
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 center = g_Tex.Sample(g_Smp, uv);
    float2 d = uv - 0.5;
    float r2 = dot(d, d);
    float ca_shift = p0 * 0.004;
    float r = g_Tex.Sample(g_Smp, uv - d * ca_shift).r;
    float g = center.g;
    float b = g_Tex.Sample(g_Smp, uv + d * ca_shift).b;
    float3 rgb = float3(r, g, b);

    float vig = saturate(1.0 - r2 * (1.2 + p0 * 1.8));
    rgb = lerp(color.rgb * rgb, rgb, vig);
    return float4(saturate(rgb), center.a);
}
)HLSL";

const char *kBuiltinFilmGrainPS = R"HLSL(
cbuffer Params : register(b0)
{
    float p0; // grain_amount
    float p1; // color_temperature (-1..1 or 6500K centered)
    float p2; // timer_sec
    float p3;
    float4 color;
    float4 dims;
};
Texture2D g_Tex : register(t0);
SamplerState g_Smp : register(s0);

float hash12(float2 p)
{
    float3 p3 = frac(float3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return frac((p3.x + p3.y) * p3.z);
}

float4 PSMain(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
    float4 c = g_Tex.Sample(g_Smp, uv);
    float2 px_coord = floor(uv * dims.xy);
    float n = hash12(px_coord + frac(p2 * 13.37) * 512.0) - 0.5;

    float temp = clamp(p1, -1.0, 1.0);
    float3 grade = c.rgb * float3(1.0 + temp * 0.14, 1.0, 1.0 - temp * 0.14);
    float3 out_rgb = saturate(grade + n * (p0 * 0.25));
    return float4(out_rgb, c.a);
}
)HLSL";

bool compile_builtin_shader(
    const char *src,
    const char *entry,
    const char *target,
    ComPtr<ID3DBlob> &out_blob)
{
    ComPtr<ID3DBlob> err;
    HRESULT hr = D3DCompile(
        src,
        std::strlen(src),
        "BuiltinEffectPipeline",
        nullptr,
        nullptr,
        entry,
        target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        0,
        &out_blob,
        &err
    );
    return SUCCEEDED(hr);
}

std::string normalize_key(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::filesystem::path utf8_to_path(const std::string &utf8) {
    if (utf8.empty()) return {};
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return {};
    std::wstring wide(static_cast<size_t>(wlen - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, wide.data(), wlen);
    return std::filesystem::path(std::move(wide));
}

void hash_combine(uint64_t &seed, uint64_t value) {
    seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6) + (seed >> 2);
}

void hash_bytes(uint64_t &seed, const void *data, size_t len) {
    const auto *p = static_cast<const uint8_t *>(data);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    hash_combine(seed, h);
}

bool is_runtime_time_dependent(const shaderlab::CompiledEffectRuntime &rt) {
    using Sem = shaderlab::SystemUniformSemantic;
    for (const auto &pass : rt.passes) {
        for (const auto &cb : pass.cbuffers) {
            for (const auto &b : cb.bindings) {
                if (b.var_name == "__sl_system_time" || b.var_name == "__sl_framecount_i") {
                    return true;
                }
                switch (b.system_semantic) {
                case Sem::FrameTimeMs:
                case Sem::FrameTimeSec:
                case Sem::FrameCount:
                case Sem::TimerMs:
                case Sem::TimerSec:
                case Sem::UnityTime:
                case Sem::UnitySinTime:
                    return true;
                default:
                    break;
                }
            }
        }
    }
    return false;
}

bool is_srv_render_target(ID3D11ShaderResourceView *srv) {
    if (!srv) return false;
    ComPtr<ID3D11Resource> res;
    srv->GetResource(&res);
    if (!res) return false;
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(res.As(&tex)) || !tex) return false;
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    return (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0;
}

float get_uniform_float(const ShaderLabEffect &eff, const char *name, float fallback) {
    for (const auto &u : eff.uniforms) {
        if (u.name == name) {
            if (u.type == ShaderLabUniform::Type::Bool) return u.bool_val ? 1.0f : 0.0f;
            if (u.type == ShaderLabUniform::Type::Int) return static_cast<float>(u.int_val);
            if (u.type == ShaderLabUniform::Type::Enum) return static_cast<float>(u.enum_selected);
            return u.float_val;
        }
    }
    return fallback;
}

} // namespace

EffectPipeline::EffectPipeline() = default;
EffectPipeline::~EffectPipeline() {
    shutdown();
}

bool EffectPipeline::initialize(ID3D11Device *device) {
    if (!device) return false;
    m_device = device;
    if (!compile_builtin_shaders(device)) return false;
    if (!create_states_and_fallbacks(device)) return false;

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(BuiltinEffectParams);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cbd, nullptr, &m_param_cbuffer))) {
        return false;
    }

    start_compiler_thread();
    m_initialized = true;
    return true;
}

void EffectPipeline::shutdown() {
    stop_compiler_thread();
    m_runtimes.clear();
    m_shared_rts.clear();
    m_failed_compiles.clear();
    m_reshade_depth_tex.Reset(); m_reshade_depth_rtv.Reset(); m_reshade_depth_srv.Reset();
    m_depth_w = 0; m_depth_h = 0;
    m_ps_depth_encode.Reset();
    m_rt_pool.clear();
    m_rt_pool_tick = 0;
    invalidate_cache();
    m_tex_a = nullptr; m_rtv_a = nullptr; m_srv_a = nullptr;
    m_tex_b = nullptr; m_rtv_b = nullptr; m_srv_b = nullptr;
    m_ps_sharpen.Reset(); m_ps_vignette.Reset(); m_ps_filmgrain.Reset(); m_ps_passthrough.Reset();
    m_vs.Reset();
    m_sampler_linear.Reset(); m_sampler_point.Reset();
    m_sampler_linear_wrap.Reset(); m_sampler_point_wrap.Reset();
    m_sampler_linear_mirror.Reset(); m_sampler_linear_border.Reset();
    m_sampler_cache.clear();
    m_ps_linear_to_srgb.Reset();
    m_param_cbuffer.Reset();
    m_blend_all.Reset(); m_blend_rgb_only.Reset();
    m_raster_state.Reset();
    m_dummy_white_srv.Reset();
    m_device.Reset();
    m_target_w = 0;
    m_target_h = 0;
    m_initialized = false;
}

bool EffectPipeline::compile_builtin_shaders(ID3D11Device *device) {
    ComPtr<ID3DBlob> vs_blob, ps_pt, ps_srgb, ps_de, ps_sh, ps_vg, ps_fg;
    if (!compile_builtin_shader(kBuiltinVS, "VSMain", "vs_5_0", vs_blob)) return false;
    if (!compile_builtin_shader(kBuiltinPassthroughPS, "PSMain", "ps_5_0", ps_pt)) return false;
    if (!compile_builtin_shader(kBuiltinLinearToSrgbPS, "PSMain", "ps_5_0", ps_srgb)) return false;
    if (!compile_builtin_shader(kBuiltinDepthEncodePS, "PSMain", "ps_5_0", ps_de)) return false;
    if (!compile_builtin_shader(kBuiltinSharpenPS, "PSMain", "ps_5_0", ps_sh)) return false;
    if (!compile_builtin_shader(kBuiltinVignettePS, "PSMain", "ps_5_0", ps_vg)) return false;
    if (!compile_builtin_shader(kBuiltinFilmGrainPS, "PSMain", "ps_5_0", ps_fg)) return false;

    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &m_vs))) return false;
    if (FAILED(device->CreatePixelShader(ps_pt->GetBufferPointer(), ps_pt->GetBufferSize(), nullptr, &m_ps_passthrough))) return false;
    if (FAILED(device->CreatePixelShader(ps_srgb->GetBufferPointer(), ps_srgb->GetBufferSize(), nullptr, &m_ps_linear_to_srgb))) return false;
    if (FAILED(device->CreatePixelShader(ps_de->GetBufferPointer(), ps_de->GetBufferSize(), nullptr, &m_ps_depth_encode))) return false;
    if (FAILED(device->CreatePixelShader(ps_sh->GetBufferPointer(), ps_sh->GetBufferSize(), nullptr, &m_ps_sharpen))) return false;
    if (FAILED(device->CreatePixelShader(ps_vg->GetBufferPointer(), ps_vg->GetBufferSize(), nullptr, &m_ps_vignette))) return false;
    if (FAILED(device->CreatePixelShader(ps_fg->GetBufferPointer(), ps_fg->GetBufferSize(), nullptr, &m_ps_filmgrain))) return false;
    return true;
}

bool EffectPipeline::create_states_and_fallbacks(ID3D11Device *device) {
    auto mk_sampler = [&](D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE addr, ComPtr<ID3D11SamplerState> &out) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = f;
        sd.AddressU = addr;
        sd.AddressV = addr;
        sd.AddressW = addr;
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        return SUCCEEDED(device->CreateSamplerState(&sd, &out));
    };

    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, m_sampler_linear)) return false;
    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP, m_sampler_point)) return false;
    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP, m_sampler_linear_wrap)) return false;
    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP, m_sampler_point_wrap)) return false;
    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_MIRROR, m_sampler_linear_mirror)) return false;
    if (!mk_sampler(D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_BORDER, m_sampler_linear_border)) return false;

    D3D11_BLEND_DESC bd_all{};
    bd_all.RenderTarget[0].BlendEnable = FALSE;
    bd_all.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device->CreateBlendState(&bd_all, &m_blend_all))) return false;

    D3D11_BLEND_DESC bd_rgb{};
    bd_rgb.RenderTarget[0].BlendEnable = FALSE;
    bd_rgb.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (FAILED(device->CreateBlendState(&bd_rgb, &m_blend_rgb_only))) return false;

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = FALSE;
    if (FAILED(device->CreateRasterizerState(&rd, &m_raster_state))) return false;

    // 1x1 white fallback texture for optional Depth SRVs when depth hasn't been generated yet
    uint32_t white_px = 0xFFFFFFFFu;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = 1;
    td.Height = 1;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = &white_px;
    init_data.SysMemPitch = sizeof(uint32_t);
    ComPtr<ID3D11Texture2D> white_tex;
    if (FAILED(device->CreateTexture2D(&td, &init_data, &white_tex))) return false;
    if (FAILED(device->CreateShaderResourceView(white_tex.Get(), nullptr, &m_dummy_white_srv))) return false;

    return true;
}

bool EffectPipeline::ensure_targets(ID3D11Device *device, uint32_t width, uint32_t height) {
    if (!device || width == 0 || height == 0) return false;
    const uint64_t pool_key = (static_cast<uint64_t>(width) << 32) | static_cast<uint64_t>(height);
    auto it = m_rt_pool.find(pool_key);
    if (it != m_rt_pool.end() && it->second.tex_a && it->second.tex_b) {
        it->second.last_used_tick = ++m_rt_pool_tick;
        m_tex_a = it->second.tex_a.Get();
        m_rtv_a = it->second.rtv_a.Get();
        m_srv_a = it->second.srv_a.Get();
        m_tex_b = it->second.tex_b.Get();
        m_rtv_b = it->second.rtv_b.Get();
        m_srv_b = it->second.srv_b.Get();
        m_target_w = width;
        m_target_h = height;
        return true;
    }

    constexpr size_t kMaxRtPoolEntries = 2;
    while (m_rt_pool.size() >= kMaxRtPoolEntries) {
        auto lru_it = m_rt_pool.begin();
        for (auto cur = m_rt_pool.begin(); cur != m_rt_pool.end(); ++cur) {
            if (cur->second.last_used_tick < lru_it->second.last_used_tick) {
                lru_it = cur;
            }
        }
        if (lru_it->second.w == m_target_w && lru_it->second.h == m_target_h) {
            m_tex_a = nullptr; m_rtv_a = nullptr; m_srv_a = nullptr;
            m_tex_b = nullptr; m_rtv_b = nullptr; m_srv_b = nullptr;
            m_target_w = 0; m_target_h = 0;
        }
        if (lru_it->second.w == m_cached_w && lru_it->second.h == m_cached_h) {
            invalidate_cache();
        }
        m_rt_pool.erase(lru_it);
    }

    PingPongPair pair;
    pair.w = width;
    pair.h = height;
    pair.last_used_tick = ++m_rt_pool_tick;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    if (FAILED(device->CreateTexture2D(&td, nullptr, &pair.tex_a))) return false;
    if (FAILED(device->CreateRenderTargetView(pair.tex_a.Get(), nullptr, &pair.rtv_a))) return false;
    if (FAILED(device->CreateShaderResourceView(pair.tex_a.Get(), nullptr, &pair.srv_a))) return false;

    if (FAILED(device->CreateTexture2D(&td, nullptr, &pair.tex_b))) return false;
    if (FAILED(device->CreateRenderTargetView(pair.tex_b.Get(), nullptr, &pair.rtv_b))) return false;
    if (FAILED(device->CreateShaderResourceView(pair.tex_b.Get(), nullptr, &pair.srv_b))) return false;

    auto &stored = m_rt_pool[pool_key] = std::move(pair);
    m_tex_a = stored.tex_a.Get();
    m_rtv_a = stored.rtv_a.Get();
    m_srv_a = stored.srv_a.Get();
    m_tex_b = stored.tex_b.Get();
    m_rtv_b = stored.rtv_b.Get();
    m_srv_b = stored.srv_b.Get();
    m_target_w = width;
    m_target_h = height;
    return true;
}

std::string EffectPipeline::make_runtime_key(const ShaderLabEffect &effect) {
    if (!effect.file_path.empty()) return normalize_key(effect.file_path);
    return normalize_key(effect.name);
}

bool EffectPipeline::load_and_compile_shader(
    ID3D11Device *device,
    const std::filesystem::path &path,
    uint32_t width,
    uint32_t height,
    ShaderLabEffect &out_effect,
    std::string &out_error)
{
    ID3D11Device *dev = device ? device : m_device.Get();
    if (!dev) {
        out_error = "D3D11 device not initialized";
        return false;
    }

    auto rt = std::make_unique<shaderlab::CompiledEffectRuntime>();
    if (!shaderlab::UniversalHlslParser::parse_and_compile_shader_file(
            dev,
            path,
            width > 0 ? width : 1920u,
            height > 0 ? height : 1080u,
            out_effect,
            *rt,
            out_error,
            &m_shared_rts)) {
        return false;
    }

    std::string key = make_runtime_key(out_effect);
    m_failed_compiles.erase(key);
    m_runtimes[key] = std::move(rt);
    invalidate_cache();
    return true;
}

bool EffectPipeline::has_runtime(const std::string &effect_key) const {
    return m_runtimes.find(normalize_key(effect_key)) != m_runtimes.end();
}

std::string EffectPipeline::get_compile_error(const std::string &effect_key) const {
    auto it = m_failed_compiles.find(normalize_key(effect_key));
    if (it != m_failed_compiles.end()) return it->second.error;
    return {};
}

void EffectPipeline::advance_frame(float frametime_sec) {
    m_frame_count++;
    m_elapsed_timer_ms += std::max(0.0f, frametime_sec) * 1000.0f;
    m_frame_advanced_this_tick = true;
}

void EffectPipeline::start_compiler_thread() {
    stop_compiler_thread();
    {
        std::lock_guard<std::mutex> lk(m_compile_mtx);
        m_stop_compiler = false;
    }
    m_compile_thread = std::thread([this]() {
        for (;;) {
            CompileRequest req;
            {
                std::unique_lock<std::mutex> lk(m_compile_mtx);
                m_compile_cv.wait(lk, [this]() { return m_stop_compiler || !m_compile_queue.empty(); });
                if (m_stop_compiler && m_compile_queue.empty()) break;
                if (m_stop_compiler) break;
                req = std::move(m_compile_queue.front());
                m_compile_queue.pop_front();
            }
            if (req.generation != m_generation.load()) {
                std::lock_guard<std::mutex> lk(m_compile_mtx);
                m_queued_or_compiling_keys.erase(req.key);
                continue;
            }
            auto rt = std::make_unique<shaderlab::CompiledEffectRuntime>();
            ShaderLabEffect temp_eff;
            std::string err;
            bool ok = false;
            if (m_device) {
                // Do not share live GPU m_shared_rts across compiler & render threads.
                ok = shaderlab::UniversalHlslParser::parse_and_compile_shader_file(
                    m_device.Get(), req.path, req.width > 0 ? req.width : 1280u, req.height > 0 ? req.height : 720u,
                    temp_eff, *rt, err, nullptr);
            }
            CompileResult res;
            res.key = req.key;
            res.path = req.path;
            res.runtime = ok ? std::move(rt) : nullptr;
            res.error = std::move(err);
            res.generation = req.generation;
            res.ok = ok;
            {
                std::lock_guard<std::mutex> lk(m_compile_mtx);
                m_completed_compiles.push_back(std::move(res));
            }
        }
    });
}

void EffectPipeline::stop_compiler_thread() {
    {
        std::lock_guard<std::mutex> lk(m_compile_mtx);
        m_stop_compiler = true;
        m_compile_queue.clear();
    }
    m_compile_cv.notify_all();
    if (m_compile_thread.joinable()) {
        m_compile_thread.join();
    }
    std::lock_guard<std::mutex> lk(m_compile_mtx);
    m_queued_or_compiling_keys.clear();
    m_completed_compiles.clear();
}

void EffectPipeline::enqueue_compile_internal(
    const std::string &key, const std::filesystem::path &path, uint32_t width, uint32_t height, bool high_priority)
{
    if (key.empty() || path.empty()) return;
    std::lock_guard<std::mutex> lk(m_compile_mtx);
    if (m_stop_compiler) return;
    if (m_queued_or_compiling_keys.find(key) != m_queued_or_compiling_keys.end()) {
        if (high_priority) {
            for (auto it = m_compile_queue.begin(); it != m_compile_queue.end(); ++it) {
                if (it->key == key) {
                    CompileRequest r = std::move(*it);
                    r.width = width;
                    r.height = height;
                    m_compile_queue.erase(it);
                    m_compile_queue.push_front(std::move(r));
                    break;
                }
            }
        }
        return;
    }
    m_queued_or_compiling_keys.insert(key);
    CompileRequest req{ key, path, width, height, m_generation.load() };
    if (high_priority) {
        m_compile_queue.push_front(std::move(req));
    } else {
        m_compile_queue.push_back(std::move(req));
    }
    m_compile_cv.notify_one();
}

void EffectPipeline::enqueue_precompile(const std::filesystem::path &path, uint32_t width, uint32_t height, bool high_priority) {
    if (path.empty()) return;
    std::string key = normalize_key(gui::to_utf8(path.wstring()));
    if (m_runtimes.find(key) != m_runtimes.end()) {
        return;
    }
    auto fit = m_failed_compiles.find(key);
    if (fit != m_failed_compiles.end()) {
        std::error_code ec;
        auto cur_mtime = std::filesystem::last_write_time(path, ec);
        if (!ec && fit->second.has_mtime && cur_mtime != fit->second.mtime) {
            m_failed_compiles.erase(fit);
        } else {
            return;
        }
    }
    enqueue_compile_internal(key, path, width, height, high_priority);
}

void EffectPipeline::drain_completed_compiles() {
    std::vector<CompileResult> ready;
    {
        std::lock_guard<std::mutex> lk(m_compile_mtx);
        if (m_completed_compiles.empty()) return;
        ready.swap(m_completed_compiles);
        for (const auto &r : ready) {
            m_queued_or_compiling_keys.erase(r.key);
        }
    }
    const uint64_t cur_gen = m_generation.load();
    for (auto &r : ready) {
        if (r.generation != cur_gen) continue;
        if (r.ok && r.runtime) {
            m_failed_compiles.erase(r.key);
            m_runtimes[r.key] = std::move(r.runtime);
            invalidate_cache();
        } else {
            FailedCompileInfo info;
            info.error = r.error.empty() ? "Shader compilation failed" : r.error;
            std::error_code ec;
            auto mt = std::filesystem::last_write_time(r.path.empty() ? utf8_to_path(r.key) : r.path, ec);
            if (!ec) {
                info.mtime = mt;
                info.has_mtime = true;
            }
            m_failed_compiles[r.key] = std::move(info);
        }
    }
}

std::vector<std::filesystem::path> EffectPipeline::discover_shader_files() {
    std::vector<std::filesystem::path> discovered;
    wchar_t exe_buf[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_buf, MAX_PATH) == 0) return discovered;
    std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();

    std::vector<std::filesystem::path> scan_roots;
    std::filesystem::path d = exe_dir;
    for (int up = 0; up < 3 && !d.empty(); ++up) {
        scan_roots.push_back(d / "shaders");
        scan_roots.push_back(d / "Shaders");
        scan_roots.push_back(d / "reshade-shaders" / "Shaders");
        d = d.parent_path();
    }

    std::error_code ec;
    std::unordered_set<std::string> seen_files;
    for (const auto &root : scan_roots) {
        if (!std::filesystem::exists(root, ec) || !std::filesystem::is_directory(root, ec)) continue;
        for (const auto &entry : std::filesystem::recursive_directory_iterator(
                 root, std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = normalize_key(entry.path().extension().string());
            if (ext == ".fx" || ext == ".shader" || ext == ".gdshader" || ext == ".hlsl") {
                auto can = std::filesystem::weakly_canonical(entry.path(), ec);
                std::string key = normalize_key(ec ? entry.path().string() : can.string());
                if (seen_files.insert(key).second) {
                    discovered.push_back(entry.path());
                }
            }
        }
    }
    std::sort(discovered.begin(), discovered.end(), [](const auto &a, const auto &b) {
        return a.filename().wstring() < b.filename().wstring();
    });
    return discovered;
}

void EffectPipeline::clear_external_runtimes() {
    m_generation.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(m_compile_mtx);
        m_compile_queue.clear();
        m_completed_compiles.clear();
        m_queued_or_compiling_keys.clear();
    }
    m_runtimes.clear();
    m_shared_rts.clear();
    m_failed_compiles.clear();
    invalidate_cache();
}

void EffectPipeline::invalidate_cache() {
    m_cache_valid = false;
    m_cached_chain_hash = 0;
    m_cached_w = 0;
    m_cached_h = 0;
    m_cached_input_srv = nullptr;
    m_cached_depth_srv = nullptr;
    m_cached_output_srv = nullptr;
}

ID3D11ShaderResourceView *EffectPipeline::prepare_reshade_depth(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *depth_srv,
    uint32_t width,
    uint32_t height)
{
    if (!depth_srv || !m_device || !context || !m_ps_depth_encode || !m_vs) {
        return m_dummy_white_srv.Get();
    }
    if (m_depth_w != width || m_depth_h != height || !m_reshade_depth_srv || !m_reshade_depth_rtv) {
        m_reshade_depth_tex.Reset();
        m_reshade_depth_rtv.Reset();
        m_reshade_depth_srv.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = width;
        td.Height = height;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R32_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_device->CreateTexture2D(&td, nullptr, &m_reshade_depth_tex))) return depth_srv;
        if (FAILED(m_device->CreateRenderTargetView(m_reshade_depth_tex.Get(), nullptr, &m_reshade_depth_rtv))) return depth_srv;
        if (FAILED(m_device->CreateShaderResourceView(m_reshade_depth_tex.Get(), nullptr, &m_reshade_depth_srv))) return depth_srv;
        m_depth_w = width;
        m_depth_h = height;
    }

    ID3D11ShaderResourceView *null_srvs[16] = {};
    context->PSSetShaderResources(0, 16, null_srvs);
    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MaxDepth = 1.0f;
    context->RSSetViewports(1, &vp);
    context->RSSetState(m_raster_state.Get());
    ID3D11RenderTargetView *rtv = m_reshade_depth_rtv.Get();
    context->OMSetRenderTargets(1, &rtv, nullptr);
    context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);
    context->VSSetShader(m_vs.Get(), nullptr, 0);
    context->PSSetShader(m_ps_depth_encode.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &depth_srv);
    ID3D11SamplerState *smp = m_sampler_linear.Get();
    context->PSSetSamplers(0, 1, &smp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    context->PSSetShaderResources(0, 1, null_srvs);
    return m_reshade_depth_srv.Get();
}

ID3D11SamplerState *EffectPipeline::select_sampler(int filter_mode, int address_u, int address_v) const {
    auto map_addr = [](int mode) -> D3D11_TEXTURE_ADDRESS_MODE {
        if (mode == 1) return D3D11_TEXTURE_ADDRESS_WRAP;
        if (mode == 2) return D3D11_TEXTURE_ADDRESS_MIRROR;
        if (mode == 3) return D3D11_TEXTURE_ADDRESS_BORDER;
        return D3D11_TEXTURE_ADDRESS_CLAMP;
    };
    const int fm = (filter_mode == 1) ? 1 : 0;
    const int au = std::clamp(address_u, 0, 3);
    const int av = std::clamp(address_v, 0, 3);
    const uint32_t key = static_cast<uint32_t>(fm) | (static_cast<uint32_t>(au) << 2) | (static_cast<uint32_t>(av) << 4);
    auto it = m_sampler_cache.find(key);
    if (it != m_sampler_cache.end() && it->second) {
        return it->second.Get();
    }
    if (m_device) {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = (fm == 1) ? D3D11_FILTER_MIN_MAG_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = map_addr(au);
        sd.AddressV = map_addr(av);
        sd.AddressW = map_addr(av);
        sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        ComPtr<ID3D11SamplerState> created;
        if (SUCCEEDED(m_device->CreateSamplerState(&sd, &created)) && created) {
            auto *ptr = created.Get();
            m_sampler_cache[key] = std::move(created);
            return ptr;
        }
    }
    return (fm == 1) ? m_sampler_point.Get() : m_sampler_linear.Get();
}

void EffectPipeline::blit_passthrough(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *src_srv,
    ID3D11RenderTargetView *dst_rtv,
    uint32_t width,
    uint32_t height)
{
    ID3D11ShaderResourceView *null_srvs[16] = {};
    context->PSSetShaderResources(0, 16, null_srvs);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(width);
    vp.Height = static_cast<float>(height);
    vp.MaxDepth = 1.0f;
    context->RSSetViewports(1, &vp);
    context->RSSetState(m_raster_state.Get());
    context->OMSetRenderTargets(1, &dst_rtv, nullptr);
    context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);

    context->VSSetShader(m_vs.Get(), nullptr, 0);
    context->PSSetShader(m_ps_passthrough.Get(), nullptr, 0);
    context->PSSetShaderResources(0, 1, &src_srv);
    ID3D11SamplerState *smp = m_sampler_point.Get();
    context->PSSetSamplers(0, 1, &smp);
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->Draw(3, 0);
    context->PSSetShaderResources(0, 1, null_srvs);
}

void EffectPipeline::execute_runtime_effect(
    ID3D11DeviceContext *context,
    const ShaderLabEffect &effect,
    shaderlab::CompiledEffectRuntime &runtime,
    ID3D11ShaderResourceView *&current_srv,
    bool &use_a,
    uint32_t width,
    uint32_t height,
    ID3D11ShaderResourceView *depth_srv,
    float frametime_sec)
{
    runtime.ensure_custom_rts(m_device.Get(), width, height);

    for (const auto &pass : runtime.passes) {
        if (!pass.is_compute && (!pass.vertex_shader || !pass.pixel_shader)) continue;
        if (pass.is_compute && !pass.compute_shader) continue;

        ID3D11ShaderResourceView *null_srvs[16] = {};
        ID3D11UnorderedAccessView *null_uavs[8] = {};
        context->PSSetShaderResources(0, 16, null_srvs);
        context->CSSetShaderResources(0, 16, null_srvs);
        context->CSSetUnorderedAccessViews(0, 8, null_uavs, nullptr);

        ID3D11RenderTargetView *out_rtvs[8] = {};
        UINT rtv_count = 0;
        uint32_t vp_w = width;
        uint32_t vp_h = height;
        bool writing_main = false;

        if (!pass.is_compute) {
            if (!pass.writes_to_main && !pass.output_rt_indices.empty()) {
                for (int rt_idx : pass.output_rt_indices) {
                    if (rt_idx >= 0 && rt_idx < static_cast<int>(runtime.custom_rts.size()) && runtime.custom_rts[rt_idx] && rtv_count < 8) {
                        const auto &rt = *runtime.custom_rts[rt_idx];
                        out_rtvs[rtv_count++] = rt.rtv.Get();
                        vp_w = rt.cur_width;
                        vp_h = rt.cur_height;
                        if (pass.clear_rt && rt.rtv) {
                            static constexpr float kZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
                            context->ClearRenderTargetView(rt.rtv.Get(), kZero);
                        }
                    }
                }
            }

            writing_main = (rtv_count == 0);
            if (writing_main) {
                ID3D11RenderTargetView *dest_rtv = use_a ? m_rtv_a : m_rtv_b;
                // Preserve true alpha when PS omits SV_Target alpha OR when running ReShade FX
                // that conventionally outputs opaque 1.0 alpha on BackBuffer shaders
                bool preserve_alpha = !pass.ps_outputs_alpha || (runtime.dialect == shaderlab::ShaderDialect::ReShadeFx);
                if (preserve_alpha) {
                    blit_passthrough(context, current_srv, dest_rtv, width, height);
                }
                if (pass.has_custom_blend && pass.blend_state) {
                    context->OMSetBlendState(pass.blend_state.Get(), nullptr, 0xFFFFFFFF);
                } else if (preserve_alpha) {
                    context->OMSetBlendState(m_blend_rgb_only.Get(), nullptr, 0xFFFFFFFF);
                } else {
                    context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);
                }
                out_rtvs[0] = dest_rtv;
                rtv_count = 1;
                vp_w = width;
                vp_h = height;
            } else {
                if (pass.has_custom_blend && pass.blend_state) {
                    context->OMSetBlendState(pass.blend_state.Get(), nullptr, 0xFFFFFFFF);
                } else {
                    context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);
                }
            }

            if (pass.viewport_width > 0) vp_w = pass.viewport_width;
            if (pass.viewport_height > 0) vp_h = pass.viewport_height;
            D3D11_VIEWPORT vp{};
            vp.Width = static_cast<float>(vp_w);
            vp.Height = static_cast<float>(vp_h);
            vp.MaxDepth = 1.0f;
            context->RSSetViewports(1, &vp);
            context->RSSetState(m_raster_state.Get());
            context->OMSetRenderTargets(rtv_count, out_rtvs, nullptr);
        } else {
            context->OMSetRenderTargets(0, nullptr, nullptr);
        }

        // Pack all reflected cbuffers
        const float time_sec = m_elapsed_timer_ms * 0.001f;
        const float ft_ms = frametime_sec * 1000.0f;
        for (const auto &cb : pass.cbuffers) {
            if (!cb.buffer || cb.byte_size == 0) continue;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(cb.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                uint8_t *dst = static_cast<uint8_t *>(mapped.pData);
                std::memset(dst, 0, cb.byte_size);

                for (const auto &b : cb.bindings) {
                    if (b.byte_offset >= cb.byte_size) continue;
                    size_t avail = cb.byte_size - b.byte_offset;

                    auto write_floats = [&](const float *src_f, size_t count) {
                        size_t bytes = std::min(avail, std::min(static_cast<size_t>(b.byte_size), count * sizeof(float)));
                        std::memcpy(dst + b.byte_offset, src_f, bytes);
                    };

                    if (b.var_name == "__sl_system_viewport") {
                        float v[4] = {
                            static_cast<float>(width),
                            static_cast<float>(height),
                            1.0f / std::max(1u, width),
                            1.0f / std::max(1u, height)
                        };
                        write_floats(v, 4);
                        continue;
                    }
                    if (b.var_name == "__sl_system_time") {
                        float v[4] = { ft_ms, m_elapsed_timer_ms, static_cast<float>(m_frame_count), time_sec };
                        write_floats(v, 4);
                        continue;
                    }
                    if (b.var_name == "__sl_framecount_i") {
                        int fc = static_cast<int>(m_frame_count);
                        size_t bytes = std::min(avail, sizeof(int));
                        std::memcpy(dst + b.byte_offset, &fc, bytes);
                        continue;
                    }

                    using Sem = shaderlab::SystemUniformSemantic;
                    if (b.system_semantic != Sem::None) {
                        switch (b.system_semantic) {
                            case Sem::FrameTimeMs: { write_floats(&ft_ms, 1); break; }
                            case Sem::FrameTimeSec: { write_floats(&frametime_sec, 1); break; }
                            case Sem::FrameCount: {
                                if (b.is_int || b.is_uint) {
                                    int fc = static_cast<int>(m_frame_count);
                                    std::memcpy(dst + b.byte_offset, &fc, std::min(avail, sizeof(int)));
                                } else {
                                    float fcf = static_cast<float>(m_frame_count);
                                    write_floats(&fcf, 1);
                                }
                                break;
                            }
                            case Sem::TimerMs: { write_floats(&m_elapsed_timer_ms, 1); break; }
                            case Sem::TimerSec: { write_floats(&time_sec, 1); break; }
                            case Sem::BufferSize: {
                                float v[2] = { static_cast<float>(width), static_cast<float>(height) };
                                write_floats(v, 2);
                                break;
                            }
                            case Sem::PixelSize: {
                                float v[2] = { 1.0f / std::max(1u, width), 1.0f / std::max(1u, height) };
                                write_floats(v, 2);
                                break;
                            }
                            case Sem::BufferWidth: { float v = static_cast<float>(width); write_floats(&v, 1); break; }
                            case Sem::BufferHeight: { float v = static_cast<float>(height); write_floats(&v, 1); break; }
                            case Sem::BufferRcpWidth: { float v = 1.0f / std::max(1u, width); write_floats(&v, 1); break; }
                            case Sem::BufferRcpHeight: { float v = 1.0f / std::max(1u, height); write_floats(&v, 1); break; }
                            case Sem::UnityTime: {
                                float v[4] = { time_sec * 0.05f, time_sec, time_sec * 2.0f, time_sec * 3.0f };
                                write_floats(v, 4);
                                break;
                            }
                            case Sem::UnitySinTime: {
                                float v[4] = {
                                    std::sin(time_sec * 0.125f),
                                    std::sin(time_sec * 0.25f),
                                    std::sin(time_sec * 0.5f),
                                    std::sin(time_sec)
                                };
                                write_floats(v, 4);
                                break;
                            }
                            case Sem::UnityScreenParams: {
                                float v[4] = {
                                    static_cast<float>(width),
                                    static_cast<float>(height),
                                    1.0f + 1.0f / std::max(1u, width),
                                    1.0f + 1.0f / std::max(1u, height)
                                };
                                write_floats(v, 4);
                                break;
                            }
                            case Sem::TexelSize: {
                                float v[4] = {
                                    1.0f / std::max(1u, width),
                                    1.0f / std::max(1u, height),
                                    static_cast<float>(width),
                                    static_cast<float>(height)
                                };
                                write_floats(v, 4);
                                break;
                            }
                            default: break;
                        }
                        continue;
                    }

                    if (b.ui_uniform_index >= 0 && b.ui_uniform_index < static_cast<int>(effect.uniforms.size())) {
                        const auto &u = effect.uniforms[b.ui_uniform_index];
                        switch (u.type) {
                            case ShaderLabUniform::Type::Float: {
                                float v[4] = { u.float_val, u.float_val, u.float_val, u.float_val };
                                write_floats(v, 4);
                                break;
                            }
                            case ShaderLabUniform::Type::Int: {
                                int iv[4] = {
                                    u.int_val,
                                    static_cast<int>(std::llround(u.color_val[1])),
                                    static_cast<int>(std::llround(u.color_val[2])),
                                    static_cast<int>(std::llround(u.color_val[3]))
                                };
                                int count = std::clamp(u.vec_dim, 1, 4);
                                if (b.is_int || b.is_uint || b.is_bool) {
                                    std::memcpy(dst + b.byte_offset, iv, std::min(avail, static_cast<size_t>(count) * sizeof(int)));
                                } else {
                                    float fv[4] = {
                                        static_cast<float>(iv[0]), static_cast<float>(iv[1]),
                                        static_cast<float>(iv[2]), static_cast<float>(iv[3])
                                    };
                                    write_floats(fv, static_cast<size_t>(count));
                                }
                                break;
                            }
                            case ShaderLabUniform::Type::Enum: {
                                if (b.is_int || b.is_uint || b.is_bool) {
                                    std::memcpy(dst + b.byte_offset, &u.enum_selected, std::min(avail, sizeof(int)));
                                } else {
                                    float f = static_cast<float>(u.enum_selected);
                                    write_floats(&f, 1);
                                }
                                break;
                            }
                            case ShaderLabUniform::Type::Bool: {
                                if (b.is_bool || b.is_int || b.is_uint) {
                                    int iv = u.bool_val ? 1 : 0;
                                    std::memcpy(dst + b.byte_offset, &iv, std::min(avail, sizeof(int)));
                                } else {
                                    float fv = u.bool_val ? 1.0f : 0.0f;
                                    write_floats(&fv, 1);
                                }
                                break;
                            }
                            case ShaderLabUniform::Type::Color3: {
                                int count = (u.vec_dim >= 2 && u.vec_dim <= 4) ? u.vec_dim : 3;
                                write_floats(u.color_val, static_cast<size_t>(count));
                                break;
                            }
                            case ShaderLabUniform::Type::Color4: {
                                write_floats(u.color_val, 4);
                                break;
                            }
                        }
                    }
                }
                context->Unmap(cb.buffer.Get(), 0);
            }

            ID3D11Buffer *buf_ptr = cb.buffer.Get();
            if (pass.is_compute) {
                context->CSSetConstantBuffers(cb.bind_point, 1, &buf_ptr);
            } else {
                context->PSSetConstantBuffers(cb.bind_point, 1, &buf_ptr);
                context->VSSetConstantBuffers(cb.bind_point, 1, &buf_ptr);
            }
        }

        // Bind reflected texture slots
        for (const auto &ts : pass.texture_slots) {
            ID3D11ShaderResourceView *srv = current_srv;
            if (ts.kind == shaderlab::ReflectedTextureSlot::SourceKind::DepthBuffer) {
                srv = depth_srv ? depth_srv : m_dummy_white_srv.Get();
            } else if (ts.kind == shaderlab::ReflectedTextureSlot::SourceKind::CustomRenderTarget &&
                       ts.custom_rt_index >= 0 &&
                       ts.custom_rt_index < static_cast<int>(runtime.custom_rts.size()) &&
                       runtime.custom_rts[ts.custom_rt_index]) {
                srv = runtime.custom_rts[ts.custom_rt_index]->srv.Get();
            }
            if (pass.is_compute) {
                context->CSSetShaderResources(ts.bind_point, 1, &srv);
            } else {
                context->PSSetShaderResources(ts.bind_point, 1, &srv);
            }
        }

        // Bind reflected sampler slots
        for (const auto &ss : pass.sampler_slots) {
            ID3D11SamplerState *smp = select_sampler(ss.filter_mode, ss.address_u, ss.address_v);
            if (pass.is_compute) {
                context->CSSetSamplers(ss.bind_point, 1, &smp);
            } else {
                context->PSSetSamplers(ss.bind_point, 1, &smp);
            }
        }

        if (pass.is_compute) {
            for (const auto &us : pass.uav_slots) {
                if (us.custom_rt_index >= 0 && us.custom_rt_index < static_cast<int>(runtime.custom_rts.size()) && runtime.custom_rts[us.custom_rt_index]) {
                    const auto &rt = *runtime.custom_rts[us.custom_rt_index];
                    if (us.mip_level < rt.uavs.size() && rt.uavs[us.mip_level]) {
                        ID3D11UnorderedAccessView *uav = rt.uavs[us.mip_level].Get();
                        context->CSSetUnorderedAccessViews(us.bind_point, 1, &uav, nullptr);
                    }
                }
            }
            context->CSSetShader(pass.compute_shader.Get(), nullptr, 0);
            context->Dispatch(std::max(1u, pass.dispatch_x), std::max(1u, pass.dispatch_y), std::max(1u, pass.dispatch_z));
            context->CSSetUnorderedAccessViews(0, 8, null_uavs, nullptr);
            context->CSSetShaderResources(0, 16, null_srvs);
            context->CSSetShader(nullptr, nullptr, 0);
            continue;
        }

        context->VSSetShader(pass.vertex_shader.Get(), nullptr, 0);
        context->PSSetShader(pass.pixel_shader.Get(), nullptr, 0);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(pass.topology);
        context->Draw(pass.num_vertices, 0);

        context->PSSetShaderResources(0, 16, null_srvs);
        context->OMSetRenderTargets(0, nullptr, nullptr);

        if (!writing_main && pass.generate_mipmaps) {
            for (int rt_idx : pass.output_rt_indices) {
                if (rt_idx >= 0 && rt_idx < static_cast<int>(runtime.custom_rts.size()) && runtime.custom_rts[rt_idx]) {
                    const auto &rt = *runtime.custom_rts[rt_idx];
                    if (rt.spec.mip_levels > 1 && rt.srv) {
                        context->GenerateMips(rt.srv.Get());
                    }
                }
            }
        }

        if (writing_main) {
            current_srv = use_a ? m_srv_a : m_srv_b;
            use_a = !use_a;
            if (pass.srgb_write && m_ps_linear_to_srgb) {
                ID3D11RenderTargetView *srgb_rtv = use_a ? m_rtv_a : m_rtv_b;
                D3D11_VIEWPORT vp{};
                vp.Width = static_cast<float>(width);
                vp.Height = static_cast<float>(height);
                vp.MaxDepth = 1.0f;
                context->RSSetViewports(1, &vp);
                context->RSSetState(m_raster_state.Get());
                context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);
                context->OMSetRenderTargets(1, &srgb_rtv, nullptr);
                context->VSSetShader(m_vs.Get(), nullptr, 0);
                context->PSSetShader(m_ps_linear_to_srgb.Get(), nullptr, 0);
                context->PSSetShaderResources(0, 1, &current_srv);
                ID3D11SamplerState *smp = m_sampler_point.Get();
                context->PSSetSamplers(0, 1, &smp);
                context->IASetInputLayout(nullptr);
                context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                context->Draw(3, 0);
                context->PSSetShaderResources(0, 1, null_srvs);
                context->OMSetRenderTargets(0, nullptr, nullptr);
                current_srv = use_a ? m_srv_a : m_srv_b;
                use_a = !use_a;
            }
        }
    }

    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
}

ID3D11ShaderResourceView *EffectPipeline::process(
    ID3D11DeviceContext *context,
    ID3D11ShaderResourceView *input_srv,
    uint32_t width,
    uint32_t height,
    const std::vector<ShaderLabEffect> &effects,
    ID3D11ShaderResourceView *depth_srv,
    float frametime_sec)
{
    if (!m_initialized || !context || !input_srv || width == 0 || height == 0) {
        return input_srv;
    }

    drain_completed_compiles();

    if (!m_frame_advanced_this_tick) {
        m_frame_count++;
        m_elapsed_timer_ms += std::max(0.0f, frametime_sec) * 1000.0f;
    }
    m_frame_advanced_this_tick = false;

    bool any_enabled = false;
    for (const auto &eff : effects) {
        if (eff.enabled) { any_enabled = true; break; }
    }
    if (!any_enabled) {
        return input_srv;
    }

    if (!ensure_targets(m_device.Get(), width, height)) {
        return input_srv;
    }

    bool cacheable = !is_srv_render_target(input_srv) && !is_srv_render_target(depth_srv);
    uint64_t chain_hash = 0;
    if (cacheable) {
        hash_combine(chain_hash, reinterpret_cast<uintptr_t>(input_srv));
        hash_combine(chain_hash, reinterpret_cast<uintptr_t>(depth_srv));
        hash_combine(chain_hash, (static_cast<uint64_t>(width) << 32) | static_cast<uint64_t>(height));
        for (const auto &eff : effects) {
            if (!eff.enabled) continue;
            hash_bytes(chain_hash, eff.name.data(), eff.name.size());
            hash_bytes(chain_hash, eff.file_path.data(), eff.file_path.size());
            std::string rkey = make_runtime_key(eff);
            auto rt_it = m_runtimes.find(rkey);
            if (rt_it != m_runtimes.end() && rt_it->second) {
                hash_combine(chain_hash, reinterpret_cast<uintptr_t>(rt_it->second.get()));
                if (!eff.file_path.empty() && eff.file_path.rfind("builtin", 0) != 0 &&
                    (rt_it->second->compiled_width != width || rt_it->second->compiled_height != height)) {
                    cacheable = false;
                }
                if (is_runtime_time_dependent(*rt_it->second)) {
                    cacheable = false;
                }
            } else {
                if (!eff.file_path.empty() && eff.file_path.rfind("builtin", 0) != 0) {
                    cacheable = false;
                } else {
                    std::string lname = normalize_key(eff.name);
                    if (lname.find("grain") != std::string::npos) {
                        cacheable = false;
                    }
                }
            }
            for (const auto &u : eff.uniforms) {
                hash_bytes(chain_hash, u.name.data(), u.name.size());
                hash_combine(chain_hash, static_cast<uint64_t>(u.type));
                switch (u.type) {
                case ShaderLabUniform::Type::Float:
                    hash_bytes(chain_hash, &u.float_val, sizeof(u.float_val));
                    break;
                case ShaderLabUniform::Type::Int:
                    hash_bytes(chain_hash, &u.int_val, sizeof(u.int_val));
                    hash_bytes(chain_hash, u.color_val, sizeof(u.color_val));
                    break;
                case ShaderLabUniform::Type::Bool:
                    hash_combine(chain_hash, u.bool_val ? 1ULL : 0ULL);
                    break;
                case ShaderLabUniform::Type::Enum:
                    hash_combine(chain_hash, static_cast<uint64_t>(u.enum_selected));
                    break;
                case ShaderLabUniform::Type::Color3:
                case ShaderLabUniform::Type::Color4:
                    hash_bytes(chain_hash, u.color_val, sizeof(u.color_val));
                    break;
                }
            }
        }
        if (cacheable && m_cache_valid &&
            chain_hash == m_cached_chain_hash &&
            m_cached_w == width && m_cached_h == height &&
            m_cached_input_srv == input_srv &&
            m_cached_depth_srv == depth_srv &&
            m_cached_output_srv &&
            (m_cached_output_srv == m_srv_a || m_cached_output_srv == m_srv_b)) {
            return m_cached_output_srv;
        }
    }

    ID3D11ShaderResourceView *reshade_depth_srv = depth_srv ? prepare_reshade_depth(context, depth_srv, width, height) : nullptr;
    ID3D11ShaderResourceView *current_srv = input_srv;
    bool use_a = true;

    shaderlab::ReShadeAddonHost::get().dispatch_begin_effects(context, nullptr);

    for (const auto &eff : effects) {
        if (!eff.enabled) continue;

        // 1) Check dynamic runtime first (and recompile if resolution changed so compile-time BUFFER_* constants stay exact)
        std::string rkey = make_runtime_key(eff);
        auto rt_it = m_runtimes.find(rkey);
        if (rt_it != m_runtimes.end() && rt_it->second &&
            !eff.file_path.empty() && eff.file_path.rfind("builtin", 0) != 0 &&
            (rt_it->second->compiled_width != width || rt_it->second->compiled_height != height))
        {
            std::error_code ec;
            std::filesystem::path fpath = utf8_to_path(eff.file_path);
            if (std::filesystem::exists(fpath, ec)) {
                enqueue_compile_internal(rkey, fpath, width, height, true);
                continue;
            }
        }
        bool failed_stale = false;
        auto fit = m_failed_compiles.find(rkey);
        if (fit != m_failed_compiles.end() && !eff.file_path.empty() && eff.file_path.rfind("builtin", 0) != 0) {
            std::error_code ec;
            auto cur_mtime = std::filesystem::last_write_time(utf8_to_path(eff.file_path), ec);
            if (!ec && fit->second.has_mtime && cur_mtime != fit->second.mtime) {
                m_failed_compiles.erase(fit);
                failed_stale = true;
            }
        }
        if (rt_it == m_runtimes.end() && !eff.file_path.empty() &&
            eff.file_path.rfind("builtin", 0) != 0 &&
            (failed_stale || m_failed_compiles.find(rkey) == m_failed_compiles.end()))
        {
            std::error_code ec;
            std::filesystem::path fpath = utf8_to_path(eff.file_path);
            if (std::filesystem::exists(fpath, ec)) {
                enqueue_compile_internal(rkey, fpath, width, height, true);
                continue;
            }
        }

        if (rt_it != m_runtimes.end() && rt_it->second && rt_it->second->valid) {
            execute_runtime_effect(
                context,
                eff,
                *rt_it->second,
                current_srv,
                use_a,
                width,
                height,
                reshade_depth_srv,
                frametime_sec
            );
            continue;
        }

        // 2) Built-in sample effects (backward compatible & alpha preserving)
        ID3D11PixelShader *builtin_ps = nullptr;
        BuiltinEffectParams params{};
        params.dims[0] = static_cast<float>(width);
        params.dims[1] = static_cast<float>(height);
        params.dims[2] = 1.0f / static_cast<float>(width);
        params.dims[3] = 1.0f / static_cast<float>(height);

        std::string lname = normalize_key(eff.name);
        if (lname.find("sharpen") != std::string::npos) {
            builtin_ps = m_ps_sharpen.Get();
            params.p0 = get_uniform_float(eff, "curve_height", 0.7f);
            params.p1 = get_uniform_float(eff, "video_level_out", 0.0f);
        } else if (lname.find("vignette") != std::string::npos) {
            builtin_ps = m_ps_vignette.Get();
            params.p0 = get_uniform_float(eff, "_VignetteIntensity", 0.4f);
            for (const auto &u : eff.uniforms) {
                if (u.name == "_VignetteColor") {
                    std::memcpy(params.color, u.color_val, sizeof(params.color));
                    break;
                }
            }
        } else if (lname.find("grain") != std::string::npos) {
            builtin_ps = m_ps_filmgrain.Get();
            params.p0 = get_uniform_float(eff, "grain_amount", 0.15f);
            params.p1 = get_uniform_float(eff, "color_temperature", 0.0f);
            params.p2 = m_elapsed_timer_ms * 0.001f;
        } else {
            continue;
        }

        ID3D11ShaderResourceView *null_srvs[16] = {};
        context->PSSetShaderResources(0, 16, null_srvs);

        ID3D11RenderTargetView *dest_rtv = use_a ? m_rtv_a : m_rtv_b;
        D3D11_VIEWPORT vp{};
        vp.Width = static_cast<float>(width);
        vp.Height = static_cast<float>(height);
        vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);
        context->RSSetState(m_raster_state.Get());
        context->OMSetRenderTargets(1, &dest_rtv, nullptr);
        context->OMSetBlendState(m_blend_all.Get(), nullptr, 0xFFFFFFFF);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(m_param_cbuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, &params, sizeof(params));
            context->Unmap(m_param_cbuffer.Get(), 0);
        }

        context->VSSetShader(m_vs.Get(), nullptr, 0);
        context->PSSetShader(builtin_ps, nullptr, 0);
        ID3D11Buffer *cb = m_param_cbuffer.Get();
        context->PSSetConstantBuffers(0, 1, &cb);
        context->PSSetShaderResources(0, 1, &current_srv);
        ID3D11SamplerState *smp = m_sampler_linear.Get();
        context->PSSetSamplers(0, 1, &smp);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->Draw(3, 0);

        context->PSSetShaderResources(0, 1, null_srvs);
        current_srv = use_a ? m_srv_a : m_srv_b;
        use_a = !use_a;
    }

    shaderlab::ReShadeAddonHost::get().dispatch_finish_effects(context, nullptr);
    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    if (cacheable && (current_srv == m_srv_a || current_srv == m_srv_b)) {
        m_cache_valid = true;
        m_cached_chain_hash = chain_hash;
        m_cached_w = width;
        m_cached_h = height;
        m_cached_input_srv = input_srv;
        m_cached_depth_srv = depth_srv;
        m_cached_output_srv = current_srv;
    } else {
        invalidate_cache();
    }
    return current_srv;
}
