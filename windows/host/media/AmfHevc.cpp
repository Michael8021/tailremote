#include "AmfHevc.h"
#include "EncoderSelection.h"
#include <d3d10.h>
#include <d3d11.h>
#include <dxgi.h>
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>
#include <components/ColorSpace.h>
#include <components/VideoEncoderHEVC.h>
#include <core/Factory.h>

namespace tv {
namespace {

bool check(AMF_RESULT rc, const char* op, std::string* err) {
    if (rc == AMF_OK) return true;
    if (err) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "AMF %s (%d)", op, static_cast<int>(rc));
        *err = buf;
    }
    return false;
}

amf::AMFFactory* factory() {
    static amf::AMFFactory* const instance = []() -> amf::AMFFactory* {
        // Stays loaded: the driver keeps threads and state behind it.
        HMODULE dll = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return nullptr;
        const auto version = reinterpret_cast<AMFQueryVersion_Fn>(GetProcAddress(dll, AMF_QUERY_VERSION_FUNCTION_NAME));
        const auto init = reinterpret_cast<AMFInit_Fn>(GetProcAddress(dll, AMF_INIT_FUNCTION_NAME));
        amf_uint64 runtime = 0;
        amf::AMFFactory* out = nullptr;
        if (!version || !init || version(&runtime) != AMF_OK) return nullptr;
        // An older driver refuses a newer version number; everything used here is older than both.
        return init(std::min<amf_uint64>(runtime, AMF_FULL_VERSION), &out) == AMF_OK ? out : nullptr;
    }();
    return instance;
}

} // namespace

struct AmfHevc::State {
    amf::AMFContextPtr context;
    amf::AMFComponentPtr encoder;
    std::vector<amf::AMFSurfacePtr> surfaces;
    amf::AMFSurface* current = nullptr;
    int width = 0;
    int height = 0;
    bool hdr = false;
    bool blockingQuery = false;
    int bitrate = 0;
    Output output;
    Failure failure;

    std::mutex mutex;
    std::condition_variable work;
    int inFlight = 0;
    bool stopping = false;
    std::thread thread;

    void deliver();
};

bool AmfHevc::available() { return factory() != nullptr; }

AmfHevc::AmfHevc() : s_(std::make_unique<State>()) {}

AmfHevc::~AmfHevc() {
    {
        std::lock_guard lk(s_->mutex);
        s_->stopping = true;
    }
    s_->work.notify_all();
    if (s_->thread.joinable()) s_->thread.join();
    s_->surfaces.clear();
    if (s_->encoder) s_->encoder->Terminate();
    s_->encoder = nullptr;
    if (s_->context) s_->context->Terminate();
}

bool AmfHevc::open(ID3D11Device* device, int width, int height, int fps, int bitrate, bool hdr,
                   Output output, Failure failure, std::string* err) {
    if (!device || !factory()) {
        if (err) *err = "AMF is not available";
        return false;
    }
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) || FAILED(dxgi->GetAdapter(&adapter)) ||
        FAILED(adapter->GetDesc(&desc)) || desc.VendorId != kVendorAmd) {
        if (err) *err = "AMF needs an AMD GPU";
        return false;
    }
    ComPtr<ID3D10Multithread> guard;
    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&guard)))) guard->SetMultithreadProtected(TRUE);

    s_->width = width;
    s_->height = height;
    s_->hdr = hdr;
    s_->output = std::move(output);
    s_->failure = std::move(failure);
    if (!check(factory()->CreateContext(&s_->context), "create context", err) ||
        !check(s_->context->InitDX11(device), "attach D3D11 device", err) ||
        !check(factory()->CreateComponent(s_->context, AMFVideoEncoder_HEVC, &s_->encoder), "create HEVC encoder", err))
        return false;
    amf::AMFComponent* enc = s_->encoder;
    const auto format = hdr ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;

    // Usage resets the other properties, so it comes first.
    if (!check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE, amf_int64(AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY)), "set usage", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, AMFConstructSize(width, height)), "set size", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, AMFConstructRate(fps, 1)), "set frame rate", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE, amf_int64(hdr ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10
                                                                             : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN)), "set profile", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, amf_int64(hdr ? AMF_COLOR_BIT_DEPTH_10
                                                                                     : AMF_COLOR_BIT_DEPTH_8)), "set bit depth", err) ||
        // The peak limit and the QP floor are the reason for this encoder; without them the caller falls back.
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                                amf_int64(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR)), "set rate control", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_MIN_QP_I, amf_int64(20)), "set QP floor", err) ||
        !check(enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_MIN_QP_P, amf_int64(20)), "set QP floor", err))
        return false;
    const auto profile = hdr ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020 : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709;
    const auto transfer = hdr ? AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084 : AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709;
    const auto primaries = hdr ? AMF_COLOR_PRIMARIES_BT2020 : AMF_COLOR_PRIMARIES_BT709;
    const struct { const wchar_t* name; amf_int64 value; } options[] = {
        {AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_BALANCED},
        {AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, std::min(7200, fps * 240)},
        {AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED},
        {AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE, AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO},
        {AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE, profile},
        {AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC, transfer},
        {AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES, primaries},
        {AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, profile},
        {AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, transfer},
        {AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, primaries},
    };
    for (const auto& option : options) enc->SetProperty(option.name, option.value);
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENFORCE_HRD, true);
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_SKIP_FRAME_ENABLE, false);
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, false);
    s_->blockingQuery = enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT, amf_int64(50)) == AMF_OK;
    setBitrate(bitrate);
    if (!check(enc->Init(format, width, height), "start HEVC encoder", err)) return false;
    s_->thread = std::thread([state = s_.get()] { state->deliver(); });
    return true;
}

