#include "AmfEncoder.h"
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
#include <components/VideoEncoderVCE.h>
#include <core/Factory.h>

namespace tv {
namespace {

// Text is sharp from here on; anything finer only costs bandwidth.
constexpr int kMinQp = 20;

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

// The two encoders do the same under different names.
struct Names {
    const wchar_t *component, *usage, *size, *fps, *method, *lowLatency, *hrd, *filler, *skipFrames, *vbaq,
        *queryTimeout, *target, *peak, *vbv, *outputType;
};
#define TV_AMF_NAMES(component, p) {component, p##USAGE, p##FRAMESIZE, p##FRAMERATE, p##RATE_CONTROL_METHOD, \
    p##LOWLATENCY_MODE, p##ENFORCE_HRD, p##FILLER_DATA_ENABLE, p##RATE_CONTROL_SKIP_FRAME_ENABLE, \
    p##ENABLE_VBAQ, p##QUERY_TIMEOUT, p##TARGET_BITRATE, p##PEAK_BITRATE, p##VBV_BUFFER_SIZE, \
    p##OUTPUT_DATA_TYPE}
constexpr Names kHevc = TV_AMF_NAMES(AMFVideoEncoder_HEVC, AMF_VIDEO_ENCODER_HEVC_);
constexpr Names kH264 = TV_AMF_NAMES(AMFVideoEncoderVCE_AVC, AMF_VIDEO_ENCODER_);
#undef TV_AMF_NAMES

amf_int64 h264Level(int width, int height, int fps) {
    const int64_t blocks = int64_t{(width + 15) / 16} * ((height + 15) / 16);
    if (blocks <= 8704 && blocks * fps <= 522240) return AMF_H264_LEVEL__4_2;
    if (blocks <= 36864 && blocks * fps <= 983040) return AMF_H264_LEVEL__5_1;
    if (blocks <= 36864 && blocks * fps <= 2073600) return AMF_H264_LEVEL__5_2;
    return AMF_H264_LEVEL__6_2;
}

} // namespace

struct AmfEncoder::State {
    amf::AMFContextPtr context;
    amf::AMFComponentPtr encoder;
    std::vector<amf::AMFSurfacePtr> surfaces;
    amf::AMFSurface* current = nullptr;
    int width = 0;
    int height = 0;
    bool hevc = false;
    bool hdr = false;
    const Names* names = &kHevc;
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

bool AmfEncoder::available() { return factory() != nullptr; }

AmfEncoder::AmfEncoder() : s_(std::make_unique<State>()) {}

AmfEncoder::~AmfEncoder() {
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

bool AmfEncoder::open(ID3D11Device* device, int width, int height, int fps, int bitrate, bool hevc,
                   H264Profile profile, bool hdr, Output output, Failure failure, std::string* err) {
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
    s_->hevc = hevc;
    s_->hdr = hdr;
    s_->names = hevc ? &kHevc : &kH264;
    const Names& n = *s_->names;
    s_->output = std::move(output);
    s_->failure = std::move(failure);
    if (!check(factory()->CreateContext(&s_->context), "create context", err) ||
        !check(s_->context->InitDX11(device), "attach D3D11 device", err) ||
        !check(factory()->CreateComponent(s_->context, n.component, &s_->encoder), "create encoder", err))
        return false;
    amf::AMFComponent* enc = s_->encoder;
    const auto format = hdr ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
    const auto set = [&](const wchar_t* name, auto value, const char* op) {
        return check(enc->SetProperty(name, value), op, err);
    };

    // Usage resets the other properties, so it comes first.
    if (!set(n.usage, amf_int64(hevc ? int(AMF_VIDEO_ENCODER_HEVC_USAGE_LOW_LATENCY) : int(AMF_VIDEO_ENCODER_USAGE_LOW_LATENCY)), "set usage") ||
        !set(n.size, AMFConstructSize(width, height), "set size") ||
        !set(n.fps, AMFConstructRate(fps, 1), "set frame rate") ||
        // The peak limit and the QP floor are the reason for this encoder; without them the caller falls back.
        !set(n.method, amf_int64(hevc ? int(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR)
                                      : int(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR)), "set rate control"))
        return false;
    const auto matrix = hdr ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020 : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709;
    const auto transfer = hdr ? AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084 : AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709;
    const auto primaries = hdr ? AMF_COLOR_PRIMARIES_BT2020 : AMF_COLOR_PRIMARIES_BT709;
    const amf_int64 gop = std::min(7200, fps * 240);
    struct Option { const wchar_t* name; amf_int64 value; };
    if (hevc) {
        if (!set(AMF_VIDEO_ENCODER_HEVC_PROFILE, amf_int64(hdr ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10
                                                               : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN), "set profile") ||
            !set(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH, amf_int64(hdr ? AMF_COLOR_BIT_DEPTH_10 : AMF_COLOR_BIT_DEPTH_8), "set bit depth") ||
            !set(AMF_VIDEO_ENCODER_HEVC_MIN_QP_I, amf_int64(kMinQp), "set QP floor") ||
            !set(AMF_VIDEO_ENCODER_HEVC_MIN_QP_P, amf_int64(kMinQp), "set QP floor"))
            return false;
        const Option options[] = {
            {AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET, AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_QUALITY},
            {AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, gop},
            {AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE, AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED},
            {AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE, AMF_VIDEO_ENCODER_HEVC_NOMINAL_RANGE_STUDIO},
            {AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PROFILE, matrix},
            {AMF_VIDEO_ENCODER_HEVC_INPUT_TRANSFER_CHARACTERISTIC, transfer},
            {AMF_VIDEO_ENCODER_HEVC_INPUT_COLOR_PRIMARIES, primaries},
            {AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, matrix},
            {AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC, transfer},
            {AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, primaries},
        };
        for (const auto& option : options) enc->SetProperty(option.name, option.value);
    } else {
        const auto idc = profile == H264Profile::High ? AMF_VIDEO_ENCODER_PROFILE_HIGH
                       : profile == H264Profile::Main ? AMF_VIDEO_ENCODER_PROFILE_MAIN
                                                      : AMF_VIDEO_ENCODER_PROFILE_CONSTRAINED_BASELINE;
        if (!set(AMF_VIDEO_ENCODER_PROFILE, amf_int64(idc), "set profile") ||
            !set(AMF_VIDEO_ENCODER_PROFILE_LEVEL, h264Level(width, height, fps), "set level") ||
            !set(AMF_VIDEO_ENCODER_MIN_QP, amf_int64(kMinQp), "set QP floor"))
            return false;
        const Option options[] = {
            {AMF_VIDEO_ENCODER_QUALITY_PRESET, AMF_VIDEO_ENCODER_QUALITY_PRESET_QUALITY},
            {AMF_VIDEO_ENCODER_IDR_PERIOD, gop},
            {AMF_VIDEO_ENCODER_B_PIC_PATTERN, 0},
            {AMF_VIDEO_ENCODER_INPUT_COLOR_PROFILE, matrix},
            {AMF_VIDEO_ENCODER_INPUT_TRANSFER_CHARACTERISTIC, transfer},
            {AMF_VIDEO_ENCODER_INPUT_COLOR_PRIMARIES, primaries},
            {AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, matrix},
            {AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, transfer},
            {AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, primaries},
        };
        for (const auto& option : options) enc->SetProperty(option.name, option.value);
        enc->SetProperty(AMF_VIDEO_ENCODER_FULL_RANGE_COLOR, false);
    }
    enc->SetProperty(n.lowLatency, true);
    enc->SetProperty(n.hrd, true);
    enc->SetProperty(n.filler, false);
    enc->SetProperty(n.skipFrames, false);
    enc->SetProperty(n.vbaq, false);
    s_->blockingQuery = enc->SetProperty(n.queryTimeout, amf_int64(50)) == AMF_OK;
    setBitrate(bitrate);
    if (!check(enc->Init(format, width, height), "start encoder", err)) return false;
    s_->thread = std::thread([state = s_.get()] { state->deliver(); });
    return true;
}

void AmfEncoder::setBitrate(int bitrate) {
    if (bitrate <= 0 || bitrate == s_->bitrate || !s_->encoder) return;
    amf::AMFComponent* enc = s_->encoder;
    const Names& n = *s_->names;
    // The target may never exceed the peak, not even between two calls.
    if (bitrate > s_->bitrate) enc->SetProperty(n.peak, amf_int64(bitrate));
    enc->SetProperty(n.target, amf_int64(bitrate));
    if (bitrate < s_->bitrate) enc->SetProperty(n.peak, amf_int64(bitrate));
    enc->SetProperty(n.vbv, amf_int64(std::max(1, bitrate / 10)));
    s_->bitrate = bitrate;
}

ID3D11Texture2D* AmfEncoder::input(std::string* err) {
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

bool AmfEncoder::submit(int64_t time, int64_t duration, bool key, std::string* err) {
    if (!s_->current) return false;
    amf::AMFSurface* surface = s_->current;
    s_->current = nullptr;
    surface->SetPts(time);
    surface->SetDuration(duration);
    // Surfaces are reused, so both are set every time.
    if (s_->hevc) {
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                             amf_int64(key ? AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR : AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_NONE));
        surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, key);
    } else {
        surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                             amf_int64(key ? AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR : AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE));
        surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, key);
        surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, key);
    }
    const AMF_RESULT rc = s_->encoder->SubmitInput(surface);
    if (rc != AMF_NEED_MORE_INPUT && !check(rc, "submit frame", err)) return false;
    {
        std::lock_guard lk(s_->mutex);
        ++s_->inFlight;
    }
    s_->work.notify_all();
    return true;
}

void AmfEncoder::State::deliver() {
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
        amf_int64 type = -1;
        buffer->GetProperty(names->outputType, &type);
        output(static_cast<const uint8_t*>(buffer->GetNative()), buffer->GetSize(), buffer->GetPts(),
               type == (hevc ? amf_int64(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR) : amf_int64(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR)));
    }
}

} // namespace tv
