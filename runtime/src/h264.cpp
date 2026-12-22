#include "h264.h"
#include <algorithm>
#include <cstring>

#ifndef __APPLE__
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wmcodecdsp.h>
#include <cstdio>
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "wmcodecdspuuid.lib")

template <class T> struct Ref { T* p = nullptr; Ref() = default; Ref(const Ref&) = delete; ~Ref() { if (p) p->Release(); } T** put() { if (p) p->Release(); p = nullptr; return &p; } T* operator->() { return p; } explicit operator bool() const { return p; } };
struct H264Decoder::State {
    Ref<IMFTransform> t; int w = 0, h = 0, stride = 0, lines = 0, x = 0, y = 0; bool started = false; char err[96];
    const char* bad(const char* what, HRESULT r) { snprintf(err, sizeof err, "%s failed (%08lX)", what, r); return err; }
    const char* output_type() {
        Ref<IMFMediaType> m; for (DWORD i = 0;; i++) { HRESULT r = t->GetOutputAvailableType(0, i, m.put()); if (FAILED(r)) return bad("choosing the picture format", r); GUID g; if (SUCCEEDED(m->GetGUID(MF_MT_SUBTYPE, &g)) && g == MFVideoFormat_NV12) break; }
        if (HRESULT r = t->SetOutputType(0, m.p, 0); FAILED(r)) return bad("setting the picture format", r);
        UINT32 cw = 0, ch = 0; MFGetAttributeSize(m.p, MF_MT_FRAME_SIZE, &cw, &ch); stride = (int)MFGetAttributeUINT32(m.p, MF_MT_DEFAULT_STRIDE, cw); lines = (int)ch; w = (int)cw; h = (int)ch; x = y = 0;
        MFVideoArea a; UINT32 n = 0; if (SUCCEEDED(m->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&a, sizeof a, &n)) && n == sizeof a) { x = a.OffsetX.value; y = a.OffsetY.value; w = a.Area.cx; h = a.Area.cy; } return nullptr;
    }
    const char* pull(const std::function<void(Picture&&)>& out) {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si{}; t->GetOutputStreamInfo(0, &si); Ref<IMFSample> own; Ref<IMFMediaBuffer> buf; MFT_OUTPUT_DATA_BUFFER d{}; DWORD st = 0;
            if (!(si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) { MFCreateSample(own.put()); MFCreateMemoryBuffer(std::max<DWORD>(si.cbSize, 1920 * 1088 * 3 / 2), buf.put()); own->AddBuffer(buf.p); d.pSample = own.p; }
            HRESULT r = t->ProcessOutput(0, 1, &d, &st); if (d.pEvents) d.pEvents->Release();
            if (r == MF_E_TRANSFORM_NEED_MORE_INPUT) return nullptr; if (r == MF_E_TRANSFORM_STREAM_CHANGE) { if (auto e = output_type()) return e; continue; } if (FAILED(r)) return bad("decoding", r);
            LONGLONG tm = 0; d.pSample->GetSampleTime(&tm); Ref<IMFMediaBuffer> b; d.pSample->ConvertToContiguousBuffer(b.put()); BYTE* p; DWORD len; if (FAILED(b->Lock(&p, nullptr, &len))) return "cannot read a decoded picture";
            Picture pic; pic.width = w; pic.height = h; pic.tag = (uint64_t)(tm / 10000); pic.y.resize((size_t)w * h); pic.uv.resize((size_t)((w + 1) / 2) * 2 * ((h + 1) / 2)); bool ok = len >= (DWORD)(stride * lines * 3 / 2);
            if (ok) { for (int i = 0; i < h; i++) memcpy(&pic.y[(size_t)i * w], p + (size_t)(y + i) * stride + x, w); int cw = (w + 1) / 2 * 2; for (int i = 0; i < (h + 1) / 2; i++) memcpy(&pic.uv[(size_t)i * cw], p + (size_t)stride * lines + (size_t)(y / 2 + i) * stride + x / 2 * 2, cw); }
            b->Unlock(); if (!(si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {} else d.pSample->Release(); if (!ok) return "decoded picture is too small"; out(std::move(pic));
        }
    }
};
H264Decoder::H264Decoder() : s_(new State) {}
H264Decoder::~H264Decoder() = default;

const char* H264Decoder::open() {
    State& s = *s_; CoInitializeEx(nullptr, COINIT_MULTITHREADED); static const HRESULT mf = MFStartup(MF_VERSION, MFSTARTUP_LITE); if (FAILED(mf)) return s.bad("starting Media Foundation", mf);
    HRESULT r = CoCreateInstance(CLSID_CMSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(s.t.put())); if (FAILED(r)) return s.bad("creating the Windows H.264 decoder", r); // missing on "N" editions without the Media Feature Pack
    { Ref<IMFAttributes> a; if (SUCCEEDED(s.t->GetAttributes(a.put()))) a->SetUINT32(MF_LOW_LATENCY, TRUE); } // otherwise it works on some 36 pictures at once and the first comes out more than a second late
    Ref<IMFMediaType> m; MFCreateMediaType(m.put()); m->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); m->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264); m->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive); // the size comes from the stream
    r = s.t->SetInputType(0, m.p, 0); if (FAILED(r)) return s.bad("setting the video format", r); return s.output_type();
}
const char* H264Decoder::decode(const uint8_t* d, size_t n, uint64_t tag, const std::function<void(Picture&&)>& out) {
    State& s = *s_; if (!s.t) return "decoder is not open"; if (!s.started) { s.t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0); s.t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0); s.started = true; }
    Ref<IMFMediaBuffer> b; Ref<IMFSample> smp; BYTE* p; MFCreateMemoryBuffer((DWORD)n, b.put()); b->Lock(&p, nullptr, nullptr); memcpy(p, d, n); b->Unlock(); b->SetCurrentLength((DWORD)n); MFCreateSample(smp.put()); smp->AddBuffer(b.p); smp->SetSampleTime((LONGLONG)tag * 10000);
    for (;;) { HRESULT r = s.t->ProcessInput(0, smp.p, 0); if (r == MF_E_NOTACCEPTING) { if (auto e = s.pull(out)) return e; continue; } if (FAILED(r)) return s.bad("feeding the decoder", r); break; }
    return s.pull(out);
}
const char* H264Decoder::finish(const std::function<void(Picture&&)>& out) {
    State& s = *s_; if (!s.t || !s.started) return nullptr; s.t->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0); s.t->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0); auto e = s.pull(out); s.t->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0); s.started = false; return e;
}

