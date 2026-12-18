#include "encoder_mf.h"
#include <mfapi.h>
#include <mfidl.h>
#include <mferror.h>
#include <mftransform.h>
#include <codecapi.h>
#include <strmif.h>
#include <algorithm>
#include <array>
#include <utility>
#include <vector>

namespace ts {
namespace {
using Candidates = std::vector<ComPtr<IMFActivate>>;

bool SameHardware(IMFActivate* a, IMFActivate* b) {
    // Drivers may register the same encoder twice, even within one enumeration.
    PROPVARIANT url{};
    if (FAILED(a->GetItem(MFT_ENUM_HARDWARE_URL_Attribute, &url))) return false;
    BOOL match = FALSE;
    b->CompareItem(MFT_ENUM_HARDWARE_URL_Attribute, url, &match);
    PropVariantClear(&url);
    return match != FALSE;
}

struct Activations {
    IMFActivate** list{};
    UINT32 count{};
    ~Activations() {
        for (UINT i = 0; i < count; ++i) list[i]->Release();
        CoTaskMemFree(list);
    }
    void AppendTo(Candidates& candidates, UINT32 flags, IMFAttributes* filter = nullptr) {
        MFT_REGISTER_TYPE_INFO out{MFMediaType_Video, MFVideoFormat_H264};
        MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, MFVideoFormat_NV12};
        HR(MFTEnum2(MFT_CATEGORY_VIDEO_ENCODER, flags | MFT_ENUM_FLAG_SORTANDFILTER,
                    &in, &out, filter, &list, &count));
        for (UINT i = 0; i < count; ++i) {
            auto a = list[i];
            if ((flags & MFT_ENUM_FLAG_HARDWARE) &&
                std::any_of(candidates.begin(), candidates.end(),
                            [a](const auto& other) { return SameHardware(a, other.Get()); }))
                continue;
            candidates.emplace_back(a);
        }
    }
};

ComPtr<IMFAttributes> AdapterFilter(ID3D11Device* device) {
    ComPtr<IDXGIDevice> dxgi;
    HR(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
    ComPtr<IDXGIAdapter> adapter;
    HR(dxgi->GetAdapter(&adapter));
    DXGI_ADAPTER_DESC desc{};
    HR(adapter->GetDesc(&desc));
    ComPtr<IMFAttributes> filter;
    HR(MFCreateAttributes(&filter, 1));
    HR(filter->SetBlob(MFT_ENUM_ADAPTER_LUID, reinterpret_cast<const BYTE*>(&desc.AdapterLuid),
                       sizeof(desc.AdapterLuid)));
    return filter;
}

ComPtr<IMFMediaType> Format(GUID subtype, StreamConfigPayload c) {
    ComPtr<IMFMediaType> type;
    HR(MFCreateMediaType(&type));
    HR(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    HR(type->SetGUID(MF_MT_SUBTYPE, subtype));
    HR(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, c.width, c.height));
    HR(MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, c.fps, 1));
    HR(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    HR(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    if (subtype == MFVideoFormat_H264) {
        HR(type->SetUINT32(MF_MT_AVG_BITRATE, c.video_bitrate_kbps * 1000u));
        HR(type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base));
        const bool upTo1080p60 = c.width <= 1920 && c.height <= 1080 && c.fps <= 60;
        HR(type->SetUINT32(MF_MT_MPEG2_LEVEL, upTo1080p60 ? eAVEncH264VLevel4_2 : eAVEncH264VLevel5_1));
    } else {
        HR(type->SetUINT32(MF_MT_DEFAULT_STRIDE, c.width));
        HR(type->SetUINT32(MF_MT_SAMPLE_SIZE, c.width * c.height * 3u / 2));
        HR(type->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE));
        HR(type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE));
    }
    return type;
}
ComPtr<IMFSample> MemorySample(DWORD size, DWORD alignment = 1) {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
    HR(MFCreateSample(&sample));
    HR(MFCreateAlignedMemoryBuffer(size, alignment ? alignment-1 : 0, &buffer));
    HR(sample->AddBuffer(buffer.Get()));
    return sample;
}
struct Locked {
    IMFMediaBuffer* buffer;
    BYTE* data{};
    DWORD length{};
    explicit Locked(IMFMediaBuffer* b) : buffer(b) { HR(buffer->Lock(&data, nullptr, &length)); }
    ~Locked() { buffer->Unlock(); }
};
} // namespace

