#include <openvr.h>
#include <d3dcompiler.h>
#include <utility/ScopeGuard.hpp>

#include "../VR.hpp"

#include <../../directxtk12-src/Inc/ResourceUploadBatch.h>
#include <../../directxtk12-src/Inc/RenderTargetState.h>
#include <../../directxtk12-src/Src/d3dx12.h>

#include "D3D12Component.hpp"

namespace vrmod {
vr::EVRCompositorError D3D12Component::on_frame(VR* vr) {
    if (m_openvr.left_eye_tex[0].texture == nullptr || m_force_reset) {
        setup();
    }

    auto& hook = g_framework->get_d3d12_hook();
    
    // get device
    auto device = hook->get_device();

    // get command queue
    auto command_queue = hook->get_command_queue();

    // get swapchain
    auto swapchain = hook->get_swap_chain();

    // get back buffer
    ComPtr<ID3D12Resource> backbuffer{};

    const auto backbuffer_index = swapchain->GetCurrentBackBufferIndex();

    if (FAILED(swapchain->GetBuffer(backbuffer_index, IID_PPV_ARGS(&backbuffer)))) {
        spdlog::error("[VR] Failed to get back buffer");
        return vr::VRCompositorError_None;
    }

    if (backbuffer == nullptr) {
        spdlog::error("[VR] Failed to get back buffer.");
        return vr::VRCompositorError_None;
    }
    auto eye_texture = backbuffer;

    const bool use_pd_afw = vr->is_using_any_afw() && vr->ensure_pd_afw_initialized();
    const bool use_afr_foveated = !use_pd_afw && vr->is_using_afr_foveated();

    if (use_afr_foveated) {
        const auto frame_count_fov = vr->m_render_frame_count;
        const int eye_idx_fov = (frame_count_fov % 2 == vr->m_left_eye_interval) ? 0 : 1;
        ComPtr<ID3D12Resource> fovea_res;
        {
            std::scoped_lock _{vr->m_afr_fovea_mtx};
            fovea_res = vr->m_afr_fovea_backup[eye_idx_fov];
        }
        const auto foveated_vp = vr->get_runtime()->foveated_viewports[eye_idx_fov];
        const auto fparams = vr->get_foveated_composite_params();
        float edge_cutout = vr->get_edge_scan_line_fix_range();
        edge_cutout = (edge_cutout > 0.0f) ? (1.0f - 1.0f / (1.0f + edge_cutout)) : 0.0f;
        ID3D12Resource* ui_fovea = vr->m_enable_ui_fix->value() ? vr->uiBufferTex[0] : nullptr;
        if (ID3D12Resource* composited = m_afr_foveated.render(
                device, backbuffer.Get(), fovea_res.Get(), ui_fovea,
                vr->get_hmd_width(), vr->get_hmd_height(), eye_idx_fov,
                foveated_vp.TopLeftX, foveated_vp.TopLeftY, foveated_vp.Width, foveated_vp.Height,
                fparams.fFadeLeft, fparams.fFadeRight, fparams.fFadeTop, fparams.fFadeBottom,
                fparams.fRoundedRadius, edge_cutout, vr->get_foveated_periphery_blur())) {
            eye_texture = composited;
        }
    } else if (!m_backbuffer_is_8bit && !use_pd_afw && m_converted_eye_tex.texture != nullptr) {
        auto command_list = m_backbuffer_copy.commands.cmd_list.Get();
        m_backbuffer_copy.commands.wait(INFINITE);

        // Copy current backbuffer into our copy so we can use it as an SRV.
        m_backbuffer_copy.commands.copy(backbuffer.Get(), m_backbuffer_copy.texture.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PRESENT);

        float clear_color[4]{0.0f, 0.0f, 0.0f, 0.0f};
        m_backbuffer_copy.commands.clear_rtv(m_converted_eye_tex, clear_color, D3D12_RESOURCE_STATE_PRESENT);

        // Convert the 10-bit/HDR backbuffer to 8-bit for OpenXR/OpenVR submission.
        render_srv_to_rtv(command_list, m_backbuffer_copy, m_converted_eye_tex, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PRESENT);

        m_backbuffer_copy.commands.execute();

        eye_texture = m_converted_eye_tex.texture;
    }

    auto runtime = vr->get_runtime();


    const auto frame_count = vr->m_render_frame_count;

    
    //#############################
    //#Frame Warp Module Start
    //#############################
    if (use_pd_afw) {
    EyeIndex nEye = (frame_count % 2 == vr->m_left_eye_interval) ? EyeLeft : EyeRight;
    EyeIndex nEyeOther = (frame_count % 2 == vr->m_left_eye_interval) ? EyeRight : EyeLeft;
    if (!m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture || !m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture) {
        DXGI_FORMAT afw_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        switch (backbuffer->GetDesc().Format) {
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            case DXGI_FORMAT_B8G8R8A8_UNORM:
            case DXGI_FORMAT_B8G8R8A8_TYPELESS:
                afw_fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
                break;
            default:
                afw_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
                break;
        }
        FrameWarpInitParams init_params = {vr->get_hmd_width(), vr->get_hmd_height(), afw_fmt};
        m_eyeFrameBuffers = InitFrameWarp(init_params);
        if (runtime->is_openvr() && m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture && m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture) {
            force_reset();
        }
    }
    auto eyeFrameBuffer = m_eyeFrameBuffers.eyeFrameBuffers[nEye];
    auto otherEyeFrameBuffer = m_eyeFrameBuffers.eyeFrameBuffers[nEyeOther];
    FrameWarpEvaluateParams params;
    if (eyeFrameBuffer.color.pTexture != nullptr) {

    auto colorDesc = eyeFrameBuffer.color.pTexture->GetDesc();
    static TextureDesc texDesc[4];
    int texIndex = m_backbuffer_is_8bit || true ? backbuffer_index : 3;
    if (texDesc[texIndex].pTexture != eye_texture.Get()) {
        texDesc[texIndex].pTexture = eye_texture.Get();
        texDesc[texIndex].initialState = D3D12_RESOURCE_STATE_PRESENT;
        if (texIndex == 3)
            texDesc[texIndex].initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        vr->d3d12Renderer->SetupTextureDesc(texDesc[texIndex]);
    }
    if (texDesc[backbuffer_index].pTexture != backbuffer.Get()) {
        texDesc[backbuffer_index].pTexture = backbuffer.Get();
        texDesc[backbuffer_index].initialState = D3D12_RESOURCE_STATE_PRESENT;
        vr->d3d12Renderer->SetupTextureDesc(texDesc[backbuffer_index]);
    }
    
    if (vr->m_enable_ui_fix->value() ) {
        for (int i = 0; i < 2; i++) {
            if (vr->uiBufferDesc[i].pTexture != vr->uiBufferTex[i]) {
                vr->uiBufferDesc[i].pTexture = vr->uiBufferTex[i];
                vr->uiBufferDesc[i].initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                vr->d3d12Renderer->SetupTextureDesc(vr->uiBufferDesc[i]);
            }
        }
        if (vr->is_using_afw_foveated() && vr->uiBufferTex[0]) {
            auto desc = vr->uiBufferTex[0]->GetDesc();
            if (vr->multipassUIBufferDesc.pTexture == NULL || vr->multipassUIBufferDesc.pTexture->GetDesc().Width != colorDesc.Width ||
                vr->multipassUIBufferDesc.pTexture->GetDesc().Height != colorDesc.Height || vr->multipassUIBufferDesc.pTexture->GetDesc().Format != desc.Format) {
                vr->d3d12Renderer->CreateTexture(colorDesc.Width, colorDesc.Height, desc.Format, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->multipassUIBufferDesc, false);
            }
        }
    }

    for (int i = 0; i < 2; i++) {
        if (vr->depthDesc[i].pTexture != vr->depthTex[i]) {
            vr->depthDesc[i].pTexture = vr->depthTex[i];
            vr->depthDesc[i].initialState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            vr->d3d12Renderer->SetupTextureDesc(vr->depthDesc[i]);
            vr->depthDesc[i].type = Depth;
        }
    }
    if (vr->depthTex[0]) {
        auto desc = vr->depthTex[0]->GetDesc();
        if (vr->motionVectorsDesc.pTexture == NULL || vr->motionVectorsDesc.pTexture->GetDesc().Width != desc.Width ||
            vr->motionVectorsDesc.pTexture->GetDesc().Height != desc.Height) {
            vr->d3d12Renderer->CreateTexture(desc.Width, desc.Height, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->motionVectorsDesc, true);
        }
        if (vr->is_using_afw_foveated() &&
            (vr->motionVectorsCorrectedDesc.pTexture == NULL || vr->motionVectorsCorrectedDesc.pTexture->GetDesc().Width != desc.Width ||
                vr->motionVectorsCorrectedDesc.pTexture->GetDesc().Height != desc.Height)) {
            vr->d3d12Renderer->CreateTexture(desc.Width, desc.Height, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->motionVectorsCorrectedDesc, true);
        }
        if (vr->is_using_afw_foveated() &&
            (vr->foveatedDepthDesc.pTexture == NULL || vr->foveatedDepthDesc.pTexture->GetDesc().Width != desc.Width ||
                vr->foveatedDepthDesc.pTexture->GetDesc().Height != desc.Height)) {
            vr->d3d12Renderer->CreateTexture(desc.Width, desc.Height, desc.Format, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, vr->foveatedDepthDesc, false);
        }
    }

    auto cmdList = vr->d3d12Renderer->BeginCommandList(backbuffer_index);

    if ((vr->is_using_any_afw()) && m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture && vr->depthTex[0]) {
        static FrameBufferDesc s_CurrentEyeFrameBuffer{};

        s_CurrentEyeFrameBuffer.color = texDesc[texIndex];
        s_CurrentEyeFrameBuffer.depth = vr->depthDesc[0];
        s_CurrentEyeFrameBuffer.motionVectors = vr->motionVectorsDesc;

	    if (!vr->get_runtime()->hiddenAreaMeshVextexBuffer[0].pVextexBuffer && vr->get_runtime()->hiddenAreaMesh[0].pVertexData) {
            UINT vertexSize = sizeof(vr::HmdVector2_t);
            vr->d3d12Renderer->CreateVertexBuffer(cmdList, vr->get_runtime()->hiddenAreaMeshVextexBuffer[0], vr->get_runtime()->hiddenAreaMesh[0].unTriangleCount * 3, vertexSize,
                (float*)vr->get_runtime()->hiddenAreaMesh[0].pVertexData);
            vr->d3d12Renderer->CreateVertexBuffer(cmdList, vr->get_runtime()->hiddenAreaMeshVextexBuffer[1], vr->get_runtime()->hiddenAreaMesh[1].unTriangleCount * 3, vertexSize,
                (float*)vr->get_runtime()->hiddenAreaMesh[1].pVertexData);
        }

        params.InCmdList = cmdList;
        params.InEyeFrameBuffer = &s_CurrentEyeFrameBuffer;
        params.InUIColorAlpha = NULL;
        params.IsHudlessColor = true;
        params.MotionVectorsType = vr->is_fix_dlss()? Normal : FromOtherEye;
        params.InMotionScale[0] = (float)colorDesc.Width;
        params.InMotionScale[1] = (float)colorDesc.Height;
        params.Mode = (FrameWarpMode)vr->m_framewarp_mode->value();
        params.EyeIndex = nEye;
        params.ClearBeforeWarping = vr->m_clear_before_framewarp->value();
        params.CameraData = &vr->cameraData[nEye];
        params.IgnoreMotionThreshold = vr->m_ignore_motion_threshold->value();
        params.Debug = vr->m_framewarp_debug->value();

        if (!vr->is_foveated_rendering()) {
            if (vr->m_enable_ui_fix->value() && vr->uiBufferDesc[0].pTexture) {
                params.InUIColorAlpha = &vr->uiBufferDesc[0];
                params.IsHudlessColor = false;
            }
            // Sharpening
            if (vr->is_enable_sharpening() && vr->get_sharpness() > 0) {
                vr->d3d12Renderer->Sharpen(cmdList, eyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color, vr->get_sharpness());
                s_CurrentEyeFrameBuffer.color = eyeFrameBuffer.color;
            }
            EvaluateFrameWarp(params);
        } else if (vr->is_using_afw_foveated()) {
            auto foveatedVP = vr->get_runtime()->foveated_viewports[nEye];
            D3D12_VIEWPORT vp;
            vp.TopLeftX = foveatedVP.TopLeftX * colorDesc.Width;
            vp.TopLeftY = foveatedVP.TopLeftY * colorDesc.Height;
            vp.Width = foveatedVP.Width * colorDesc.Width;
            vp.Height = foveatedVP.Height * colorDesc.Height;
            vp.MinDepth = 0;
            vp.MaxDepth = 1;
            FLOAT black[4] = {0, 0, 0, 0};
            if (vr->multipassBackupDesc[nEye].pTexture) {
                float edgeCutoutRatio = vr->get_edge_scan_line_fix_range();
                float blurRadius = vr->get_foveated_periphery_blur();
                edgeCutoutRatio = 1.0f - 1.0f / (1.0f + edgeCutoutRatio);
                auto desc = s_CurrentEyeFrameBuffer.color.pTexture->GetDesc();
                D3D12_BOX srcBox = (nEye == EyeRight) ? CD3DX12_BOX(edgeCutoutRatio * desc.Width, 0, desc.Width, desc.Height)
                                                      : CD3DX12_BOX(0, 0, (1 - edgeCutoutRatio) * desc.Width, desc.Height);
                if (vr->mDebug1 || (edgeCutoutRatio <= 0 && blurRadius <= 0)) {
                    vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color);
                    vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.depth, vr->depthDesc[1]);
                }else if (edgeCutoutRatio > 0 && blurRadius <= 0) {
                    vr->d3d12Renderer->Crop(cmdList, eyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color, srcBox);
                    vr->d3d12Renderer->Crop(cmdList, eyeFrameBuffer.depth, vr->depthDesc[1], srcBox);
                } else if (edgeCutoutRatio > 0 && blurRadius > 0) {
                    vr->d3d12Renderer->Crop(cmdList, otherEyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color, srcBox);
                    vr->d3d12Renderer->Blur(cmdList, eyeFrameBuffer.color, otherEyeFrameBuffer.color, blurRadius);
                    vr->d3d12Renderer->Crop(cmdList, eyeFrameBuffer.depth, vr->depthDesc[1], srcBox);
                } else {
                    vr->d3d12Renderer->Blur(cmdList, eyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color, blurRadius);
                    vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.depth, vr->depthDesc[1]);
                }
                vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.depth, vr->foveatedDepthDesc, vp);

                if (vr->m_enable_ui_fix->value() && vr->multipassUIBufferDesc.pTexture) {
                    if (edgeCutoutRatio > 0) {
                        vr->d3d12Renderer->Crop(cmdList, vr->multipassUIBufferDesc, vr->uiBufferDesc[1], srcBox);
                    } else {
                        vr->d3d12Renderer->Blit(cmdList, vr->multipassUIBufferDesc, vr->uiBufferDesc[1]);
                    }
                    params.InUIColorAlpha = &vr->multipassUIBufferDesc;
                    params.IsHudlessColor = false;
                }
                TonemapParams params;
                params.fGamma = 1.10f;
                params.fLowerLimit = 0.024f;
                params.fUpperLimit = 0.982f;
                params.fConvertToLimit = 0.958f;
                vr->d3d12Renderer->Tonemap(cmdList, vr->multipassBackupDesc[nEye], vr->uiBufferDesc[0], params);
                vr->d3d12Renderer->FoveatedComposite(cmdList, eyeFrameBuffer.color, vr->multipassBackupDesc[nEye], vp, vr->get_foveated_composite_params());
            } else {
                vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.color, s_CurrentEyeFrameBuffer.color);
                if (vr->m_enable_ui_fix->value() && vr->multipassUIBufferDesc.pTexture) {
                    vr->d3d12Renderer->Blit(cmdList, vr->multipassUIBufferDesc, vr->uiBufferDesc[1]);
                    params.InUIColorAlpha = &vr->multipassUIBufferDesc;
                    params.IsHudlessColor = false;
                }
            }


