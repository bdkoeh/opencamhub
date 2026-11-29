#include "BackgroundImage.h"
#include <algorithm>
#include <cmath>
#include <wincodec.h>
#include <wrl/client.h>
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::ComPtr;

bool BackgroundImage::Load(const std::wstring& path, UINT w, UINT h, YuvFormat format)
{
    if (!w || !h || (w | h) & 1 || (uint64_t)w * h > UINT_MAX / 3) return false;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    GUID container;
    UINT count;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetContainerFormat(&container)) || FAILED(decoder->GetFrameCount(&count)) || !count) return false;

    BackgroundImage prepared;
    prepared.m_width = prepared.m_cacheWidth = w;
    prepared.m_height = prepared.m_cacheHeight = h;
    if (container == GUID_ContainerFormatGif)
    {
        if (!prepared.LoadGif(factory.Get(), decoder.Get(), count, format)) return false;
    }
    else if (FAILED(decoder->GetFrame(0, &frame)) || !prepared.AddFrame(factory.Get(), frame.Get(), format))
        return false;
    prepared.m_columns.resize(w);
    for (UINT x = 0; x < w; ++x)
        prepared.m_columns[x] = (UINT)((uint64_t)x * prepared.m_cacheWidth / w);
    prepared.m_start = GetTickCount64();
    *this = std::move(prepared);
    return true;
}

namespace
{
    UINT Metadata(IWICMetadataQueryReader* reader, LPCWSTR key, UINT fallback = 0)
    {
        PROPVARIANT value = {};
        if (reader && SUCCEEDED(reader->GetMetadataByName(key, &value)))
        {
            if (value.vt == VT_UI2) fallback = value.uiVal;
            if (value.vt == VT_UI1) fallback = value.bVal;
            if (value.vt == VT_BOOL) fallback = value.boolVal != VARIANT_FALSE;
        }
        PropVariantClear(&value);
        return fallback;
    }
}

bool BackgroundImage::LoadGif(IWICImagingFactory* factory, IWICBitmapDecoder* decoder, UINT count, YuvFormat format)
{
    ComPtr<IWICMetadataQueryReader> global;
    if (FAILED(decoder->GetMetadataQueryReader(&global))) return false;
    UINT sw = Metadata(global.Get(), L"/logscrdesc/Width"), sh = Metadata(global.Get(), L"/logscrdesc/Height");
    if (!sw || !sh || (uint64_t)sw * sh > 16 * 1024 * 1024 || count > 4096) return false;

    // Limit the NV12 animation cache to 96 MiB. Keep small GIFs at their native detail.
    if (count > 1)
    {
        double budget = 96.0 * 1024 * 1024 / (1.5 * count * m_width * m_height);
        double scale = std::min({1.0, std::sqrt(budget),
                                 std::min((double)sw / m_width, (double)sh / m_height)});
        m_cacheWidth = std::max(2u, (UINT)(m_width * scale) & ~1u);
        m_cacheHeight = std::max(2u, (UINT)(m_height * scale) & ~1u);
    }

    WICColor background = 0;
    ComPtr<IWICPalette> palette;
    if (SUCCEEDED(factory->CreatePalette(&palette)) && SUCCEEDED(decoder->CopyPalette(palette.Get())))
    {
        WICColor colors[256];
        UINT actual = 0, index = Metadata(global.Get(), L"/logscrdesc/BackgroundColorIndex");
        if (SUCCEEDED(palette->GetColors(256, colors, &actual)) && index < actual) background = colors[index];
    }
    std::vector<WICColor> canvas((size_t)sw * sh), patch, previous;
    ULONGLONG end = 0;
    for (UINT i = 0; i < count; ++i)
    {
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICMetadataQueryReader> meta;
        UINT fw, fh;
        if (FAILED(decoder->GetFrame(i, &frame)) || FAILED(frame->GetMetadataQueryReader(&meta)) ||
            FAILED(frame->GetSize(&fw, &fh))) return false;
        UINT x = Metadata(meta.Get(), L"/imgdesc/Left"), y = Metadata(meta.Get(), L"/imgdesc/Top");
        if (!fw || !fh || x > sw || y > sh || fw > sw - x || fh > sh - y) return false;
        UINT disposal = Metadata(meta.Get(), L"/grctlext/Disposal");
        WICColor clear = Metadata(meta.Get(), L"/grctlext/TransparencyFlag") ? 0 : background;
        if (!i) std::fill(canvas.begin(), canvas.end(), clear);
        if (disposal == 3) previous = canvas;

        ComPtr<IWICBitmapSource> bgra;
        patch.resize((size_t)fw * fh);
        if (FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra)) ||
            FAILED(bgra->CopyPixels(nullptr, fw * 4, (UINT)patch.size() * 4, (BYTE*)patch.data()))) return false;
        for (UINT row = 0; row < fh; ++row)
            for (UINT col = 0; col < fw; ++col)
            {
                WICColor color = patch[(size_t)row * fw + col];
                if (color >> 24) canvas[(size_t)(row + y) * sw + x + col] = color;
            }
        ComPtr<IWICBitmap> composite;
        if (FAILED(factory->CreateBitmapFromMemory(sw, sh, GUID_WICPixelFormat32bppBGR, sw * 4,
                (UINT)canvas.size() * 4, (BYTE*)canvas.data(), &composite)) ||
            !AddFrame(factory, composite.Get(), format)) return false;
        UINT delay = Metadata(meta.Get(), L"/grctlext/Delay");
        end += delay ? delay * 10 : 100;
        m_frameEnds.push_back(end);
        if (disposal == 2)
            for (UINT row = 0; row < fh; ++row)
                std::fill_n(canvas.begin() + (size_t)(row + y) * sw + x, fw, clear);
        if (disposal == 3) canvas.swap(previous);
    }
    return true;
}

