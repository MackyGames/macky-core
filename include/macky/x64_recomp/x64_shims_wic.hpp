#pragma once

// Windows Imaging Component for PE32+ guests: CLSID_WICImagingFactory (1 and 2) served through com::Registry, with the part
// of the object model a texture loader uses: IWICStream over guest memory, IWICBitmapDecoder and its frames (PNG, JPEG, BMP,
// GIF, TIFF, decoded by ImageIO), IWICFormatConverter, IWICBitmapScaler (nearest neighbour and Fant) and IWICPixelFormatInfo.
//
// AoMRT_s.exe (image loader 0x1410d06b0): CreateStream, IWICStream::InitializeFromMemory, CreateDecoderFromStream, GetFrame,
// GetSize, GetPixelFormat, then CopyPixels straight, through a converter, or through a scaler when a side exceeds 2048.
// Without the factory every non-DDS image (the News picture is a PNG) fails with E_NOINTERFACE.
//
// Pixels are the ones stored in the file: straight (not premultiplied) alpha and no colour management, like WIC's codecs.
// Slots with no implementation answer E_NOTIMPL and say so once on stderr.

#include "macky/x64_recomp/x64_shims_com.hpp"

namespace macky {

void RegisterX64WicShims(com::Registry& reg);

} // namespace macky