            vr->d3d12Renderer->Clear(cmdList, eyeFrameBuffer.motionVectors, black);
            if (vr->motionVectorsDesc.pTexture && vr->motionVectorsCorrectedDesc.pTexture) {
                CorrectMotionVectorsParams mvparams;
                mvparams.InMotionVectors = &vr->motionVectorsDesc;
                mvparams.InDepth = &vr->foveatedDepthDesc;
                mvparams.CameraData = &vr->cameraDataForMV[nEye];
                mvparams.InMotionScale[0] = (float)vr->motionVectorsDesc.pTexture->GetDesc().Width;
                mvparams.InMotionScale[1] = (float)vr->motionVectorsDesc.pTexture->GetDesc().Height;
                mvparams.CorrectMVType = ExtractObjectMotion;
                vr->d3d12Renderer->CorrectMotionVectors(cmdList, vr->motionVectorsCorrectedDesc, mvparams);
                vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.motionVectors, vr->motionVectorsCorrectedDesc, vp);
            }

            // Sharpening
            if (vr->is_enable_sharpening() && vr->get_sharpness() > 0) {
                vr->d3d12Renderer->Sharpen(cmdList, otherEyeFrameBuffer.color, eyeFrameBuffer.color, vr->get_sharpness());
                vr->d3d12Renderer->Copy(cmdList, eyeFrameBuffer.color, otherEyeFrameBuffer.color);
            }
            if (vr->m_desktop_fix->value()) {
                vr->d3d12Renderer->Blit(cmdList, texDesc[texIndex], eyeFrameBuffer.color);
            }
            s_CurrentEyeFrameBuffer.color = eyeFrameBuffer.color;
            s_CurrentEyeFrameBuffer.depth = eyeFrameBuffer.depth;
            s_CurrentEyeFrameBuffer.motionVectors = eyeFrameBuffer.motionVectors;
            params.InEyeFrameBuffer = &s_CurrentEyeFrameBuffer;
            params.MotionVectorsType = ObjectOnly;
            params.isFoveated = true;
            auto foveatedVPOther = vr->get_runtime()->foveated_viewports[nEyeOther];
            D3D12_VIEWPORT vpOther;
            vpOther.TopLeftX = foveatedVPOther.TopLeftX * colorDesc.Width;
            vpOther.TopLeftY = foveatedVPOther.TopLeftY * colorDesc.Height;
            vpOther.Width = foveatedVPOther.Width * colorDesc.Width;
            vpOther.Height = foveatedVPOther.Height * colorDesc.Height;
            params.foveatedArea = RECT(vpOther.TopLeftX, vpOther.TopLeftY, vpOther.TopLeftX + vpOther.Width, vpOther.TopLeftY + vpOther.Height);
            EvaluateFrameWarp(params);
        }

        for (int i = 0; i < 2; i++) {
            if (vr->uiBufferDesc[i].pTexture) {
                D3D12_RESOURCE_BARRIER barriers1[] = {CD3DX12_RESOURCE_BARRIER::Transition(
                    vr->uiBufferDesc[i].pTexture, vr->uiBufferDesc[i].initialState, D3D12_RESOURCE_STATE_RENDER_TARGET)};
                FLOAT black[4] = {0, 0, 0, 0};
                cmdList->ResourceBarrier(_countof(barriers1), barriers1);

                cmdList->ClearRenderTargetView(vr->uiBufferDesc[i].renderTargetViewHandle, black, 0, NULL);

                D3D12_RESOURCE_BARRIER barriers2[] = {CD3DX12_RESOURCE_BARRIER::Transition(
                    vr->uiBufferDesc[i].pTexture, D3D12_RESOURCE_STATE_RENDER_TARGET, vr->uiBufferDesc[i].initialState)};
                cmdList->ResourceBarrier(_countof(barriers2), barriers2);
            }
        }
    } else {
        vr->d3d12Renderer->Blit(cmdList, eyeFrameBuffer.color, texDesc[texIndex]);
        for (int i = 0; i < 2; i++) {
            if (vr->uiBufferDesc[i].pTexture) {
                D3D12_RESOURCE_BARRIER barriers1[] = {CD3DX12_RESOURCE_BARRIER::Transition(
                    vr->uiBufferDesc[i].pTexture, vr->uiBufferDesc[i].initialState, D3D12_RESOURCE_STATE_RENDER_TARGET)};
                FLOAT black[4] = {0, 0, 0, 0};
                cmdList->ResourceBarrier(_countof(barriers1), barriers1);

                cmdList->ClearRenderTargetView(vr->uiBufferDesc[i].renderTargetViewHandle, black, 0, NULL);

                D3D12_RESOURCE_BARRIER barriers2[] = {CD3DX12_RESOURCE_BARRIER::Transition(
                    vr->uiBufferDesc[i].pTexture, D3D12_RESOURCE_STATE_RENDER_TARGET, vr->uiBufferDesc[i].initialState)};
                cmdList->ResourceBarrier(_countof(barriers2), barriers2);
            }
        }
    }

    vr->d3d12Renderer->EndCommandList(backbuffer_index);
    }
    }

    //#############################
    //#Frame Warp Module End
    //#############################

    //bool submitFrame = (vr->is_using_sf() || vr->is_using_any_afw());
    //if (!submitFrame) {
    //    hook->ignore_next_present();
    //    return vr::EVRCompositorError::VRCompositorError_None;
    //}

    auto eye_format = backbuffer->GetDesc().Format;

    if (runtime->is_openxr()) {
        if (eye_format != m_openxr.last_format) {
            spdlog::info("[VR] OpenXR format changed from {} to {}", m_openxr.last_format, eye_format);
            m_openxr.create_swapchains();
        }
    } else {
        if (eye_format != m_openvr.last_format) {
            spdlog::info("[VR] OpenVR format changed from {} to {}", m_openvr.last_format, eye_format);
            on_reset(vr);
            setup();
        }
    }

    // If m_frame_count is even, we're rendering the left eye.
    const bool pd_afw_ready = use_pd_afw && m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture != nullptr && m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture != nullptr;
    if (frame_count % 2 == vr->m_left_eye_interval) {
        // OpenXR texture
        if (runtime->is_openxr() && vr->m_openxr->ready()) {
            if (pd_afw_ready) {
                m_openxr.copy(0, m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture, nullptr, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
                m_openxr.copy(1, m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture, nullptr, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            } else {
                m_openxr.copy(0, eye_texture.Get(), nullptr, D3D12_RESOURCE_STATE_PRESENT);
            }
        }

        // OpenVR texture
        // Copy the back buffer to the left eye texture (m_left_eye_tex0 holds the intermediate frame).
        if (runtime->is_openvr()) {
            if (!pd_afw_ready) {
                m_openvr.copy_left(eye_texture.Get());
            }

            vr::D3D12TextureData_t left {
                m_openvr.get_left().texture.Get(),
                command_queue,
                0
            };
            
            vr::Texture_t left_eye{(void*)&left, vr::TextureType_DirectX12, vr::ColorSpace_Auto};

            auto e = vr::VRCompositor()->Submit(vr::Eye_Left, &left_eye, &vr->m_left_bounds);

            if (e != vr::VRCompositorError_None) {
                spdlog::error("[VR] VRCompositor failed to submit left eye: {}", (int)e);
                return e;
            }
            if (pd_afw_ready) {
                //auto& ctx = m_openvr.acquire_right();
                //if (params.OutEyeColor && vr->m_use_reprojection->value()) {
                //    ctx.commands.copy((ID3D12Resource*)params.OutEyeColor, ctx.texture.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                //}
                //ctx.commands.execute();

                vr::D3D12TextureData_t right{m_openvr.get_right().texture.Get(), command_queue, 0};

                vr::Texture_t right_eye{(void*)&right, vr::TextureType_DirectX12, vr::ColorSpace_Auto};

                auto e = vr::VRCompositor()->Submit(vr::Eye_Right, &right_eye, &vr->m_right_bounds);

                if (e != vr::VRCompositorError_None) {
                    spdlog::error("[VR] VRCompositor failed to submit right eye: {}", (int)e);
                    return e;
                } else {
                    vr->m_submitted = true;
                }

                ++m_openvr.texture_counter;
            }
        }
    } else {
        // OpenXR texture
        if (runtime->is_openxr() && vr->m_openxr->ready()) {
            if (pd_afw_ready) {
                m_openxr.copy(1, m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture, nullptr, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
                m_openxr.copy(0, m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture, nullptr, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            } else {
                m_openxr.copy(1, eye_texture.Get(), nullptr, D3D12_RESOURCE_STATE_PRESENT);
            }
        }

        // OpenVR texture
        // Copy the back buffer to the right eye texture.
        if (runtime->is_openvr()) {
            if (!pd_afw_ready) {
                m_openvr.copy_right(eye_texture.Get());
            }

            vr::D3D12TextureData_t right {
                m_openvr.get_right().texture.Get(),
                command_queue,
                0
            };

            vr::Texture_t right_eye{(void*)&right, vr::TextureType_DirectX12, vr::ColorSpace_Auto};

            auto e = vr::VRCompositor()->Submit(vr::Eye_Right, &right_eye, &vr->m_right_bounds);

            if (e != vr::VRCompositorError_None) {
                spdlog::error("[VR] VRCompositor failed to submit right eye: {}", (int)e);
                return e;
            } else {
                vr->m_submitted = true;
            }
            if (pd_afw_ready) {
                //auto& ctx = m_openvr.acquire_left();
                //if (params.OutEyeColor && vr->m_use_reprojection->value()) {
                //    ctx.commands.copy((ID3D12Resource*)params.OutEyeColor, ctx.texture.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                //}
                //ctx.commands.execute();

                vr::D3D12TextureData_t left{m_openvr.get_left().texture.Get(), command_queue, 0};

                vr::Texture_t left_eye{(void*)&left, vr::TextureType_DirectX12, vr::ColorSpace_Auto};

                auto e = vr::VRCompositor()->Submit(vr::Eye_Left, &left_eye, &vr->m_left_bounds);

                if (e != vr::VRCompositorError_None) {
                    spdlog::error("[VR] VRCompositor failed to submit left eye: {}", (int)e);
                    return e;
                }
            }
            ++m_openvr.texture_counter;
        }
    }

    vr::EVRCompositorError e = vr::EVRCompositorError::VRCompositorError_None;

    if (frame_count % 2 == vr->m_right_eye_interval || pd_afw_ready) {
        ////////////////////////////////////////////////////////////////////////////////
        // OpenXR start ////////////////////////////////////////////////////////////////
        ////////////////////////////////////////////////////////////////////////////////
        if (runtime->ready() && runtime->get_synchronize_stage() == VRRuntime::SynchronizeStage::VERY_LATE) {
            runtime->synchronize_frame();

            if (!runtime->got_first_poses) {
                runtime->update_poses();
            }
        }

        if (runtime->is_openxr() && vr->m_openxr->ready()) {
            if (runtime->get_synchronize_stage() == VRRuntime::SynchronizeStage::VERY_LATE || !vr->m_openxr->frame_began) {
                vr->m_openxr->begin_frame();
            }

            auto result = vr->m_openxr->end_frame();

            if (result == XR_ERROR_LAYER_INVALID) {
                spdlog::info("[VR] Attempting to correct invalid layer");

                m_openxr.wait_for_all_copies();

                spdlog::info("[VR] Calling xrEndFrame again");
                result = vr->m_openxr->end_frame();
            }

            vr->m_openxr->needs_pose_update = true;
            vr->m_submitted = result == XR_SUCCESS;
        }

        ////////////////////////////////////////////////////////////////////////////////
        // OpenVR start ////////////////////////////////////////////////////////////////
        ////////////////////////////////////////////////////////////////////////////////
        if (runtime->is_openvr()) {
            if (runtime->needs_pose_update) {
                vr->m_submitted = false;
                spdlog::info("[VR] Runtime needed pose update inside present (frame {})", vr->m_frame_count);
                return vr::VRCompositorError_None;
            }

            //++m_openvr.texture_counter;
        }

        // Allows the desktop window to be recorded.
        if (vr->m_desktop_fix->value() && frame_count % 2 == vr->m_right_eye_interval) {
            if (runtime->ready() && m_prev_backbuffer != backbuffer && m_prev_backbuffer != nullptr) {
                auto& copier = m_generic_copiers[frame_count % m_generic_copiers.size()];
                copier.wait(INFINITE);
                copier.copy(m_prev_backbuffer.Get(), backbuffer.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PRESENT);
                copier.execute();
            }
        }
    }

    m_prev_backbuffer = backbuffer;

    return e;
}

void D3D12Component::on_post_present(VR* vr) {
}

void D3D12Component::on_reset(VR* vr) {
    auto runtime = vr->get_runtime();

    for (auto& ctx : m_openvr.left_eye_tex) {
        ctx.reset();
    }

    for (auto& ctx : m_openvr.right_eye_tex) {
        ctx.reset();
    }

    for (auto& copier : m_generic_copiers) {
        copier.reset();
    }
    
    m_prev_backbuffer.Reset();
    m_backbuffer_copy.reset();
    m_converted_eye_tex.reset();
    m_afr_foveated.reset();
    if (vr) {
        std::scoped_lock _{vr->m_afr_fovea_mtx};
        vr->m_afr_fovea_backup[0].Reset();
        vr->m_afr_fovea_backup[1].Reset();
    }

    if (runtime->is_openxr() && runtime->loaded) {
        if (m_openxr.last_resolution[0] != vr->get_hmd_width() || m_openxr.last_resolution[1] != vr->get_hmd_height()) {
            m_openxr.create_swapchains();
        }

        // end the frame before something terrible happens
        //vr->m_openxr.synchronize_frame();
        //vr->m_openxr.begin_frame();
        //vr->m_openxr.end_frame();
    }

    m_openvr.texture_counter = 0;
}

void D3D12Component::setup() {

    if (VR::get()->is_hmd_active()) {
        spdlog::info("[VR] Setting up d3d12 textures...");
    }
    
    m_prev_backbuffer.Reset();

    auto& hook = g_framework->get_d3d12_hook();

    auto device = hook->get_device();
    auto swapchain = hook->get_swap_chain();

    ComPtr<ID3D12Resource> backbuffer{};
    ComPtr<ID3D12Resource> real_backbuffer{};

    const auto& vr = VR::get();

    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&real_backbuffer)))) {
        spdlog::error("[VR] Failed to get back buffer.");
        return;
    }

    if (backbuffer == nullptr) {
        backbuffer = real_backbuffer;
    }

    if (backbuffer == nullptr) {
        spdlog::error("[VR] Failed to get back buffer.");
        return;
    }

    auto backbuffer_desc = backbuffer->GetDesc();
    const auto real_backbuffer_desc = real_backbuffer->GetDesc();

    backbuffer_desc.Width = real_backbuffer_desc.Width;
    backbuffer_desc.Height = real_backbuffer_desc.Height;

    m_openvr.last_format = backbuffer_desc.Format;

    spdlog::info("[VR] D3D12 Backbuffer width: {}, height: {}, format: {}", backbuffer_desc.Width, backbuffer_desc.Height, backbuffer_desc.Format);
    spdlog::info("[VR] D3D12 Real Backbuffer width: {}, height: {}, format: {}", real_backbuffer_desc.Width, real_backbuffer_desc.Height, real_backbuffer_desc.Format);

    m_backbuffer_is_8bit = backbuffer_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || backbuffer_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM;

    auto backbuffer_srv_desc = backbuffer_desc;
    backbuffer_srv_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    backbuffer_srv_desc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    // Create copy of backbuffer to use as SRV to convert from HDR to 8bit
    if (!m_backbuffer_is_8bit) {
        ComPtr<ID3D12Resource> backbuffer_copy{};
        if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &backbuffer_srv_desc, D3D12_RESOURCE_STATE_PRESENT, nullptr,
                IID_PPV_ARGS(backbuffer_copy.GetAddressOf())))) {
            spdlog::error("[VR] Failed to create backbuffer copy.");
            return;
        }

        if (!m_backbuffer_copy.setup(device, backbuffer_copy.Get(), std::nullopt, std::nullopt)) {
            spdlog::error("[VR] Error setting up backbuffer copy texture RTV/SRV.");
        }
    }

    auto rt_desc = backbuffer_desc;

    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    rt_desc.Flags &= ~D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;

    switch (backbuffer_desc.Format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            break;

        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            rt_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            break;
        
        default:
            spdlog::error("[OpenVR] Possibly unsupported backbuffer format: {}", backbuffer_desc.Format);
            break;
    };

    //#############################
    //#Frame Warp Module Start
    //#############################
    static uint32_t lastSize[2]{0, 0};
    static DXGI_FORMAT lastFormat = DXGI_FORMAT_UNKNOWN;
    if (vr->is_using_any_afw() && vr->ensure_pd_afw_initialized() &&
        (lastSize[0] != vr->get_hmd_width() || lastSize[1] != vr->get_hmd_height() || lastFormat != rt_desc.Format)) {
        FrameWarpInitParams params = {vr->get_hmd_width(), vr->get_hmd_height(), rt_desc.Format};
        m_eyeFrameBuffers = InitFrameWarp(params);
        lastSize[0] = vr->get_hmd_width();
        lastSize[1] = vr->get_hmd_height();
        lastFormat = rt_desc.Format;
    }
    //#############################
    //#Frame Warp Module End
    //#############################

    // Create converted 8-bit eye texture for non-8-bit (e.g. 10-bit/HDR) backbuffers
    // when submitting directly to OpenXR/OpenVR in Raw AFR / Sequential modes.
    if (!m_backbuffer_is_8bit) {
        ComPtr<ID3D12Resource> eye_tex{};
        if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_PRESENT, nullptr,
                IID_PPV_ARGS(eye_tex.GetAddressOf())))) {
            spdlog::error("[VR] Failed to create converted eye texture.");
            return;
        }

        if (!m_converted_eye_tex.setup(device, eye_tex.Get(), std::nullopt, std::nullopt)) {
            spdlog::error("[VR] Error setting up converted eye texture RTV/SRV.");
        }
    }

    for (auto& ctx : m_openvr.left_eye_tex) {
        ComPtr<ID3D12Resource> left_eye_tex{};
        if (m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture != NULL) {
            left_eye_tex = m_eyeFrameBuffers.eyeFrameBuffers[0].color.pTexture;
        } else {
            if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &rt_desc,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(left_eye_tex.GetAddressOf())))) {
                spdlog::error("[VR] Failed to create left eye texture.");
                return;
            }
        }

        left_eye_tex->SetName(L"OpenVR Left Eye Texture");
        if (!ctx.setup(device, left_eye_tex.Get(), std::nullopt, std::nullopt)) {
            spdlog::error("[VR] Error setting up left eye texture RTV/SRV.");
        }
    }

    for (auto& ctx : m_openvr.right_eye_tex) {
        ComPtr<ID3D12Resource> right_eye_tex{};
        if (m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture != NULL) {
            right_eye_tex = m_eyeFrameBuffers.eyeFrameBuffers[1].color.pTexture;
        } else {
            if (FAILED(device->CreateCommittedResource(&heap_props, D3D12_HEAP_FLAG_NONE, &rt_desc,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(right_eye_tex.GetAddressOf())))) {
                spdlog::error("[VR] Failed to create right eye texture.");
                return;
            }
        }

        right_eye_tex->SetName(L"OpenVR Right Eye Texture");
        if (!ctx.setup(device, right_eye_tex.Get(), std::nullopt, std::nullopt)) {
            spdlog::error("[VR] Error setting up right eye texture RTV/SRV.");
        }
    }

    for (auto& copier : m_generic_copiers) {
        copier.setup();
    }

    setup_sprite_batch_pso(rt_desc.Format);

    m_backbuffer_size[0] = real_backbuffer_desc.Width;
    m_backbuffer_size[1] = real_backbuffer_desc.Height;

    spdlog::info("[VR] d3d12 textures have been setup");
    m_force_reset = false;
}

