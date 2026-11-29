#pragma once
#include "../vcam/Lut.h"

#include <wincodec.h>

// Centre-cropped NV12 frames prepared off the camera thread.
class BackgroundImage
{
public:
    bool Load(const std::wstring& path, UINT width, UINT height, YuvFormat format);
    void Apply(BYTE* y, LONG yPitch, BYTE* uv, LONG uvPitch,
               const uint8_t* alpha, UINT aw, UINT ah) const;
private:
    UINT m_width = 0, m_height = 0;
    UINT m_cacheWidth = 0, m_cacheHeight = 0;
    std::vector<std::vector<BYTE>> m_frames;
    std::vector<ULONGLONG> m_frameEnds;
    std::vector<UINT> m_columns;
    ULONGLONG m_start = 0;
    bool AddFrame(IWICImagingFactory* factory, IWICBitmapSource* frame, YuvFormat format);
    bool LoadGif(IWICImagingFactory* factory, IWICBitmapDecoder* decoder, UINT count, YuvFormat format);
};
