#include <SDL2/SDL.h>

#include "macky/d3d9.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>

struct TexturedVertex {
    float x, y, z;
    macky::D3DCOLOR color;
    float u, v;
};

int main(int argc, char** argv) {
    bool smoke_test = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--smoke-test") == 0) {
            smoke_test = true;
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << "\n";
        return 1;
    }

    constexpr int kWidth = 800;
    constexpr int kHeight = 600;
    SDL_Window* window = SDL_CreateWindow(
        "MackyCore — D3D9 Texturas sobre Metal",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        kWidth,
        kHeight,
        SDL_WINDOW_METAL | SDL_WINDOW_ALLOW_HIGHDPI);

    if (!window) {
        std::cerr << "SDL_CreateWindow failed: " << SDL_GetError() << "\n";
        SDL_Quit();
        return 1;
    }

    macky::IDirect3D9* d3d = macky::Direct3DCreate9(macky::D3D_SDK_VERSION);
    if (!d3d) {
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    macky::D3DADAPTER_IDENTIFIER9 adapter_id{};
    d3d->GetAdapterIdentifier(macky::D3DADAPTER_DEFAULT, 0, &adapter_id);
    std::cout << "Adapter: " << adapter_id.Description
              << " (VendorId=0x" << std::hex << adapter_id.VendorId
              << ", DeviceId=0x" << adapter_id.DeviceId << std::dec << ")\n";

    macky::D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth = kWidth;
    pp.BackBufferHeight = kHeight;
    pp.Windowed = 1;
    pp.hDeviceWindow = window;

    macky::IDirect3DDevice9* device = nullptr;
    if (d3d->CreateDevice(macky::D3DADAPTER_DEFAULT, macky::D3DDEVTYPE::HAL, window, 0, &pp, &device) != macky::D3D_OK) {
        d3d->Release();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    // Create a 64x64 procedural checkerboard D3D9 texture backed by MTLTexture
    macky::IDirect3DTexture9* texture = nullptr;
    if (device->CreateTexture(64, 64, 1, 0, macky::D3DFMT_A8R8G8B8, 0, &texture, nullptr) == macky::D3D_OK && texture) {
        macky::D3DLOCKED_RECT lr{};
        if (texture->LockRect(0, &lr, nullptr, 0) == macky::D3D_OK) {
            auto* pixels = static_cast<uint8_t*>(lr.pBits);
            for (int y = 0; y < 64; ++y) {
                for (int x = 0; x < 64; ++x) {
                    const bool dark = (((x / 8) + (y / 8)) % 2) == 0;
                    uint8_t* px = pixels + y * lr.Pitch + x * 4;
                    px[0] = dark ? 40 : 230;  // B
                    px[1] = dark ? 90 : 240;  // G
                    px[2] = dark ? 180 : 255; // R
                    px[3] = 255;              // A
                }
            }
            texture->UnlockRect(0);
        }
    }

    const TexturedVertex quad[6] = {
        {-0.55f,  0.55f, 0.0f, macky::D3DCOLOR_XRGB(255, 255, 255), 0.0f, 0.0f},
        { 0.55f,  0.55f, 0.0f, macky::D3DCOLOR_XRGB(255, 180, 180), 1.0f, 0.0f},
        { 0.55f, -0.55f, 0.0f, macky::D3DCOLOR_XRGB(180, 255, 180), 1.0f, 1.0f},
        {-0.55f,  0.55f, 0.0f, macky::D3DCOLOR_XRGB(255, 255, 255), 0.0f, 0.0f},
        { 0.55f, -0.55f, 0.0f, macky::D3DCOLOR_XRGB(180, 255, 180), 1.0f, 1.0f},
        {-0.55f, -0.55f, 0.0f, macky::D3DCOLOR_XRGB(180, 200, 255), 0.0f, 1.0f},
    };

    bool running = true;
    int frames = 0;
    while (running) {
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_QUIT ||
                (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_ESCAPE)) {
                running = false;
            }
        }

        device->Clear(0, nullptr, macky::D3DCLEAR_TARGET, macky::D3DCOLOR_XRGB(20, 24, 32), 1.0f, 0);
        device->BeginScene();
        device->SetTexture(0, texture);
        device->SetFVF(macky::D3DFVF_XYZ | macky::D3DFVF_DIFFUSE | macky::D3DFVF_TEX1);
        device->DrawPrimitiveUP(macky::D3DPRIMITIVETYPE::TRIANGLELIST, 2, quad, sizeof(TexturedVertex));
        device->EndScene();
        device->Present(nullptr, nullptr, nullptr, nullptr);

        ++frames;
        if (smoke_test && frames >= 3) {
            running = false;
        }
    }

    if (texture) texture->Release();
    device->Release();
    d3d->Release();
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
