#pragma once

#include <functional>

#include "macky/d3d9_types.hpp"

#include <memory>
#include <vector>

namespace macky {

class MetalBackend;

class IDirect3DTexture9 {
public:
    IDirect3DTexture9(UINT width, UINT height, DWORD format, MetalBackend* backend);
    ~IDirect3DTexture9();

    HRESULT LockRect(UINT level, D3DLOCKED_RECT* locked_rect, const void* rect, DWORD flags);
    HRESULT UnlockRect(UINT level);
    UINT Width() const { return width_; }
    UINT Height() const { return height_; }
    uint64_t NativeHandle() const { return native_handle_; }
    void Release() { delete this; }

private:
    UINT width_ = 0;
    UINT height_ = 0;
    DWORD format_ = 0;
    MetalBackend* backend_ = nullptr;
    uint64_t native_handle_ = 0;
    std::vector<uint8_t> staging_pixels_;
};

class IDirect3DVertexBuffer9 {
public:
    explicit IDirect3DVertexBuffer9(UINT length);
    HRESULT Lock(UINT offset_to_lock, UINT size_to_lock, void** ppb_data, DWORD flags);
    HRESULT Unlock();
    const std::vector<uint8_t>& Data() const { return data_; }
    void Release() { delete this; }

private:
    std::vector<uint8_t> data_;
};

class IDirect3DIndexBuffer9 {
public:
    explicit IDirect3DIndexBuffer9(UINT length, DWORD format);
    HRESULT Lock(UINT offset_to_lock, UINT size_to_lock, void** ppb_data, DWORD flags);
    HRESULT Unlock();
    const std::vector<uint8_t>& Data() const { return data_; }
    DWORD Format() const { return format_; }
    void Release() { delete this; }

private:
    std::vector<uint8_t> data_;
    DWORD format_ = 0;
};

/**
 * Minimal Direct3D 9 device shim backed directly by Metal (one-layer translation).
 */
class IDirect3DDevice9 {
public:
    explicit IDirect3DDevice9(std::unique_ptr<MetalBackend> backend);
    ~IDirect3DDevice9();

    HRESULT Clear(DWORD count, const void* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil);
    HRESULT BeginScene();
    HRESULT EndScene();
    HRESULT Present(const void* source_rect, const void* dest_rect, void* dest_window_override, const void* dirty_region);

    HRESULT SetFVF(DWORD fvf);
    HRESULT SetViewport(const D3DVIEWPORT9* viewport);
    HRESULT CreateVertexBuffer(UINT length, DWORD usage, DWORD fvf, DWORD pool, IDirect3DVertexBuffer9** pp_vertex_buffer, void* shared_handle);
    HRESULT CreateIndexBuffer(UINT length, DWORD usage, DWORD format, DWORD pool, IDirect3DIndexBuffer9** pp_index_buffer, void* shared_handle);
    HRESULT CreateTexture(UINT width, UINT height, UINT levels, DWORD usage, DWORD format, DWORD pool, IDirect3DTexture9** pp_texture, void* shared_handle);
    HRESULT SetStreamSource(UINT stream_number, IDirect3DVertexBuffer9* stream_data, UINT offset_in_bytes, UINT stride);
    HRESULT SetIndices(IDirect3DIndexBuffer9* index_data);
    HRESULT SetTexture(DWORD stage, IDirect3DTexture9* texture);
    HRESULT SetVertexShaderConstantF(UINT start_register, const float* constant_data, UINT vector4f_count);
    HRESULT SetPixelShaderConstantF(UINT start_register, const float* constant_data, UINT vector4f_count);
    HRESULT DrawPrimitiveUP(D3DPRIMITIVETYPE primitive_type, UINT primitive_count, const void* vertex_stream_zero_data, UINT vertex_stream_zero_stride);
    HRESULT DrawIndexedPrimitive(D3DPRIMITIVETYPE primitive_type, int32_t base_vertex_index, UINT min_vertex_index, UINT num_vertices, UINT start_index, UINT prim_count);

    HRESULT GetDeviceCaps(D3DCAPS9* caps);
    UINT GetAvailableTextureMem();
    void Release();

private:
    std::unique_ptr<MetalBackend> backend_;
    DWORD current_fvf_ = 0;
    bool in_scene_ = false;
    IDirect3DVertexBuffer9* current_vb_ = nullptr;
    UINT current_vb_offset_ = 0;
    UINT current_vb_stride_ = 0;
    IDirect3DIndexBuffer9* current_ib_ = nullptr;
    IDirect3DTexture9* current_textures_[8]{};
    float vs_constants_[256][4]{};
    float ps_constants_[256][4]{};
};

/**
 * Minimal Direct3D 9 root interface reporting a high-end D3D9 GPU profile backed by Metal.
 */
class IDirect3D9 {
public:
    IDirect3D9() = default;
    ~IDirect3D9() = default;

    HRESULT GetAdapterIdentifier(UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER9* identifier);
    HRESULT GetDeviceCaps(UINT adapter, D3DDEVTYPE device_type, D3DCAPS9* caps);
    HRESULT CreateDevice(
        UINT adapter,
        D3DDEVTYPE device_type,
        void* focus_window,
        DWORD behavior_flags,
        D3DPRESENT_PARAMETERS* presentation_params,
        IDirect3DDevice9** returned_device_interface);

    void Release();
};

/**
 * Entry point equivalent to d3d9.dll!Direct3DCreate9.
 */
IDirect3D9* Direct3DCreate9(UINT sdk_version);

/**
 * Progress of the pipeline prepare step (MetalBackend::PreparePipelines), which runs inside
 * IDirect3D9::CreateDevice before the first frame. Set it before CreateDevice; it is called on the
 * calling thread, only when the step is slow, with a final (total, total). Without one the progress
 * goes to stderr. The device does not exist yet, so a game can show it only in the window title / log.
 */
void SetPipelinePrepareProgress(std::function<void(uint32_t done, uint32_t total)> fn);

} // namespace macky