bool BackgroundImage::AddFrame(IWICImagingFactory* factory, IWICBitmapSource* frame, YuvFormat format)
{
    UINT sw, sh, w = m_cacheWidth, h = m_cacheHeight;
    if (FAILED(frame->GetSize(&sw, &sh)) || !sw || !sh || sw > INT_MAX || sh > INT_MAX) return false;
    UINT cw = sw, ch = sh;
    if ((uint64_t)sw * h > (uint64_t)sh * w)
        cw = std::max(1u, (UINT)((uint64_t)sh * w / h));
    else
        ch = std::max(1u, (UINT)((uint64_t)sw * h / w));
    WICRect crop{ (INT)((sw - cw) / 2), (INT)((sh - ch) / 2), (INT)cw, (INT)ch };
    ComPtr<IWICBitmapClipper> clip;
    ComPtr<IWICBitmapScaler> scaler;
    ComPtr<IWICFormatConverter> rgb;
    if (FAILED(factory->CreateBitmapClipper(&clip)) || FAILED(clip->Initialize(frame, &crop)) ||
        FAILED(factory->CreateBitmapScaler(&scaler)) ||
        FAILED(scaler->Initialize(clip.Get(), w, h, WICBitmapInterpolationModeFant)) ||
        FAILED(factory->CreateFormatConverter(&rgb)) ||
        FAILED(rgb->Initialize(scaler.Get(), GUID_WICPixelFormat24bppRGB, WICBitmapDitherTypeNone,
                               nullptr, 0, WICBitmapPaletteTypeCustom))) return false;

    std::vector<BYTE> pixels((size_t)w * h * 3);
    if (FAILED(rgb->CopyPixels(nullptr, w * 3, (UINT)pixels.size(), pixels.data()))) return false;
    auto& pixelsNV12 = m_frames.emplace_back((size_t)w * h * 3 / 2);
    const float kr = format.bt709 ? .2126f : .299f, kb = format.bt709 ? .0722f : .114f;
    const float ys = format.fullRange ? 1.f : 219.f / 255, cs = format.fullRange ? 1.f : 224.f / 255;
    auto byte = [](float v) { return (BYTE)std::clamp((int)(v + .5f), 0, 255); };
    for (UINT y = 0; y < h; y += 2)
        for (UINT x = 0; x < w; x += 2)
        {
            float cb = 0, cr = 0;
            for (UINT j = 0; j < 2; j++)
                for (UINT i = 0; i < 2; i++)
                {
                    size_t k = (size_t)(y + j) * w + x + i;
                    const BYTE* p = &pixels[3 * k];
                    float luma = kr * p[0] + (1 - kr - kb) * p[1] + kb * p[2];
                    pixelsNV12[k] = byte((format.fullRange ? 0 : 16) + ys * luma);
                    cb += p[2] - luma;
                    cr += p[0] - luma;
                }
            size_t k = (size_t)w * h + (size_t)(y / 2) * w + x;
            pixelsNV12[k] = byte(128 + cs * cb / (8 * (1 - kb)));
            pixelsNV12[k + 1] = byte(128 + cs * cr / (8 * (1 - kr)));
        }
    return true;
}

