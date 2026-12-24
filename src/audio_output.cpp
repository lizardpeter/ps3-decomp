#include "audio_output.h"
#include "processor_use.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define INITGUID
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#elif defined(PS3_VSH_SDL2)
#include <SDL.h>
#endif

namespace {

/* Keeps time without a device, as VSH waits for the sound it mixes. */
class SilentOutput final : public AudioOutput {
public:
    explicit SilentOutput(AudioSource &source) : thread_([this, &source] {
        constexpr uint32_t rate = 48000, frames = 256;
        std::vector<float> samples(frames * 2);
        auto next = std::chrono::steady_clock::now();
        while (!quit_) {
            source.pull(samples.data(), frames, rate);
            next += std::chrono::nanoseconds(uint64_t{frames} * 1'000'000'000 / rate);
            const auto now = std::chrono::steady_clock::now();
            if (next + std::chrono::milliseconds(100) < now)
                next = now;
            std::this_thread::sleep_until(next);
        }
    }) {}
    ~SilentOutput() override
    {
        quit_ = true;
        thread_.join();
    }

private:
    std::atomic<bool> quit_{};
    std::thread thread_;
};

#ifdef _WIN32

template <typename T> class Com {
public:
    Com() = default;
    ~Com() { reset(); }
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    void reset()
    {
        if (p_)
            p_->Release();
        p_ = nullptr;
    }
    T **out()
    {
        reset();
        return &p_;
    }
    void **out_void() { return reinterpret_cast<void **>(out()); }
    T *operator->() const { return p_; }
    T *get() const { return p_; }
    explicit operator bool() const { return p_; }

private:
    T *p_{};
};

/* Tells when the user picks another default device. */
class DeviceWatch final : public IMMNotificationClient {
public:
    explicit DeviceWatch(HANDLE changed) : changed_(changed) {}
    std::atomic<bool> moved{};

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eRender && role == eConsole) {
            moved = true;
            SetEvent(changed_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    /* Lives as long as the output, so it needs no count. */
    ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override
    {
        const bool known = IsEqualIID(id, IID_IUnknown) || IsEqualIID(id, IID_IMMNotificationClient);
        *out = known ? this : nullptr;
        return known ? S_OK : E_NOINTERFACE;
    }

private:
    HANDLE changed_;
};

enum class Sample { f32, s32, s24, s16 };

/* Event-driven WASAPI on the default device, which it follows. */
class WasapiOutput final : public AudioOutput {
public:
    WasapiOutput(AudioSource &source, bool exclusive) : source_(source), exclusive_(exclusive)
    {
        ready_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        thread_ = std::thread([this] {
            processor_use::name("sound output");
            run();
        });
    }
    ~WasapiOutput() override
    {
        quit_ = true;
        SetEvent(ready_);
        thread_.join();
        CloseHandle(ready_);
    }

private:
    void run()
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        boost_priority();
        {
            Com<IMMDeviceEnumerator> devices;
            DeviceWatch watch(ready_);
            if (SUCCEEDED(CoCreateInstance(CLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, IID_IMMDeviceEnumerator, devices.out_void())))
                devices->RegisterEndpointNotificationCallback(&watch);
            bool told = false;
            while (!quit_) {
                watch.moved = false;
                if (devices && start(devices.get())) {
                    told = false;
                    play(watch);
                    client_->Stop();
                } else {
                    if (!told)
                        std::fprintf(stderr, "[AUDIO] No sound device (0x%08lx)\n", static_cast<unsigned long>(error_));
                    told = true;
                    wait_for_device(watch);
                }
                render_.reset();
                client_.reset();
            }
            if (devices)
                devices->UnregisterEndpointNotificationCallback(&watch);
        }
        if (SUCCEEDED(com))
            CoUninitialize();
    }

    static void boost_priority()
    {
        using Set = HANDLE(WINAPI *)(LPCWSTR, LPDWORD);
        const HMODULE library = LoadLibraryW(L"avrt.dll");
        const auto set = library ? reinterpret_cast<Set>(reinterpret_cast<void *>(GetProcAddress(library, "AvSetMmThreadCharacteristicsW")))
                                 : nullptr;
        DWORD task = 0;
        if (!set || !set(L"Pro Audio", &task))
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    bool failed(HRESULT result)
    {
        error_ = result;
        return FAILED(result);
    }

    static WAVEFORMATEXTENSIBLE make_format(uint32_t rate, uint32_t container, uint32_t bits, bool floating)
    {
        WAVEFORMATEXTENSIBLE format{};
        format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        format.Format.nChannels = 2;
        format.Format.nSamplesPerSec = rate;
        format.Format.wBitsPerSample = static_cast<WORD>(container);
        format.Format.nBlockAlign = static_cast<WORD>(container / 8 * 2);
        format.Format.nAvgBytesPerSec = rate * format.Format.nBlockAlign;
        format.Format.cbSize = sizeof format - sizeof format.Format;
        format.Samples.wValidBitsPerSample = static_cast<WORD>(bits);
        format.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
        format.SubFormat = floating ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
        return format;
    }

    bool start(IMMDeviceEnumerator *devices)
    {
        if (failed(devices->GetDefaultAudioEndpoint(eRender, eConsole, device_.out())))
            return false;
        if (!(exclusive_ && start_exclusive()) && !start_shared())
            return false;
        if (failed(client_->SetEventHandle(ready_)) || failed(client_->GetBufferSize(&capacity_))
            || failed(client_->GetService(IID_IAudioRenderClient, render_.out_void())))
            return false;
        samples_.resize(size_t{capacity_} * 2);
        BYTE *data;
        const UINT32 ahead = locked_ ? capacity_ : std::min(capacity_, period_ * 2);
        if (SUCCEEDED(render_->GetBuffer(ahead, &data)))
            render_->ReleaseBuffer(ahead, AUDCLNT_BUFFERFLAGS_SILENT);
        if (failed(client_->Start()))
            return false;
        std::printf("[AUDIO] WASAPI %s, %u Hz, %u channels, %.1f ms period\n", locked_ ? "exclusive" : "shared", rate_, channels_,
                    period_ * 1000.0 / rate_);
        std::fflush(stdout);
        return true;
    }

    bool activate() { return !failed(device_->Activate(IID_IAudioClient, CLSCTX_ALL, nullptr, client_.out_void())); }

    /* The guest's own rate goes straight to the device where it can take it. */
    bool start_exclusive()
    {
        if (!activate())
            return false;
        REFERENCE_TIME usual = 0, shortest = 0;
        client_->GetDevicePeriod(&usual, &shortest);
        static constexpr struct { Sample sample; uint32_t container, bits; bool floating; } kinds[] = {
            {Sample::f32, 32, 32, true}, {Sample::s32, 32, 32, false}, {Sample::s32, 32, 24, false},
            {Sample::s24, 24, 24, false}, {Sample::s16, 16, 16, false},
        };
        for (const uint32_t rate : {48000u, 44100u, 96000u})
            for (const auto &kind : kinds) {
                const WAVEFORMATEXTENSIBLE format = make_format(rate, kind.container, kind.bits, kind.floating);
                if (client_->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &format.Format, nullptr) != S_OK)
                    continue;
                const auto initialize = [&](REFERENCE_TIME period) {
                    return client_->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, period, period,
                                               &format.Format, nullptr);
                };
                HRESULT result = initialize(shortest);
                if (result == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                    /* The device names the size it wants, and then needs a new client. */
                    UINT32 frames = 0;
                    if (failed(client_->GetBufferSize(&frames)) || !activate())
                        return false;
                    result = initialize(static_cast<REFERENCE_TIME>(10'000'000.0 * frames / rate + 0.5));
                }
                if (failed(result)) {
                    std::fprintf(stderr, "[AUDIO] Exclusive mode is not available (0x%08lx)\n", static_cast<unsigned long>(result));
                    return false;
                }
                rate_ = rate;
                channels_ = 2;
                sample_ = kind.sample;
                locked_ = true;
                client_->GetBufferSize(&period_);
                return true;
            }
        std::fprintf(stderr, "[AUDIO] The device has no stereo format for exclusive mode\n");
        return false;
    }