#endif

size_t picture_bytes(const Picture& p, PicFormat f) { size_t n = (size_t)p.width * p.height; return f == PicFormat::yuv420 ? n + 2 * (size_t)((p.width + 1) / 2) * ((p.height + 1) / 2) : f == PicFormat::uyvy ? n * 2 : n * 4; }
void picture_convert(const Picture& p, PicFormat f, bool hd, uint8_t alpha, uint8_t* out) {
    const int w = p.width, h = p.height, cw = (w + 1) / 2, ch = (h + 1) / 2; const uint8_t* uv = p.uv.data();
    if (f == PicFormat::yuv420) { memcpy(out, p.y.data(), (size_t)w * h); uint8_t *u = out + (size_t)w * h, *v = u + (size_t)cw * ch; for (int i = 0; i < cw * ch; i++) { u[i] = uv[2 * i]; v[i] = uv[2 * i + 1]; } return; }
    // Chroma samples sit on the left pixel of a pair and between two lines (the H.264 default), so they are interpolated accordingly.
    std::vector<float> line((size_t)cw * 2 + 2); const float kr = hd ? 1.5748f : 1.402f, kgu = hd ? 0.1873f : 0.344136f, kgv = hd ? 0.4681f : 0.714136f, kb = hd ? 1.8556f : 1.772f, ys = 255.0f / 219, cs = 255.0f / 224;
    for (int yy = 0; yy < h; yy++) {
        int c0 = yy / 2, c1 = std::clamp(c0 + (yy & 1 ? 1 : -1), 0, ch - 1); const uint8_t *a = uv + (size_t)c0 * cw * 2, *b = uv + (size_t)c1 * cw * 2, *y = &p.y[(size_t)yy * w];
        for (int i = 0; i < cw * 2; i++) line[i] = 0.75f * a[i] + 0.25f * b[i]; line[cw * 2] = line[cw * 2 - 2]; line[cw * 2 + 1] = line[cw * 2 - 1];
        if (f == PicFormat::uyvy) { uint8_t* o = out + (size_t)yy * w * 2; for (int i = 0; i + 1 < w; i += 2) { o[2 * i] = (uint8_t)(line[i] + 0.5f); o[2 * i + 1] = y[i]; o[2 * i + 2] = (uint8_t)(line[i + 1] + 0.5f); o[2 * i + 3] = y[i + 1]; } continue; }
        uint8_t* o = out + (size_t)yy * w * 4; int r0 = f == PicFormat::argb ? 1 : 0, a0 = f == PicFormat::argb ? 0 : 3;
        for (int i = 0; i < w; i++) {
            int c = i & ~1; float u = line[c], v = line[c + 1]; if (i & 1) { u = 0.5f * (u + line[c + 2]); v = 0.5f * (v + line[c + 3]); }
            float l = (y[i] - 16.0f) * ys + 0.5f, cu = (u - 128) * cs, cv = (v - 128) * cs; auto clip = [](float q) { return (uint8_t)std::clamp(q, 0.0f, 255.0f); };
            o[i * 4 + r0] = clip(l + kr * cv); o[i * 4 + r0 + 1] = clip(l - kgu * cu - kgv * cv); o[i * 4 + r0 + 2] = clip(l + kb * cu); o[i * 4 + a0] = alpha;
        }
    }
}