void D3D12Component::setup_sprite_batch_pso(DXGI_FORMAT output_format) {
    spdlog::info("[D3D12] Setting up sprite batch PSO");

    auto& hook = g_framework->get_d3d12_hook();

    auto device = hook->get_device();
    auto command_queue = hook->get_command_queue();
    auto swapchain = hook->get_swap_chain();

    DirectX::ResourceUploadBatch upload{ device };
    upload.Begin();

    DirectX::RenderTargetState output_state{output_format, DXGI_FORMAT_UNKNOWN};
    DirectX::SpriteBatchPipelineStateDescription pd{output_state};

    m_sprite_batch = std::make_unique<DirectX::DX12::SpriteBatch>(device, upload, pd);

    auto result = upload.End(command_queue);
    result.wait();

    spdlog::info("[D3D12] Sprite batch PSO setup complete");
}

void D3D12Component::render_srv_to_rtv(ID3D12GraphicsCommandList* command_list, const d3d12::TextureContext& src, const d3d12::TextureContext& dst, D3D12_RESOURCE_STATES src_state, D3D12_RESOURCE_STATES dst_state) {
    const auto dst_desc = dst.texture->GetDesc();
    const auto src_desc = src.texture->GetDesc();
    
    auto& batch = m_sprite_batch;

    D3D12_VIEWPORT viewport{};
    viewport.Width = (float)dst_desc.Width;
    viewport.Height = (float)dst_desc.Height;
    viewport.MinDepth = D3D12_MIN_DEPTH;
    viewport.MaxDepth = D3D12_MAX_DEPTH;
    
    batch->SetViewport(viewport);

    D3D12_RECT scissor_rect{};
    scissor_rect.left = 0;
    scissor_rect.top = 0;
    scissor_rect.right = (LONG)dst_desc.Width;
    scissor_rect.bottom = (LONG)dst_desc.Height;

    // Transition dst to D3D12_RESOURCE_STATE_RENDER_TARGET
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = dst.texture.Get();

    if (dst_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        barrier.Transition.StateBefore = src_state;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        command_list->ResourceBarrier(1, &barrier);
    }

    // Set RTV to backbuffer
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_heaps[] = { dst.get_rtv() };
    command_list->OMSetRenderTargets(1, rtv_heaps, FALSE, nullptr);

    // Setup viewport and scissor rects
    command_list->RSSetViewports(1, &viewport);
    command_list->RSSetScissorRects(1, &scissor_rect);

    batch->Begin(command_list, DirectX::DX12::SpriteSortMode::SpriteSortMode_Immediate);

    RECT dest_rect{ 0, 0, (LONG)dst_desc.Width, (LONG)dst_desc.Height };

    // Set descriptor heaps
    ID3D12DescriptorHeap* game_heaps[] = { src.srv_heap->Heap() };
    command_list->SetDescriptorHeaps(1, game_heaps);

    batch->Draw(src.get_srv_gpu(), 
        DirectX::XMUINT2{ (uint32_t)src_desc.Width, (uint32_t)src_desc.Height },
        dest_rect,
        DirectX::Colors::White);

    batch->End();

    // Transition dst to dst_state
    if (dst_state != D3D12_RESOURCE_STATE_RENDER_TARGET) {
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = dst_state;
        command_list->ResourceBarrier(1, &barrier);
    }
}