void BackgroundImage::Apply(BYTE* y, LONG yPitch, BYTE* uv, LONG uvPitch,
                            const uint8_t* alpha, UINT aw, UINT ah) const
{
    if (!alpha || !aw || !ah || m_frames.empty()) return;
    size_t index = 0;
    if (m_frames.size() > 1)
    {
        ULONGLONG t = (GetTickCount64() - m_start) % m_frameEnds.back();
        index = std::upper_bound(m_frameEnds.begin(), m_frameEnds.end(), t) - m_frameEnds.begin();
    }
    const BYTE* pixels = m_frames[index].data();
    const float sx = (float)aw / m_width, sy = (float)ah / m_height;
    auto blend = [](BYTE src, BYTE bg, int a) { return (BYTE)((src * a + bg * (255 - a) + 127) / 255); };
    ParallelFor(m_height / 2, [&](int block) {
        BYTE* chroma = uv + (ptrdiff_t)block * uvPitch;
        const BYTE* bgChroma = pixels + (size_t)m_cacheWidth * (m_cacheHeight + (UINT)((uint64_t)block * m_cacheHeight / m_height));
        thread_local std::vector<int> weights;
        weights.assign(m_width / 2, 0);
        for (int j = 0; j < 2; j++)
        {
            UINT row = block * 2 + j;
            float ty = std::clamp((row + .5f) * sy - .5f, 0.f, (float)(ah - 1));
            UINT y0 = (UINT)ty;
            const BYTE* top = alpha + (size_t)y0 * aw;
            const BYTE* bottom = y0 + 1 < ah ? top + aw : top;
            BYTE* dst = y + (ptrdiff_t)row * yPitch;
            const BYTE* bg = pixels + (size_t)((uint64_t)row * m_cacheHeight / m_height) * m_cacheWidth;
            for (UINT x = 0; x < m_width; x++)
            {
                float tx = std::clamp((x + .5f) * sx - .5f, 0.f, (float)(aw - 1));
                UINT left = (UINT)tx, right = std::min(left + 1, aw - 1);
                float a0 = top[left] + (top[right] - top[left]) * (tx - left);
                float a1 = bottom[left] + (bottom[right] - bottom[left]) * (tx - left);
                int a = (int)(a0 + (a1 - a0) * (ty - y0) + .5f);
                dst[x] = blend(dst[x], bg[m_columns[x]], a);
                weights[x / 2] += a;
            }
        }
        for (UINT x = 0; x < m_width; x += 2)
        {
            int a = (weights[x / 2] + 2) / 4;
            UINT cx = m_columns[x] & ~1u;
            chroma[x] = blend(chroma[x], bgChroma[cx], a);
            chroma[x + 1] = blend(chroma[x + 1], bgChroma[cx + 1], a);
        }
    });
}