    bool start_shared()
    {
        locked_ = false;
        if (!activate())
            return false;
        WAVEFORMATEX *mix = nullptr;
        if (failed(client_->GetMixFormat(&mix)))
            return false;
        const bool floating = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT
            || (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE
                && IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(mix)->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
        rate_ = mix->nSamplesPerSec;
        channels_ = mix->nChannels;
        sample_ = floating && mix->wBitsPerSample == 32 ? Sample::f32
            : mix->wBitsPerSample == 32                 ? Sample::s32
            : mix->wBitsPerSample == 24                 ? Sample::s24
                                                        : Sample::s16;
        period_ = 0;

        /* Windows 10 can run the mixer at the shortest period of the driver, instead of 10 ms. */
        Com<IAudioClient3> fast;
        if (SUCCEEDED(client_->QueryInterface(IID_IAudioClient3, fast.out_void()))) {
            AudioClientProperties properties{};
            properties.cbSize = sizeof properties;
            properties.eCategory = AudioCategory_Media;
            fast->SetClientProperties(&properties);
            UINT32 usual = 0, step = 0, shortest = 0, longest = 0;
            if (SUCCEEDED(fast->GetSharedModeEnginePeriod(mix, &usual, &step, &shortest, &longest))
                && SUCCEEDED(fast->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, shortest, mix, nullptr)))
                period_ = shortest;
        }
        fast.reset();
        bool good = period_ != 0;
        if (!good && activate()) {
            good = !failed(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr));
            REFERENCE_TIME usual = 100'000;
            client_->GetDevicePeriod(&usual, nullptr);
            period_ = static_cast<UINT32>(usual * rate_ / 10'000'000);
        }
        CoTaskMemFree(mix);
        return good;
    }