void D3D12Component::OpenXR::initialize(XrSessionCreateInfo& session_info) {
    std::scoped_lock _{this->mtx};

	auto& hook = g_framework->get_d3d12_hook();

    auto device = hook->get_device();
    auto command_queue = hook->get_command_queue();

    this->binding.device = device;
    this->binding.queue = command_queue;

    spdlog::info("[VR] Searching for xrGetD3D12GraphicsRequirementsKHR...");
    PFN_xrGetD3D12GraphicsRequirementsKHR fn = nullptr;
    xrGetInstanceProcAddr(VR::get()->m_openxr->instance, "xrGetD3D12GraphicsRequirementsKHR", (PFN_xrVoidFunction*)(&fn));

    XrGraphicsRequirementsD3D12KHR gr{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
    gr.adapterLuid = device->GetAdapterLuid();
    gr.minFeatureLevel = D3D_FEATURE_LEVEL_11_0;

    spdlog::info("[VR] Calling xrGetD3D12GraphicsRequirementsKHR");
    fn(VR::get()->m_openxr->instance, VR::get()->m_openxr->system, &gr);

    session_info.next = &this->binding;
}

std::optional<std::string> D3D12Component::OpenXR::create_swapchains() {
    std::scoped_lock _{this->mtx};

    spdlog::info("[VR] Creating OpenXR swapchains for D3D12");

    this->destroy_swapchains();
    
    auto& hook = g_framework->get_d3d12_hook();
    auto device = hook->get_device();
    auto swapchain = hook->get_swap_chain();

    ComPtr<ID3D12Resource> backbuffer{};

    // Get the existing backbuffer
    // so we can get the format and stuff.
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) {
        spdlog::error("[VR] Failed to get back buffer.");
        return "Failed to get back buffer.";
    }

    D3D12_HEAP_PROPERTIES heap_props{};
    heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap_props.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heap_props.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    auto backbuffer_desc = backbuffer->GetDesc();
    auto& vr = VR::get();
    auto& openxr = vr->m_openxr;

    this->contexts.clear();
    this->contexts.resize(openxr->views.size());

    this->last_format = backbuffer_desc.Format;

    DXGI_FORMAT swapchain_format{DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};

    switch (backbuffer_desc.Format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
            swapchain_format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            break;

        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
            swapchain_format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
            break;
        
        default:
            spdlog::error("[VR] Possibly unsupported backbuffer format: {}", backbuffer_desc.Format);
            break;
    };
    
    for (auto i = 0; i < openxr->views.size(); ++i) {
        spdlog::info("[VR] Creating swapchain for eye {}", i);
        spdlog::info("[VR] Width: {}", vr->get_hmd_width());
        spdlog::info("[VR] Height: {}", vr->get_hmd_height());

        backbuffer_desc.Width = vr->get_hmd_width();
        backbuffer_desc.Height = vr->get_hmd_height();

        if (swapchain_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            backbuffer_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        } else {
            backbuffer_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        spdlog::info("[VR] Format: {}", backbuffer_desc.Format);

        // Create the swapchain.
        XrSwapchainCreateInfo swapchain_create_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        swapchain_create_info.arraySize = 1;
        swapchain_create_info.format = swapchain_format;
        swapchain_create_info.width = backbuffer_desc.Width;
        swapchain_create_info.height = backbuffer_desc.Height;
        swapchain_create_info.mipCount = 1;
        swapchain_create_info.faceCount = 1;
        swapchain_create_info.sampleCount = backbuffer_desc.SampleDesc.Count;
        swapchain_create_info.usageFlags = XR_SWAPCHAIN_USAGE_MUTABLE_FORMAT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;

        runtimes::OpenXR::Swapchain swapchain{};
        swapchain.width = swapchain_create_info.width;
        swapchain.height = swapchain_create_info.height;

        if (xrCreateSwapchain(openxr->session, &swapchain_create_info, &swapchain.handle) != XR_SUCCESS) {
            spdlog::error("[VR] D3D12: Failed to create swapchain.");
            return "Failed to create swapchain.";
        }

        vr->m_openxr->swapchains.push_back(swapchain);

        uint32_t image_count{};
        auto result = xrEnumerateSwapchainImages(swapchain.handle, 0, &image_count, nullptr);

        if (result != XR_SUCCESS) {
            spdlog::error("[VR] Failed to enumerate swapchain images.");
            return "Failed to enumerate swapchain images.";
        }

        spdlog::info("[VR] Runtime wants {} images for swapchain {}", image_count, i);

        auto& ctx = this->contexts[i];

        ctx.textures.clear();
        ctx.textures.resize(image_count);
        ctx.texture_contexts.clear();
        ctx.texture_contexts.resize(image_count);

        for (uint32_t j = 0; j < image_count; ++j) {
            ctx.textures[j] = {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
            ctx.texture_contexts[j] = std::make_unique<d3d12::TextureContext>();
            ctx.texture_contexts[j]->commands.setup((std::wstring{L"OpenXR Commands "} + std::to_wstring(i) + L" " + std::to_wstring(j)).c_str());
        }

        result = xrEnumerateSwapchainImages(swapchain.handle, image_count, &image_count, (XrSwapchainImageBaseHeader*)&ctx.textures[0]);

        if (result != XR_SUCCESS) {
            spdlog::error("[VR] Failed to enumerate swapchain images after texture creation.");
            return "Failed to enumerate swapchain images after texture creation.";
        }
    }

    this->last_resolution = {vr->get_hmd_width(), vr->get_hmd_height()};

    return std::nullopt;
}

void D3D12Component::OpenXR::destroy_swapchains() {
    std::scoped_lock _{this->mtx};

	if (this->contexts.empty()) {
        return;
    }

    spdlog::info("[VR] Destroying swapchains.");

    for (auto i = 0; i < this->contexts.size(); ++i) {
        auto& ctx = this->contexts[i];
        ctx.texture_contexts.clear();

        auto result = xrDestroySwapchain(VR::get()->m_openxr->swapchains[i].handle);

        if (result != XR_SUCCESS) {
            spdlog::error("[VR] Failed to destroy swapchain {}.", i);
        } else {
            spdlog::info("[VR] Destroyed swapchain {}.", i);
        }

        ctx.textures.clear();
    }

    this->contexts.clear();
    VR::get()->m_openxr->swapchains.clear();
}

void D3D12Component::OpenXR::copy(
    uint32_t swapchain_idx, 
    ID3D12Resource* resource, 
    D3D12_BOX* src_box, 
    D3D12_RESOURCE_STATES src_state)
{

    std::scoped_lock _{this->mtx};

    auto& vr = VR::get();

    if (vr->m_openxr->frame_state.shouldRender != XR_TRUE) {
        return;
    }

    if (!vr->m_openxr->frame_began) {
        if (vr->m_openxr->get_synchronize_stage() != VRRuntime::SynchronizeStage::VERY_LATE) {
            spdlog::error("[VR] OpenXR: Frame not begun when trying to copy.");
            return;
        }
    }

    if (this->contexts[swapchain_idx].num_textures_acquired > 0) {
        spdlog::info("[VR] Already acquired textures for swapchain {}?", swapchain_idx);
    }

    const auto& swapchain = vr->m_openxr->swapchains[swapchain_idx];
    auto& ctx = this->contexts[swapchain_idx];

    XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};

    uint32_t texture_index{};
    auto result = xrAcquireSwapchainImage(swapchain.handle, &acquire_info, &texture_index);

    if (result == XR_ERROR_RUNTIME_FAILURE) {
        spdlog::error("[VR] xrAcquireSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
        spdlog::info("[VR] Attempting to correct...");

        for (auto& texture_ctx : ctx.texture_contexts) {
            texture_ctx->commands.reset();
        }

        texture_index = 0;
        result = xrAcquireSwapchainImage(swapchain.handle, &acquire_info, &texture_index);
    }


    if (result != XR_SUCCESS) {
        spdlog::error("[VR] xrAcquireSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
    } else {
        ctx.num_textures_acquired++;

        XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        //wait_info.timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::seconds(1)).count();
        wait_info.timeout = XR_INFINITE_DURATION;
        result = xrWaitSwapchainImage(swapchain.handle, &wait_info);

        if (result != XR_SUCCESS) {
            spdlog::error("[VR] xrWaitSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
        } else {
            auto& texture_ctx = ctx.texture_contexts[texture_index];
            texture_ctx->commands.wait(INFINITE);
            if (src_box != nullptr) {
                texture_ctx->commands.copy_region(
                    resource, 
                    ctx.textures[texture_index].texture, 
                    src_box, src_state, 
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            } else {
                texture_ctx->commands.copy(
                    resource, 
                    ctx.textures[texture_index].texture, 
                    src_state, 
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
            texture_ctx->commands.execute();

            XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            auto result = xrReleaseSwapchainImage(swapchain.handle, &release_info);

            // SteamVR shenanigans.
            if (result == XR_ERROR_RUNTIME_FAILURE) {
                spdlog::error("[VR] xrReleaseSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
                spdlog::info("[VR] Attempting to correct...");

                result = xrWaitSwapchainImage(swapchain.handle, &wait_info);

                if (result != XR_SUCCESS) {
                    spdlog::error("[VR] xrWaitSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
                }

                for (auto& texture_ctx : ctx.texture_contexts) {
                    texture_ctx->commands.wait(INFINITE);
                }

                result = xrReleaseSwapchainImage(swapchain.handle, &release_info);
            }

            if (result != XR_SUCCESS) {
                spdlog::error("[VR] xrReleaseSwapchainImage failed: {}", vr->m_openxr->get_result_string(result));
                return;
            }

            ctx.num_textures_acquired--;
        }
    }
}

namespace {
DXGI_FORMAT srv_format_for_resource(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R11G11B10_FLOAT: return DXGI_FORMAT_R11G11B10_FLOAT;
        default: return fmt;
    }
}

constexpr const char* kAfrFoveatedVS = R"(
struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    o.uv  = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";

constexpr const char* kAfrFoveatedPS = R"(
cbuffer Params : register(b0) {
    float4 vpRect;   // TopLeftX, TopLeftY, Width, Height (normalized 0..1)
    float4 fade;     // Left, Right, Top, Bottom
    float4 misc;     // roundedRadius, edgeCutout, blurRadius, eyeIdx
    float4 flags;    // hasFovea, hasUiFovea, texelW, texelH
};
Texture2D<float4> periphTex  : register(t0);
Texture2D<float4> foveaTex   : register(t1);
Texture2D<float4> uiFoveaTex : register(t2);
SamplerState linClamp : register(s0);

struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

float3 samplePeriph(float2 uv) {
    float cut = misc.y;
    float u = (misc.w > 0.5) ? lerp(cut, 1.0, uv.x) : lerp(0.0, 1.0 - cut, uv.x);
    float2 puv = float2(u, uv.y);
    float r = misc.z;
    if (r <= 0.001) {
        return periphTex.Sample(linClamp, puv).rgb;
    }
    float2 d = float2(flags.z, flags.w) * r;
    float3 sum = periphTex.Sample(linClamp, puv).rgb * 0.25;
    sum += periphTex.Sample(linClamp, puv + float2( d.x,  0.0)).rgb * 0.125;
    sum += periphTex.Sample(linClamp, puv + float2(-d.x,  0.0)).rgb * 0.125;
    sum += periphTex.Sample(linClamp, puv + float2( 0.0,  d.y)).rgb * 0.125;
    sum += periphTex.Sample(linClamp, puv + float2( 0.0, -d.y)).rgb * 0.125;
    sum += periphTex.Sample(linClamp, puv + float2( d.x,  d.y)).rgb * 0.0625;
    sum += periphTex.Sample(linClamp, puv + float2(-d.x,  d.y)).rgb * 0.0625;
    sum += periphTex.Sample(linClamp, puv + float2( d.x, -d.y)).rgb * 0.0625;
    sum += periphTex.Sample(linClamp, puv + float2(-d.x, -d.y)).rgb * 0.0625;
    return sum;
}

float4 main(PSIn i) : SV_Target {
    float3 color = samplePeriph(i.uv);
    if (flags.x > 0.5 && vpRect.z > 1e-4 && vpRect.w > 1e-4) {
        float2 fuv = (i.uv - vpRect.xy) / vpRect.zw;
        if (fuv.x >= 0.0 && fuv.x <= 1.0 && fuv.y >= 0.0 && fuv.y <= 1.0) {
            float3 fovea = foveaTex.Sample(linClamp, fuv).rgb;
            if (flags.y > 0.5) {
                float4 ui = uiFoveaTex.Sample(linClamp, fuv);
                if (ui.a > 1e-4) {
                    float3 u = saturate(ui.rgb / max(ui.a, 1e-4));
                    u = pow(saturate((u - 0.024) / (0.982 - 0.024)), 1.0 / 1.10) * 0.958;
                    fovea = u * ui.a + fovea * saturate(1.0 - ui.a);
                }
            }
            float2 p = fuv - 0.5;
            float r = clamp(misc.x * 0.5, 0.0, 0.49);
            float2 q = abs(p) - (0.5 - r);
            float distInside = -(length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r);
            float fEdge = max(max(fade.x, fade.y), max(fade.z, fade.w));
            float mask = (fEdge > 1e-4) ? smoothstep(0.0, fEdge, distInside) : step(0.0, distInside);
            color = lerp(color, fovea, mask);
        }
    }
    return float4(color, 1.0);
}
)";
} // namespace

bool D3D12Component::AfrFoveatedCompositor::ensure_pipeline(ID3D12Device* device) {
    if (this->pso != nullptr) {
        return true;
    }
    if (this->init_failed || device == nullptr) {
        return false;
    }
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    using D3DCompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = compiler ? reinterpret_cast<D3DCompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile) {
        spdlog::error("[VR] AfrFoveatedCompositor: failed to load D3DCompile from d3dcompiler_47.dll");
        this->init_failed = true;
        return false;
    }

    ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
    if (FAILED(compile(kAfrFoveatedVS, strlen(kAfrFoveatedVS), "AfrFovVS", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_blob, &err_blob))) {
        spdlog::error("[VR] AfrFoveatedCompositor VS compile error: {}", err_blob ? (const char*)err_blob->GetBufferPointer() : "unknown");
        this->init_failed = true;
        return false;
    }
    err_blob.Reset();
    if (FAILED(compile(kAfrFoveatedPS, strlen(kAfrFoveatedPS), "AfrFovPS", nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob, &err_blob))) {
        spdlog::error("[VR] AfrFoveatedCompositor PS compile error: {}", err_blob ? (const char*)err_blob->GetBufferPointer() : "unknown");
        this->init_failed = true;
        return false;
    }

    CD3DX12_DESCRIPTOR_RANGE srv_range{};
    srv_range.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 0);
    CD3DX12_ROOT_PARAMETER root_params[2]{};
    root_params[0].InitAsConstants(16, 0, 0, D3D12_SHADER_VISIBILITY_PIXEL);
    root_params[1].InitAsDescriptorTable(1, &srv_range, D3D12_SHADER_VISIBILITY_PIXEL);

    CD3DX12_STATIC_SAMPLER_DESC sampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    CD3DX12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Init(2, root_params, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    ComPtr<ID3DBlob> rs_blob;
    err_blob.Reset();
    if (FAILED(D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, &err_blob)) ||
        FAILED(device->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&this->root_sig)))) {
        spdlog::error("[VR] AfrFoveatedCompositor root signature failed");
        this->init_failed = true;
        return false;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = this->root_sig.Get();
    pso_desc.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
    pso_desc.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
    pso_desc.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.DepthStencilState.DepthEnable = FALSE;
    pso_desc.DepthStencilState.StencilEnable = FALSE;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;
    if (FAILED(device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&this->pso)))) {
        spdlog::error("[VR] AfrFoveatedCompositor PSO creation failed");
        this->init_failed = true;
        return false;
    }

    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{};
    srv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_hd.NumDescriptors = 3;
    srv_hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(device->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&this->srv_heap)))) {
        this->init_failed = true;
        return false;
    }
    this->srv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{};
    rtv_hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_hd.NumDescriptors = 2;
    if (FAILED(device->CreateDescriptorHeap(&rtv_hd, IID_PPV_ARGS(&this->rtv_heap)))) {
        this->init_failed = true;
        return false;
    }
    this->rtv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    if (!this->cmd.setup(L"AFR Foveated Compositor")) {
        this->init_failed = true;
        return false;
    }
    spdlog::info("[VR] AfrFoveatedCompositor pipeline initialized");
    return true;
}