struct Encoder::Impl {
    static constexpr UINT PoolSize = 12;
    // Each view keeps its texture alive. Cache no samples, so the allocator
    // can recycle them as soon as the transform releases its references.
    struct Views {
        ID3D11Texture2D* source{};
        ComPtr<ID3D11VideoProcessorInputView> input;
        struct Output {
            ID3D11Texture2D* texture{};
            UINT slice{};
            ComPtr<ID3D11VideoProcessorOutputView> view;
        };
        std::array<Output, PoolSize> outputs{};
        UINT next{};
    } views;
    StreamConfigPayload config{};
    VideoSink sink;
    LogSink log;
    std::string name;
    ParameterSets sets;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> context;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFVideoSampleAllocatorEx> allocator;
    Candidates candidates;
    size_t current = 0;
    ComPtr<IMFTransform> mft;
    ComPtr<ICodecAPI> codec;
    ComPtr<IMFMediaEventGenerator> events;
    MFT_OUTPUT_STREAM_INFO outputInfo{};
    DWORD inputId{}, outputId{};
    bool strictHardware = false, hardware = true, useD3D = false, retryCpu = false;
    bool started = false, force = false;
    unsigned credits = 0;
    uint32_t previous{};
    LONGLONG pts = 0;
    bool first = true;
    ~Impl() { Close(); }
    void Close() {
        if (mft) {
            mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
            candidates[current]->ShutdownObject();
        }
        events.Reset();
        codec.Reset();
        mft.Reset();
        views = {};
        allocator.Reset();
        credits = 0;
        sets = {};
    }
    void SetupGpu(ID3D11Device* device, UINT w, UINT h) {
        views = {};
        HR(device->QueryInterface(IID_PPV_ARGS(&video)));
        ComPtr<ID3D11DeviceContext> immediate;
        device->GetImmediateContext(&immediate);
        HR(immediate.As(&context));
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = w;
        desc.InputHeight = h;
        desc.OutputWidth = config.width;
        desc.OutputHeight = config.height;
        desc.InputFrameRate = desc.OutputFrameRate = {config.fps, 1};
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        HR(video->CreateVideoProcessorEnumerator(&desc, &enumerator));
        HR(video->CreateVideoProcessor(enumerator.Get(), 0, &processor));
        RECT src{0,0,LONG(w),LONG(h)}, dst{0,0,config.width,config.height};
        context->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &src);
        context->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &dst);
        context->VideoProcessorSetOutputTargetRect(processor.Get(), TRUE, &dst);
        context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE colors{};
        colors.YCbCr_Matrix = 1; // BT.709
        context->VideoProcessorSetStreamColorSpace(processor.Get(), 0, &colors);
        colors.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        context->VideoProcessorSetOutputColorSpace(processor.Get(), &colors);

        UINT token{};
        HR(MFCreateDXGIDeviceManager(&token, &manager));
        HR(manager->ResetDevice(device, token));
    }
    void SetupAllocator(IMFMediaType* input) {
        HR(MFCreateVideoSampleAllocatorEx(IID_PPV_ARGS(&allocator)));
        HR(allocator->SetDirectXManager(manager.Get()));
        UINT32 bind = D3D11_BIND_RENDER_TARGET, shared = FALSE;
        ComPtr<IMFAttributes> hints;
        if (useD3D && SUCCEEDED(mft->GetInputStreamAttributes(inputId, &hints))) {
            bind |= MFGetAttributeUINT32(hints.Get(), MF_SA_D3D11_BINDFLAGS, 0);
            shared = MFGetAttributeUINT32(hints.Get(), MF_SA_D3D11_SHARED_WITHOUT_MUTEX, FALSE);
        }
        ComPtr<IMFAttributes> attrs;
        HR(MFCreateAttributes(&attrs, 3));
        HR(attrs->SetUINT32(MF_SA_D3D11_BINDFLAGS, bind));
        if (shared) HR(attrs->SetUINT32(MF_SA_D3D11_SHARED_WITHOUT_MUTEX, TRUE));
        HR(attrs->SetUINT32(MF_SA_D3D11_USAGE, D3D11_USAGE_DEFAULT));
        HR(allocator->InitializeSampleAllocatorEx(3, PoolSize, attrs.Get(), input));
    }
    ID3D11VideoProcessorInputView* InputView(ID3D11Texture2D* bgra) {
        // Desktop::Capture reuses a single snapshot until duplication is lost.
        if (views.source != bgra) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
            desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ComPtr<ID3D11VideoProcessorInputView> input;
            HR(video->CreateVideoProcessorInputView(bgra, enumerator.Get(), &desc, &input));
            views.input = std::move(input);
            views.source = bgra;
        }
        return views.input.Get();
    }
    ID3D11VideoProcessorOutputView* OutputView(ID3D11Texture2D* nv12, UINT slice) {
        for (const auto& entry : views.outputs)
            if (entry.texture == nv12 && entry.slice == slice) return entry.view.Get();
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
        out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        D3D11_TEXTURE2D_DESC desc{};
        nv12->GetDesc(&desc);
        if (desc.ArraySize > 1) {
            out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
            out.Texture2DArray = {0, slice, 1};
        }
        ComPtr<ID3D11VideoProcessorOutputView> output;
        HR(video->CreateVideoProcessorOutputView(nv12, enumerator.Get(), &out, &output));
        auto& entry = views.outputs[views.next];
        views.next = (views.next + 1) % PoolSize;
        entry = {nv12, slice, std::move(output)};
        return entry.view.Get();
    }
    ComPtr<IMFSample> Convert(ID3D11Texture2D* bgra) {
        ComPtr<IMFSample> sample;
        HRESULT hr = allocator->AllocateSample(&sample);
        if (hr == MF_E_SAMPLEALLOCATOR_EMPTY) return {};
        Check(hr, "IMFVideoSampleAllocator::AllocateSample");
        ComPtr<IMFMediaBuffer> buffer;
        HR(sample->GetBufferByIndex(0, &buffer));
        ComPtr<IMFDXGIBuffer> surface;
        HR(buffer.As(&surface));
        ComPtr<ID3D11Texture2D> nv12;
        HR(surface->GetResource(IID_PPV_ARGS(&nv12)));
        UINT slice{};
        HR(surface->GetSubresourceIndex(&slice));
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = InputView(bgra);
        HR(context->VideoProcessorBlt(processor.Get(), OutputView(nv12.Get(), slice), 0, 1, &stream));
        DWORD size = config.width * config.height * 3u / 2;
        HR(buffer->SetCurrentLength(size));
        if (useD3D) return sample;
        // Keep conversion on the GPU even when the MFT needs system memory.
        ComPtr<IMF2DBuffer> pixels;
        HR(buffer.As(&pixels));
        auto cpu = MemorySample(size);
        ComPtr<IMFMediaBuffer> dst;
        HR(cpu->GetBufferByIndex(0, &dst));
        Locked lock(dst.Get());
        HR(pixels->ContiguousCopyTo(lock.data, size));
        HR(dst->SetCurrentLength(size));
        return cpu;
    }
    HRESULT Set(const GUID& key, ULONG value, bool boolean = false) {
        VARIANT v{};
        if (boolean) { v.vt = VT_BOOL; v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE; }
        else { v.vt = VT_UI4; v.ulVal = value; }
        return codec->SetValue(&key, &v);
    }
    void Configure(IMFActivate* a, bool allowD3D) {
        useD3D = false;
        HR(a->ActivateObject(IID_PPV_ARGS(&mft)));
        ComPtr<IMFAttributes> attrs;
        if (SUCCEEDED(mft->GetAttributes(&attrs))) {
            if (MFGetAttributeUINT32(attrs.Get(), MF_TRANSFORM_ASYNC, FALSE)) {
                HR(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
                HR(mft.As(&events));
            }
            attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
            useD3D = allowD3D && MFGetAttributeUINT32(attrs.Get(), MF_SA_D3D11_AWARE, FALSE);
        }
        if (strictHardware && (!hardware || !useD3D))
            throw std::runtime_error("Strict hardware mode requires a D3D11-aware hardware MFT");
        if (useD3D) HR(mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                                           reinterpret_cast<ULONG_PTR>(manager.Get())));
        inputId = outputId = 0;
        HRESULT ids = mft->GetStreamIDs(1, &inputId, 1, &outputId);
        if (ids != E_NOTIMPL) Check(ids, "IMFTransform::GetStreamIDs");
        HR(mft.As(&codec));
        auto type = Format(MFVideoFormat_H264, config);
        HR(mft->SetOutputType(outputId, type.Get(), 0));
        auto input = Format(MFVideoFormat_NV12, config);
        HR(mft->SetInputType(inputId, input.Get(), 0));
        SetupAllocator(input.Get());
        auto option = [&](const GUID& key, ULONG v, const char* label, bool boolean = false) {
            if (FAILED(Set(key, v, boolean))) log(std::string("MFT declined ") + label);
        };
        option(CODECAPI_AVLowLatencyMode, TRUE, "low latency", true);
        option(CODECAPI_AVEncMPVDefaultBPictureCount, 0, "B-frame count (Baseline forbids B slices)");
        option(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, "CBR");
        option(CODECAPI_AVEncCommonMeanBitRate, config.video_bitrate_kbps * 1000u, "mean bitrate");
        option(CODECAPI_AVEncMPVGOPSize, config.fps * 2u, "GOP");
        RefreshOutput();
        HR(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        HR(mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    }
    void Open(ID3D11Device* device, UINT w, UINT h) {
        SetupGpu(device, w, h);
        // MFTEnum2 can filter by LUID even when the activation doesn't expose it.
        try {
            Activations{}.AppendTo(candidates, MFT_ENUM_FLAG_HARDWARE, AdapterFilter(device).Get());
        } catch (const std::exception& e) {
            log(std::string("Adapter-specific H.264 enumeration failed: ") + e.what());
        }
        try {
            Activations{}.AppendTo(candidates, MFT_ENUM_FLAG_HARDWARE);
        } catch (const std::exception& e) {
            log(std::string("Hardware H.264 enumeration failed: ") + e.what());
        }
        SelectEncoder();
    }
    // Outside strict mode, retry D3D once without a manager. All other failures
    // advance the list. Never switch bitstreams after the first decodable IDR.
    void Reject(const std::exception& error) {
        const char* mode = !mft ? "" : (useD3D ? " (D3D11)" : " (system NV12)");
        log(name + mode + " rejected: " + error.what());
        retryCpu = useD3D && !strictHardware;
        Close();
        if (!retryCpu) ++current;
        force = true;
    }
    void SelectEncoder() {
        for (;;) {
            if (current == candidates.size()) {
                if (strictHardware)
                    throw std::runtime_error("Strict hardware mode: no usable hardware H.264 MFT with D3D11 input. "
                                             "Refusing CPU NV12 readback and software encoding fallback.");
                if (!hardware) throw std::runtime_error("No usable H.264 MFT for this monitor and format");
                log("No usable hardware H.264 MFT. Falling back to software (NV12 readback).");
                hardware = false;
                candidates.clear();
                current = 0;
                Activations{}.AppendTo(candidates, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT);
                continue;
            }
            auto a = candidates[current].Get();
            wchar_t friendly[512]{};
            a->GetString(MFT_FRIENDLY_NAME_Attribute, friendly, 512, nullptr);
            char utf8[2048]{};
            WideCharToMultiByte(CP_UTF8, 0, friendly, -1, utf8, sizeof utf8, nullptr, nullptr);
            name = std::string(hardware ? "Hardware: " : "Software: ") + utf8;
            try {
                Configure(a, hardware && !retryCpu);
                log(name + (events ? " (async, " : " (sync, ") + (useD3D ? "D3D11)" : "system NV12)"));
                return;
            } catch (const std::exception& e) {
                Reject(e);
            }
        }
    }
    void RefreshOutput() {
        HR(mft->GetOutputStreamInfo(outputId, &outputInfo));
        ComPtr<IMFMediaType> type;
        HR(mft->GetOutputCurrentType(outputId, &type));
        UINT32 n{};
        if (SUCCEEDED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &n)) && n) {
            Bytes header(n);
            HR(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, header.data(), n, nullptr));
            sets.SequenceHeader(header);
        }
    }
    bool Output() {
        MFT_OUTPUT_DATA_BUFFER out{};
        out.dwStreamID = outputId;
        ComPtr<IMFSample> sample;
        if (!(outputInfo.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            sample = MemorySample(std::max<DWORD>(outputInfo.cbSize, 65536), outputInfo.cbAlignment);
            out.pSample = sample.Get();
        }
        DWORD status{};
        HRESULT hr = mft->ProcessOutput(0, 1, &out, &status);
        if (out.pEvents) out.pEvents->Release();
        if (out.pSample != sample.Get()) sample.Attach(out.pSample);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> type;
            HR(mft->GetOutputAvailableType(outputId, 0, &type));
            HR(mft->SetOutputType(outputId, type.Get(), 0));
            RefreshOutput();
            // An async METransformHaveOutput authorizes exactly one ProcessOutput,
            // including a stream change. Only the synchronous drain may continue.
            return !events;
        }
        Check(hr, "IMFTransform::ProcessOutput");
        if (!sample || (out.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE) == MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)
            return false;
        ComPtr<IMFMediaBuffer> buffer;
        HR(sample->ConvertToContiguousBuffer(&buffer));
        AccessUnit au;
        {
            Locked lock(buffer.Get());
            if (!lock.length) return true;
            au = sets.Normalize(View(lock.data, lock.length));
        }
        LONGLONG time = pts;
        sample->GetSampleTime(&time);
        if (!au.data.empty() && (started || au.idr)) {
            started = true;
            sink(std::move(au), uint32_t(time / 10));
        }
        return true;
    }
    void PollEvents() {
        if (!events) return;
        for (;;) {
            ComPtr<IMFMediaEvent> event;
            HRESULT hr = events->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
            if (hr == MF_E_NO_EVENTS_AVAILABLE) break;
            Check(hr, "IMFMediaEventGenerator::GetEvent");
            MediaEventType type{};
            HR(event->GetType(&type));
            HRESULT status{};
            hr = event->GetStatus(&status);
            if (FAILED(hr) || FAILED(status) || type == MEError) {
                const auto label = "event->GetStatus (event type " + std::to_string(type) +
                                   (type == MEError ? ", MEError)" : ")");
                Check(hr, label.c_str());
                Check(status, (label + " reported status").c_str());
                throw std::runtime_error(label + " reported MEError without a failing HRESULT");
            }
            if (type == METransformNeedInput) ++credits;
            else if (type == METransformHaveOutput) Output();
        }
    }
    void Submit(ID3D11Texture2D* frame, uint32_t time) {
        auto sample = Convert(frame);
        if (!sample) return;
        // Extend the wrapping TSUSB capture clock into monotonically increasing MF ticks.
        pts += 10LL * (first ? time : uint32_t(time - previous));
        first = false;
        previous = time;
        HR(sample->SetSampleTime(pts));
        HR(sample->SetSampleDuration(10000000 / config.fps));
        if (force) {
            if (FAILED(Set(CODECAPI_AVEncVideoForceKeyFrame, 1)) &&
                FAILED(Set(CODECAPI_AVEncVideoForceKeyFrame, TRUE, true)))
                log("MFT rejected ForceKeyFrame");
            force = false;
        }
        HR(mft->ProcessInput(inputId, sample.Get(), 0));
        if (events) --credits;
        else while (Output()) {}
    }
    // Async errors can arrive between captures, through Encoder::Poll alone.
    void Pump(ID3D11Texture2D* frame = nullptr, uint32_t time = 0) {
        for (;;) {
            try {
                PollEvents();
                if (frame && (!events || credits)) Submit(frame, time);
                return;
            } catch (const std::exception& e) {
                if (started) throw;
                Reject(e);
                SelectEncoder();
            }
        }
    }
};

Encoder::Encoder(ID3D11Device* device, UINT w, UINT h, StreamConfigPayload c,
                 bool strictHardware, VideoSink sink, const LogSink& log)
    : impl_(std::make_unique<Impl>()) {
    impl_->log = log;
    impl_->config = c;
    impl_->strictHardware = strictHardware;
    impl_->sink = std::move(sink);
    impl_->Open(device, w, h);
}
Encoder::~Encoder() = default;
std::string Encoder::Name() const { return impl_->name; }
void Encoder::ForceKeyframe() { impl_->force = true; }
void Encoder::SetBitrate(uint16_t kbps) {
    impl_->config.video_bitrate_kbps = kbps;
    if (FAILED(impl_->Set(CODECAPI_AVEncCommonMeanBitRate, kbps*1000u)))
        impl_->log("MFT rejected bitrate hint");
}
void Encoder::Encode(ID3D11Texture2D* texture, uint32_t time) { impl_->Pump(texture, time); }
void Encoder::Poll() { impl_->Pump(); }
} // namespace ts