void AmfHevc::setBitrate(int bitrate) {
    if (bitrate <= 0 || bitrate == s_->bitrate || !s_->encoder) return;
    amf::AMFComponent* enc = s_->encoder;
    // The target may never exceed the peak, not even between two calls.
    if (bitrate > s_->bitrate) enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, amf_int64(bitrate));
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, amf_int64(bitrate));
    if (bitrate < s_->bitrate) enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, amf_int64(bitrate));
    enc->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, amf_int64(std::max(1, bitrate / 10)));
    s_->bitrate = bitrate;
}

ID3D11Texture2D* AmfHevc::input(std::string* err) {
    s_->current = nullptr;
    for (auto& surface : s_->surfaces) {
        surface->Acquire();
        if (surface->Release() == 1) { // Only ours: the encoder is done with it.
            s_->current = surface;
            break;
        }
    }
    if (!s_->current) {
        if (s_->surfaces.size() >= 16) {
            if (err) *err = "No free AMF input surface";
            return nullptr;
        }
        amf::AMFSurfacePtr surface;
        if (!check(s_->context->AllocSurface(amf::AMF_MEMORY_DX11, s_->hdr ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12,
                                             s_->width, s_->height, &surface), "create input surface", err))
            return nullptr;
        s_->surfaces.push_back(surface);
        s_->current = surface;
    }
    return static_cast<ID3D11Texture2D*>(s_->current->GetPlaneAt(0)->GetNative());
}

bool AmfHevc::submit(int64_t time, int64_t duration, bool key, std::string* err) {
    if (!s_->current) return false;
    amf::AMFSurface* surface = s_->current;
    s_->current = nullptr;
    surface->SetPts(time);
    surface->SetDuration(duration);
    // Surfaces are reused, so both are set every time.
    surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                         amf_int64(key ? AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR : AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_NONE));
    surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, key);
    const AMF_RESULT rc = s_->encoder->SubmitInput(surface);
    if (rc != AMF_NEED_MORE_INPUT && !check(rc, "submit frame", err)) return false;
    {
        std::lock_guard lk(s_->mutex);
        ++s_->inFlight;
    }
    s_->work.notify_all();
    return true;
}

void AmfHevc::State::deliver() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        {
            std::unique_lock lk(mutex);
            work.wait(lk, [&] { return stopping || inFlight > 0; });
            if (stopping) return;
        }
        amf::AMFDataPtr data;
        const AMF_RESULT rc = encoder->QueryOutput(&data);
        if (rc == AMF_REPEAT || (rc == AMF_OK && !data)) {
            if (!blockingQuery) Sleep(1);
            continue;
        }
        std::string message;
        amf::AMFBufferPtr buffer(data);
        if (!check(rc, "read frame", &message) || !buffer) {
            failure(message.empty() ? "AMF returned no data" : message);
            return;
        }
        {
            std::lock_guard lk(mutex);
            --inFlight;
        }
        amf_int64 type = AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_P;
        buffer->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &type);
        output(static_cast<const uint8_t*>(buffer->GetNative()), buffer->GetSize(), buffer->GetPts(),
               type == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR);
    }
}

} // namespace tv