ID3D12Resource* D3D12Component::AfrFoveatedCompositor::render(
    ID3D12Device* device,
    ID3D12Resource* backbuffer,
    ID3D12Resource* fovea_backup,
    ID3D12Resource* ui_fovea,
    uint32_t target_w,
    uint32_t target_h,
    int eye_idx,
    float vp_x, float vp_y, float vp_w, float vp_h,
    float fade_l, float fade_r, float fade_t, float fade_b,
    float rounded_radius,
    float edge_cutout,
    float blur_radius)
{
    if (!device || !backbuffer || target_w == 0 || target_h == 0) {
        return nullptr;
    }
    if (!ensure_pipeline(device)) {
        return nullptr;
    }

    this->cmd.wait(INFINITE);

    const auto bb_desc = backbuffer->GetDesc();
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    if (!this->periph_copy || this->periph_w != bb_desc.Width || this->periph_h != bb_desc.Height || this->periph_fmt != bb_desc.Format) {
        this->periph_copy.Reset();
        D3D12_RESOURCE_DESC pd = bb_desc;
        pd.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &pd,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&this->periph_copy)))) {
            return nullptr;
        }
        this->periph_copy->SetName(L"AFR Foveated Periphery Copy");
        this->periph_w = static_cast<uint32_t>(bb_desc.Width);
        this->periph_h = bb_desc.Height;
        this->periph_fmt = bb_desc.Format;
    }

    if (!this->output || this->out_w != target_w || this->out_h != target_h) {
        this->output.Reset();
        D3D12_RESOURCE_DESC od{};
        od.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        od.Width = target_w;
        od.Height = target_h;
        od.DepthOrArraySize = 1;
        od.MipLevels = 1;
        od.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        od.SampleDesc.Count = 1;
        od.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &od,
                D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&this->output)))) {
            return nullptr;
        }
        this->output->SetName(L"AFR Foveated Composite Output");
        this->out_w = target_w;
        this->out_h = target_h;
        device->CreateRenderTargetView(this->output.Get(), nullptr, this->rtv_heap->GetCPUDescriptorHandleForHeapStart());
    }

    auto create_srv = [&](UINT slot, ID3D12Resource* res) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = srv_format_for_resource(res->GetDesc().Format);
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        auto cpu = this->srv_heap->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += static_cast<SIZE_T>(slot) * this->srv_inc;
        device->CreateShaderResourceView(res, &sd, cpu);
    };

    create_srv(0, this->periph_copy.Get());
    create_srv(1, fovea_backup ? fovea_backup : this->periph_copy.Get());
    create_srv(2, ui_fovea ? ui_fovea : this->periph_copy.Get());

    auto* cl = this->cmd.cmd_list.Get();
    this->cmd.copy(backbuffer, this->periph_copy.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    auto to_rt = CD3DX12_RESOURCE_BARRIER::Transition(this->output.Get(), D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl->ResourceBarrier(1, &to_rt);

    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = this->rtv_heap->GetCPUDescriptorHandleForHeapStart();
    cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(target_w), static_cast<float>(target_h), 0.0f, 1.0f};
    D3D12_RECT scissor{0, 0, static_cast<LONG>(target_w), static_cast<LONG>(target_h)};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &scissor);

    ID3D12DescriptorHeap* heaps[] = {this->srv_heap.Get()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootSignature(this->root_sig.Get());
    cl->SetPipelineState(this->pso.Get());
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const float constants[16] = {
        vp_x, vp_y, vp_w, vp_h,
        fade_l, fade_r, fade_t, fade_b,
        rounded_radius, edge_cutout, blur_radius, static_cast<float>(eye_idx),
        fovea_backup ? 1.0f : 0.0f,
        (fovea_backup && ui_fovea) ? 1.0f : 0.0f,
        this->periph_w > 0 ? (1.0f / static_cast<float>(this->periph_w)) : 0.0f,
        this->periph_h > 0 ? (1.0f / static_cast<float>(this->periph_h)) : 0.0f,
    };
    cl->SetGraphicsRoot32BitConstants(0, 16, constants, 0);
    cl->SetGraphicsRootDescriptorTable(1, this->srv_heap->GetGPUDescriptorHandleForHeapStart());
    cl->DrawInstanced(3, 1, 0, 0);

    auto to_present = CD3DX12_RESOURCE_BARRIER::Transition(this->output.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    cl->ResourceBarrier(1, &to_present);

    if (ui_fovea && (ui_fovea->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0) {
        auto ui_rtv = this->rtv_heap->GetCPUDescriptorHandleForHeapStart();
        ui_rtv.ptr += this->rtv_inc;
        device->CreateRenderTargetView(ui_fovea, nullptr, ui_rtv);
        auto ui_to_rt = CD3DX12_RESOURCE_BARRIER::Transition(ui_fovea, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        cl->ResourceBarrier(1, &ui_to_rt);
        const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        cl->ClearRenderTargetView(ui_rtv, black, 0, nullptr);
        auto ui_to_srv = CD3DX12_RESOURCE_BARRIER::Transition(ui_fovea, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cl->ResourceBarrier(1, &ui_to_srv);
    }

    this->cmd.has_commands = true;
    this->cmd.execute();
    return this->output.Get();
}

void D3D12Component::AfrFoveatedCompositor::reset() {
    this->cmd.reset();
    this->periph_copy.Reset();
    this->output.Reset();
    this->periph_w = 0;
    this->periph_h = 0;
    this->periph_fmt = DXGI_FORMAT_UNKNOWN;
    this->out_w = 0;
    this->out_h = 0;
    if (this->pso != nullptr) {
        this->cmd.setup(L"AFR Foveated Compositor");
    }
}
} // namespace vrmod
