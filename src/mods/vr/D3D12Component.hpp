#pragma once

#include <array>
#include <optional>

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <mutex>
#include <wrl.h>

#include <../../directxtk12-src/Inc/GraphicsMemory.h>
#include <../../directxtk12-src/Inc/SpriteBatch.h>

#include "d3d12/ResourceCopier.hpp"
#include "d3d12/TextureContext.hpp"

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D12
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <openvr.h>

#include "PDAFWPlugin.h"

class VR;

namespace vrmod {
class D3D12Component {
public:
    EyeFrameBuffers m_eyeFrameBuffers;

    vr::EVRCompositorError on_frame(VR* vr);
    void on_post_present(VR* vr);

    void on_reset(VR* vr);

    void force_reset() { m_force_reset = true; }

    const auto& get_backbuffer_size() const { return m_backbuffer_size; }

    auto is_initialized() const { return m_openvr.left_eye_tex[0].texture != nullptr; }

    auto& openxr() { return m_openxr; }

private:
    void setup();
    void setup_sprite_batch_pso(DXGI_FORMAT output_format);
    void render_srv_to_rtv(ID3D12GraphicsCommandList* command_list, const d3d12::TextureContext& src, const d3d12::TextureContext& dst, D3D12_RESOURCE_STATES src_state, D3D12_RESOURCE_STATES dst_state);

    template <typename T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    ComPtr<ID3D12Resource> m_prev_backbuffer{};
    d3d12::TextureContext m_backbuffer_copy{};
    d3d12::TextureContext m_converted_eye_tex{};
    std::array<d3d12::ResourceCopier, 3> m_generic_copiers{};

    std::unique_ptr<DirectX::DX12::SpriteBatch> m_sprite_batch{};

    // Mimicking what OpenXR does.
    struct OpenVR {
        d3d12::TextureContext& get_left() {
            auto& ctx = this->left_eye_tex[this->texture_counter % left_eye_tex.size()];

            return ctx;
        }

        d3d12::TextureContext& get_right() {
            auto& ctx = this->right_eye_tex[this->texture_counter % right_eye_tex.size()];

            return ctx;
        }

        d3d12::TextureContext& acquire_left() {
            auto& ctx = get_left();
            ctx.commands.wait(INFINITE);

            return ctx;
        }

        d3d12::TextureContext& acquire_right() {
            auto& ctx = get_right();
            ctx.commands.wait(INFINITE);

            return ctx;
        }

        void copy_left(ID3D12Resource* src) {
            auto& ctx = this->acquire_left();
            ctx.commands.copy(src, ctx.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ctx.commands.execute();
        }

        void copy_right(ID3D12Resource* src) {
            auto& ctx = this->acquire_right();
            ctx.commands.copy(src, ctx.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            ctx.commands.execute();
        }

        std::array<d3d12::TextureContext, 1> left_eye_tex{};
        std::array<d3d12::TextureContext, 1> right_eye_tex{};
        uint32_t texture_counter{0};
        DXGI_FORMAT last_format{};
    } m_openvr;

    struct OpenXR {
        void initialize(XrSessionCreateInfo& session_info);
        std::optional<std::string> create_swapchains();
        void destroy_swapchains();
        void copy(uint32_t swapchain_idx, ID3D12Resource* resource, D3D12_BOX* src_box, D3D12_RESOURCE_STATES src_state);
        void wait_for_all_copies() {
            std::scoped_lock _{this->mtx};

            for (auto& ctx : this->contexts) {
                for (auto& texture_ctx : ctx.texture_contexts) {
                    texture_ctx->commands.wait(INFINITE);
                }
            }
        }

        XrGraphicsBindingD3D12KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};

        struct SwapchainContext {
            std::vector<XrSwapchainImageD3D12KHR> textures{};
            std::vector<std::unique_ptr<d3d12::TextureContext>> texture_contexts{};
            uint32_t num_textures_acquired{0};
        };

        std::vector<SwapchainContext> contexts{};
        std::recursive_mutex mtx{};
        std::array<uint32_t, 2> last_resolution{};
        DXGI_FORMAT last_format{};
    } m_openxr;

    struct AfrFoveatedCompositor {
        bool ensure_pipeline(ID3D12Device* device);
        ID3D12Resource* render(
            ID3D12Device* device,
            ID3D12Resource* backbuffer,
            ID3D12Resource* fovea_backup,
            ID3D12Resource* ui_fovea,
            uint32_t out_w,
            uint32_t out_h,
            int eye_idx,
            float vp_x, float vp_y, float vp_w, float vp_h,
            float fade_l, float fade_r, float fade_t, float fade_b,
            float rounded_radius,
            float edge_cutout,
            float blur_radius);
        void reset();

        d3d12::CommandContext cmd{};
        ComPtr<ID3D12RootSignature> root_sig{};
        ComPtr<ID3D12PipelineState> pso{};
        ComPtr<ID3D12DescriptorHeap> srv_heap{};
        ComPtr<ID3D12DescriptorHeap> rtv_heap{};
        ComPtr<ID3D12Resource> periph_copy{};
        ComPtr<ID3D12Resource> output{};
        UINT srv_inc{0};
        UINT rtv_inc{0};
        uint32_t periph_w{0}, periph_h{0};
        DXGI_FORMAT periph_fmt{DXGI_FORMAT_UNKNOWN};
        uint32_t out_w{0}, out_h{0};
        bool init_failed{false};
    } m_afr_foveated;

    uint32_t m_backbuffer_size[2]{};
    bool m_backbuffer_is_8bit{false};
    bool m_force_reset{false};
};
} // namespace vrmod