    /* Until the device goes away or another becomes the default. */
    void play(const DeviceWatch &watch)
    {
        while (!quit_ && !watch.moved) {
            /* A stopped device gives no events, so ask it now and then. */
            WaitForSingleObject(ready_, 500);
            UINT32 padding = 0;
            if (!locked_ && failed(client_->GetCurrentPadding(&padding)))
                return;
            /* One period ahead is enough in shared mode. The rest of the buffer would only add delay. */
            const UINT32 goal = locked_ ? capacity_ : std::min(capacity_, period_ * 2);
            if (padding >= goal)
                continue;
            const UINT32 frames = goal - padding;
            BYTE *data;
            const HRESULT result = render_->GetBuffer(frames, &data);
            if (result == AUDCLNT_E_BUFFER_TOO_LARGE)
                continue;
            if (failed(result))
                return;
            source_.pull(samples_.data(), frames, rate_);
            convert(data, frames);
            if (failed(render_->ReleaseBuffer(frames, 0)))
                return;
        }
    }

    void wait_for_device(const DeviceWatch &watch)
    {
        /* VSH still needs its clock. */
        const SilentOutput silent(source_);
        for (int i = 0; i < 20 && !quit_ && !watch.moved; ++i)
            WaitForSingleObject(ready_, 100);
    }

    void convert(BYTE *out, UINT32 frames) const
    {
        const size_t size = sample_ == Sample::s16 ? 2 : sample_ == Sample::s24 ? 3 : 4;
        for (UINT32 i = 0; i < frames; ++i)
            for (UINT32 channel = 0; channel < channels_; ++channel, out += size) {
                float value = channel < 2 ? samples_[size_t{i} * 2 + channel] : 0.0f;
                if (channels_ == 1)
                    value = (samples_[size_t{i} * 2] + samples_[size_t{i} * 2 + 1]) * 0.5f;
                if (sample_ == Sample::f32) {
                    std::memcpy(out, &value, 4);
                    continue;
                }
                const double limited = std::max(-1.0, std::min(1.0, static_cast<double>(value)));
                const int32_t wide = static_cast<int32_t>(limited * 2147483647.0);
                const uint32_t bits = static_cast<uint32_t>(wide) >> (32 - size * 8);
                std::memcpy(out, &bits, size);
            }
    }

    AudioSource &source_;
    const bool exclusive_;
    HANDLE ready_{};
    std::atomic<bool> quit_{};
    Com<IMMDevice> device_;
    Com<IAudioClient> client_;
    Com<IAudioRenderClient> render_;
    HRESULT error_{};
    bool locked_{};
    uint32_t rate_{}, channels_{};
    UINT32 period_{}, capacity_{};
    Sample sample_{};
    std::vector<float> samples_;
    std::thread thread_;
};

#elif defined(PS3_VSH_SDL2)

class SdlOutput final : public AudioOutput {
public:
    explicit SdlOutput(AudioSource &source) : source_(source)
    {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO))
            return;
        SDL_AudioSpec want{};
        want.freq = 48000;
        want.format = AUDIO_F32SYS;
        want.channels = 2;
        want.samples = 256;
        want.callback = [](void *self, Uint8 *out, int size) {
            const auto *output = static_cast<const SdlOutput *>(self);
            output->source_.pull(reinterpret_cast<float *>(out), static_cast<size_t>(size) / 8, output->rate_);
        };
        want.userdata = this;
        SDL_AudioSpec have{};
        device_ = SDL_OpenAudioDevice(nullptr, 0, &want, &have, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE | SDL_AUDIO_ALLOW_SAMPLES_CHANGE);
        if (!device_)
            return;
        rate_ = static_cast<uint32_t>(have.freq);
        std::printf("[AUDIO] SDL %s, %d Hz, %.1f ms period\n", SDL_GetCurrentAudioDriver(), have.freq, have.samples * 1000.0 / have.freq);
        SDL_PauseAudioDevice(device_, 0);
    }
    ~SdlOutput() override
    {
        if (device_)
            SDL_CloseAudioDevice(device_);
    }
    bool good() const { return device_; }

private:
    AudioSource &source_;
    SDL_AudioDeviceID device_{};
    uint32_t rate_{};
};

#endif

}

std::unique_ptr<AudioOutput> AudioOutput::open(AudioSource &source)
{
    /* Without a window this is a test run, which stays silent unless it asks for sound. */
    const char *mode = std::getenv("PS3_VSH_AUDIO"), *window = std::getenv("PS3_VSH_WINDOW");
    const bool on = mode ? std::strcmp(mode, "off") != 0 : window && *window && *window != '0';
    if (on) {
#ifdef _WIN32
        return std::make_unique<WasapiOutput>(source, mode && !std::strcmp(mode, "exclusive"));
#elif defined(PS3_VSH_SDL2)
        if (auto output = std::make_unique<SdlOutput>(source); output->good())
            return output;
        std::fprintf(stderr, "[AUDIO] No sound device: %s\n", SDL_GetError());
#endif
    }
    return std::make_unique<SilentOutput>(source);
}
