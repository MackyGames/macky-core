#include "macky/d3d9.hpp"
#include "macky/render_core.hpp"
#include "macky/win32_registry.hpp"

#include <cstring>
#include <vector>

namespace macky {

static std::function<void(uint32_t, uint32_t)> g_pipeline_progress;

namespace {

struct MetalVertex {
    float x, y, z, w;
    float r, g, b, a;
    float u, v;
};

struct D3DVertexXYZDiffuse {
    float x, y, z;
    D3DCOLOR color;
};

struct D3DVertexXYZDiffuseTex1 {
    float x, y, z;
    D3DCOLOR color;
    float u, v;
};

void UnpackD3DColor(D3DCOLOR color, float& r, float& g, float& b, float& a) {
    a = static_cast<float>((color >> 24) & 0xFFu) / 255.0f;
    r = static_cast<float>((color >> 16) & 0xFFu) / 255.0f;
    g = static_cast<float>((color >> 8) & 0xFFu) / 255.0f;
    b = static_cast<float>(color & 0xFFu) / 255.0f;
}

void FillHighEndCaps(D3DCAPS9* caps, D3DDEVTYPE device_type, UINT adapter) {
    std::memset(caps, 0, sizeof(D3DCAPS9));
    caps->DeviceType = device_type;
    caps->AdapterOrdinal = adapter;
    caps->MaxTextureWidth = 4096;
    caps->MaxTextureHeight = 4096;
    caps->MaxVertexBlendMatrices = 4;
    // Shader Model 3.0 (vs_3_0 / ps_3_0)
    caps->VertexShaderVersion = 0xFFFE0300u;
    caps->MaxVertexShaderConst = 256;
    caps->PixelShaderVersion = 0xFFFF0300u;
    caps->MaxPixelShaderValue = 65504.0f;
}

} // namespace

IDirect3DTexture9::IDirect3DTexture9(UINT width, UINT height, DWORD format, MetalBackend* backend)
    : width_(width), height_(height), format_(format), backend_(backend), staging_pixels_(width * height * 4, 0) {
    if (backend_) {
        native_handle_ = backend_->CreateTexture2D(width, height);
    }
}

IDirect3DTexture9::~IDirect3DTexture9() {
    if (backend_ && native_handle_ != 0) {
        backend_->DestroyTexture2D(native_handle_);
        native_handle_ = 0;
    }
}

HRESULT IDirect3DTexture9::LockRect(UINT level, D3DLOCKED_RECT* locked_rect, const void* /*rect*/, DWORD /*flags*/) {
    if (level != 0 || !locked_rect || staging_pixels_.empty()) {
        return D3DERR_INVALIDCALL;
    }
    locked_rect->Pitch = static_cast<int32_t>(width_ * 4);
    locked_rect->pBits = staging_pixels_.data();
    return D3D_OK;
}

HRESULT IDirect3DTexture9::UnlockRect(UINT level) {
    if (level != 0) {
        return D3DERR_INVALIDCALL;
    }
    if (backend_ && native_handle_ != 0) {
        backend_->UpdateTexture2D(native_handle_, width_, height_, staging_pixels_.data(), width_ * 4);
    }
    return D3D_OK;
}

IDirect3DVertexBuffer9::IDirect3DVertexBuffer9(UINT length) : data_(length, 0) {}

HRESULT IDirect3DVertexBuffer9::Lock(UINT offset_to_lock, UINT /*size_to_lock*/, void** ppb_data, DWORD /*flags*/) {
    if (!ppb_data || offset_to_lock >= data_.size()) {
        return D3DERR_INVALIDCALL;
    }
    *ppb_data = data_.data() + offset_to_lock;
    return D3D_OK;
}

HRESULT IDirect3DVertexBuffer9::Unlock() {
    return D3D_OK;
}

IDirect3DIndexBuffer9::IDirect3DIndexBuffer9(UINT length, DWORD format)
    : data_(length, 0), format_(format) {}

HRESULT IDirect3DIndexBuffer9::Lock(UINT offset_to_lock, UINT /*size_to_lock*/, void** ppb_data, DWORD /*flags*/) {
    if (!ppb_data || offset_to_lock >= data_.size()) {
        return D3DERR_INVALIDCALL;
    }
    *ppb_data = data_.data() + offset_to_lock;
    return D3D_OK;
}

HRESULT IDirect3DIndexBuffer9::Unlock() {
    return D3D_OK;
}

IDirect3DDevice9::IDirect3DDevice9(std::unique_ptr<MetalBackend> backend)
    : backend_(std::move(backend)) {}

IDirect3DDevice9::~IDirect3DDevice9() = default;

HRESULT IDirect3DDevice9::Clear(DWORD /*count*/, const void* /*rects*/, DWORD flags, D3DCOLOR color, float /*z*/, DWORD /*stencil*/) {
    if (!backend_) {
        return D3DERR_INVALIDCALL;
    }
    if (flags & D3DCLEAR_TARGET) {
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
        UnpackD3DColor(color, r, g, b, a);
        backend_->BeginFrame(r, g, b, a);
    }
    return D3D_OK;
}

HRESULT IDirect3DDevice9::BeginScene() {
    if (in_scene_) {
        return D3DERR_INVALIDCALL;
    }
    in_scene_ = true;
    return D3D_OK;
}

HRESULT IDirect3DDevice9::EndScene() {
    if (!in_scene_) {
        return D3DERR_INVALIDCALL;
    }
    in_scene_ = false;
    return D3D_OK;
}

HRESULT IDirect3DDevice9::Present(const void* /*source_rect*/, const void* /*dest_rect*/, void* /*dest_window_override*/, const void* /*dirty_region*/) {
    if (!backend_) {
        return D3DERR_INVALIDCALL;
    }
    backend_->EndFrameAndPresent();
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetFVF(DWORD fvf) {
    current_fvf_ = fvf;
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetViewport(const D3DVIEWPORT9* /*viewport*/) {
    return D3D_OK;
}

HRESULT IDirect3DDevice9::CreateVertexBuffer(UINT length, DWORD /*usage*/, DWORD /*fvf*/, DWORD /*pool*/, IDirect3DVertexBuffer9** pp_vertex_buffer, void* /*shared_handle*/) {
    if (!pp_vertex_buffer || length == 0) {
        return D3DERR_INVALIDCALL;
    }
    *pp_vertex_buffer = new IDirect3DVertexBuffer9(length);
    return D3D_OK;
}

HRESULT IDirect3DDevice9::CreateIndexBuffer(UINT length, DWORD /*usage*/, DWORD format, DWORD /*pool*/, IDirect3DIndexBuffer9** pp_index_buffer, void* /*shared_handle*/) {
    if (!pp_index_buffer || length == 0) {
        return D3DERR_INVALIDCALL;
    }
    *pp_index_buffer = new IDirect3DIndexBuffer9(length, format);
    return D3D_OK;
}

HRESULT IDirect3DDevice9::CreateTexture(UINT width, UINT height, UINT /*levels*/, DWORD /*usage*/, DWORD format, DWORD /*pool*/, IDirect3DTexture9** pp_texture, void* /*shared_handle*/) {
    if (!pp_texture || width == 0 || height == 0) {
        return D3DERR_INVALIDCALL;
    }
    *pp_texture = new IDirect3DTexture9(width, height, format, backend_.get());
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetStreamSource(UINT stream_number, IDirect3DVertexBuffer9* stream_data, UINT offset_in_bytes, UINT stride) {
    if (stream_number != 0) {
        return D3DERR_INVALIDCALL;
    }
    current_vb_ = stream_data;
    current_vb_offset_ = offset_in_bytes;
    current_vb_stride_ = stride;
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetIndices(IDirect3DIndexBuffer9* index_data) {
    current_ib_ = index_data;
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetTexture(DWORD stage, IDirect3DTexture9* texture) {
    if (stage >= 8 || !backend_) {
        return D3DERR_INVALIDCALL;
    }
    current_textures_[stage] = texture;
    backend_->BindTexture2D(stage, texture ? texture->NativeHandle() : 0);
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetVertexShaderConstantF(UINT start_register, const float* constant_data, UINT vector4f_count) {
    if (!constant_data || start_register + vector4f_count > 256) {
        return D3DERR_INVALIDCALL;
    }
    std::memcpy(&vs_constants_[start_register][0], constant_data, vector4f_count * 4 * sizeof(float));
    return D3D_OK;
}

HRESULT IDirect3DDevice9::SetPixelShaderConstantF(UINT start_register, const float* constant_data, UINT vector4f_count) {
    if (!constant_data || start_register + vector4f_count > 256) {
        return D3DERR_INVALIDCALL;
    }
    std::memcpy(&ps_constants_[start_register][0], constant_data, vector4f_count * 4 * sizeof(float));
    return D3D_OK;
}

HRESULT IDirect3DDevice9::DrawIndexedPrimitive(
    D3DPRIMITIVETYPE primitive_type,
    int32_t base_vertex_index,
    UINT /*min_vertex_index*/,
    UINT /*num_vertices*/,
    UINT start_index,
    UINT prim_count) {
    if (!backend_ || !current_vb_ || !current_ib_ || primitive_type != D3DPRIMITIVETYPE::TRIANGLELIST || prim_count == 0) {
        return D3DERR_INVALIDCALL;
    }
    if (current_fvf_ != (D3DFVF_XYZ | D3DFVF_DIFFUSE) || current_vb_stride_ < sizeof(D3DVertexXYZDiffuse)) {
        return D3DERR_INVALIDCALL;
    }

    const uint32_t index_count = prim_count * 3;
    const auto* indices = reinterpret_cast<const uint16_t*>(current_ib_->Data().data()) + start_index;
    const uint8_t* vb_base = current_vb_->Data().data() + current_vb_offset_;

    std::vector<MetalVertex> vertices(index_count);
    for (uint32_t i = 0; i < index_count; ++i) {
        const uint32_t v_idx = static_cast<uint32_t>(static_cast<int32_t>(indices[i]) + base_vertex_index);
        const auto* v = reinterpret_cast<const D3DVertexXYZDiffuse*>(vb_base + v_idx * current_vb_stride_);
        vertices[i].x = v->x;
        vertices[i].y = v->y;
        vertices[i].z = v->z;
        vertices[i].w = 1.0f;
        UnpackD3DColor(v->color, vertices[i].r, vertices[i].g, vertices[i].b, vertices[i].a);
    }

    backend_->DrawVertices(vertices.data(), vertices.size() * sizeof(MetalVertex), index_count);
    return D3D_OK;
}

HRESULT IDirect3DDevice9::DrawPrimitiveUP(
    D3DPRIMITIVETYPE primitive_type,
    UINT primitive_count,
    const void* vertex_stream_zero_data,
    UINT vertex_stream_zero_stride) {
    if (!backend_ || !vertex_stream_zero_data || primitive_count == 0) {
        return D3DERR_INVALIDCALL;
    }
    if (primitive_type != D3DPRIMITIVETYPE::TRIANGLELIST) {
        return D3DERR_INVALIDCALL;
    }

    const bool has_tex = (current_fvf_ == (D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1));
    const bool no_tex = (current_fvf_ == (D3DFVF_XYZ | D3DFVF_DIFFUSE));
    if ((!has_tex && !no_tex) ||
        (no_tex && vertex_stream_zero_stride < sizeof(D3DVertexXYZDiffuse)) ||
        (has_tex && vertex_stream_zero_stride < sizeof(D3DVertexXYZDiffuseTex1))) {
        return D3DERR_INVALIDCALL;
    }

    const uint32_t vertex_count = primitive_count * 3;
    std::vector<MetalVertex> vertices(vertex_count);
    const auto* src_bytes = static_cast<const uint8_t*>(vertex_stream_zero_data);

    for (uint32_t i = 0; i < vertex_count; ++i) {
        if (has_tex) {
            const auto* v = reinterpret_cast<const D3DVertexXYZDiffuseTex1*>(src_bytes + i * vertex_stream_zero_stride);
            vertices[i].x = v->x;
            vertices[i].y = v->y;
            vertices[i].z = v->z;
            vertices[i].w = 1.0f;
            UnpackD3DColor(v->color, vertices[i].r, vertices[i].g, vertices[i].b, vertices[i].a);
            vertices[i].u = v->u;
            vertices[i].v = v->v;
        } else {
            const auto* v = reinterpret_cast<const D3DVertexXYZDiffuse*>(src_bytes + i * vertex_stream_zero_stride);
            vertices[i].x = v->x;
            vertices[i].y = v->y;
            vertices[i].z = v->z;
            vertices[i].w = 1.0f;
            UnpackD3DColor(v->color, vertices[i].r, vertices[i].g, vertices[i].b, vertices[i].a);
            vertices[i].u = 0.0f;
            vertices[i].v = 0.0f;
        }
    }

    backend_->DrawVertices(vertices.data(), vertices.size() * sizeof(MetalVertex), vertex_count);
    return D3D_OK;
}

HRESULT IDirect3DDevice9::GetDeviceCaps(D3DCAPS9* caps) {
    if (!caps) {
        return D3DERR_INVALIDCALL;
    }
    FillHighEndCaps(caps, D3DDEVTYPE::HAL, D3DADAPTER_DEFAULT);
    return D3D_OK;
}

UINT IDirect3DDevice9::GetAvailableTextureMem() {
    if (!backend_) {
        return 2048u * 1024u * 1024u;
    }
    return static_cast<UINT>(backend_->RecommendedVramBytes());
}

void IDirect3DDevice9::Release() {
    delete this;
}

HRESULT IDirect3D9::GetAdapterIdentifier(UINT adapter, DWORD /*flags*/, D3DADAPTER_IDENTIFIER9* identifier) {
    if (adapter != D3DADAPTER_DEFAULT || !identifier) {
        return D3DERR_INVALIDCALL;
    }
    std::memset(identifier, 0, sizeof(D3DADAPTER_IDENTIFIER9));
    // The Mac's GPU as it is (HostGpuAdapterIdentity): the same name, vendor, device, driver and
    // GUID as DirectDraw, DxDiag, DXGI and the registry's display class key. Driver is the 32-bit
    // UMD the registry lists for WOW64 (kUmdPathWow). DeviceIdentifier equals DxDiag
    // szDeviceIdentifier: The Sims 2 parses that string with IIDFromString and compares it with
    // this field to find the adapter's DxDiag entry (video memory).
    const GpuAdapterIdentity& gpu = HostGpuAdapterIdentity();
    std::strncpy(identifier->Driver, UmdFileName(kUmdPathWow).c_str(), sizeof(identifier->Driver) - 1);
    std::strncpy(identifier->Description, gpu.name.c_str(), sizeof(identifier->Description) - 1);
    std::strncpy(identifier->DeviceName, kAdapterDeviceName, sizeof(identifier->DeviceName) - 1);
    identifier->DriverVersion = AdapterDriverVersionQuad();
    identifier->VendorId = gpu.vendor_id;
    identifier->DeviceId = gpu.device_id;
    identifier->SubSysId = gpu.subsys_id;
    identifier->Revision = gpu.revision;
    std::memcpy(identifier->DeviceIdentifier, kAdapterDeviceIdentifier, sizeof(kAdapterDeviceIdentifier));
    return D3D_OK;
}

HRESULT IDirect3D9::GetDeviceCaps(UINT adapter, D3DDEVTYPE device_type, D3DCAPS9* caps) {
    if (adapter != D3DADAPTER_DEFAULT || !caps) {
        return D3DERR_INVALIDCALL;
    }
    FillHighEndCaps(caps, device_type, adapter);
    return D3D_OK;
}

HRESULT IDirect3D9::CreateDevice(
    UINT adapter,
    D3DDEVTYPE /*device_type*/,
    void* focus_window,
    DWORD /*behavior_flags*/,
    D3DPRESENT_PARAMETERS* presentation_params,
    IDirect3DDevice9** returned_device_interface) {
    if (adapter != D3DADAPTER_DEFAULT || !presentation_params || !returned_device_interface) {
        return D3DERR_INVALIDCALL;
    }

    auto* sdl_window = static_cast<SDL_Window*>(
        presentation_params->hDeviceWindow ? presentation_params->hDeviceWindow : focus_window);
    const uint32_t width = presentation_params->BackBufferWidth > 0 ? presentation_params->BackBufferWidth : 1280;
    const uint32_t height = presentation_params->BackBufferHeight > 0 ? presentation_params->BackBufferHeight : 720;

    auto backend = std::make_unique<MetalBackend>();
    if (g_pipeline_progress) backend->SetPrepareProgressCallback(g_pipeline_progress);
    if (!backend->Initialize(sdl_window, width, height, MACKY_METALLIB_PATH)) {
        return E_FAIL;
    }

    *returned_device_interface = new IDirect3DDevice9(std::move(backend));
    return D3D_OK;
}

void IDirect3D9::Release() {
    delete this;
}

void SetPipelinePrepareProgress(std::function<void(uint32_t, uint32_t)> fn) { g_pipeline_progress = std::move(fn); }

IDirect3D9* Direct3DCreate9(UINT sdk_version) {
    if (sdk_version != D3D_SDK_VERSION) {
        return nullptr;
    }
    return new IDirect3D9();
}

} // namespace macky
