#ifdef _WIN32
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cstring>
#include <mutex>
#include <string>

#include "sound.hpp"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

extern "C" __declspec(dllimport) HANDLE WINAPI AvSetMmThreadCharacteristicsW(LPCWSTR, LPDWORD);
extern "C" __declspec(dllimport) BOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE);

using Microsoft::WRL::ComPtr;

namespace hexdesk {

namespace {

const CLSID CLSID_Enum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};

std::atomic<int> playing_remote{0};

struct Com {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Com() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

WAVEFORMATEX format() {
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 2;
    f.nSamplesPerSec = SOUND_RATE;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = SOUND_RATE * 4;
    return f;
}

struct Device {
    ComPtr<IMMDevice> dev;
    ComPtr<IAudioClient> client;
    std::wstring id;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Device() { if (client) client->Stop(); CloseHandle(ev); }
    static std::wstring default_id() {
        ComPtr<IMMDeviceEnumerator> e;
        ComPtr<IMMDevice> d;
        LPWSTR s = nullptr;
        if (FAILED(CoCreateInstance(CLSID_Enum, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e))) ||
            FAILED(e->GetDefaultAudioEndpoint(eRender, eConsole, &d)) || FAILED(d->GetId(&s))) return L"";
        std::wstring r = s;
        CoTaskMemFree(s);
        return r;
    }
    bool open(bool loopback) {
        ComPtr<IMMDeviceEnumerator> e;
        if (FAILED(CoCreateInstance(CLSID_Enum, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e))) ||
            FAILED(e->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return false;
        id = default_id();
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf()))) return false;
        WAVEFORMATEX f = format();
        DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        return SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, &f, nullptr)) && SUCCEEDED(client->SetEventHandle(ev));
    }
};

template <class Body>
void follow_device(const std::atomic<bool>& stop, std::atomic<bool>& ok, bool loopback, Body body) {
    Com com;
    DWORD task = 0;
    HANDLE boost = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    while (!stop) {
        {
            Device d;
            if (d.open(loopback)) {
                double check = now_s();
                ok = true;
                body(d, [&] {
                    if (stop) return false;
                    if (now_s() - check < 1) return true;
                    check = now_s();
                    return Device::default_id() == d.id;
                });
            }
            ok = false;
        }
        for (int i = 0; i < 10 && !stop; i++) Sleep(50);
    }
    if (boost) AvRevertMmThreadCharacteristics(boost);
}

class WasapiCapture : public SoundCapture {
public:
    explicit WasapiCapture(std::function<void(const int16_t*)> f) : cb_(std::move(f)) {
        th_ = std::thread([this] {
            follow_device(stop_, ok_, true, [this](Device& d, auto keep) { listen(d, keep); });
        });
    }
    ~WasapiCapture() override { stop_ = true; th_.join(); }
    bool working() const override { return ok_; }

private:
    template <class Keep>
    void listen(Device& d, Keep keep) {
        ComPtr<IAudioCaptureClient> cap;
        if (FAILED(d.client->GetService(IID_PPV_ARGS(&cap))) || FAILED(d.client->Start())) return;
        std::vector<int16_t> buf;
        int quiet = 1000;
        while (keep()) {
            WaitForSingleObject(d.ev, 20);
            for (;;) {
                BYTE* p = nullptr;
                UINT32 n = 0;
                DWORD fl = 0;
                HRESULT hr = cap->GetBuffer(&p, &n, &fl, nullptr, nullptr);
                if (hr == AUDCLNT_S_BUFFER_EMPTY || n == 0) { if (SUCCEEDED(hr) && hr != AUDCLNT_S_BUFFER_EMPTY) cap->ReleaseBuffer(0); break; }
                if (FAILED(hr)) return;
                size_t at = buf.size();
                buf.resize(at + (size_t)n * 2);
                if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) memcpy(&buf[at], p, (size_t)n * 4);
                cap->ReleaseBuffer(n);
            }
            size_t done = 0;
            for (; buf.size() - done >= SOUND_FRAME * 2; done += SOUND_FRAME * 2) {
                bool silent = true;
                for (int i = 0; i < SOUND_FRAME * 2 && silent; i++) silent = buf[done + i] == 0;
                quiet = silent ? quiet + 1 : 0;
                if (quiet < 10 && !playing_remote) cb_(&buf[done]);
            }
            buf.erase(buf.begin(), buf.begin() + (long)done);
        }
    }
    std::function<void(const int16_t*)> cb_;
    std::atomic<bool> stop_{false}, ok_{false};
    std::thread th_;
};

class WasapiPlayer : public SoundPlayer {
public:
    WasapiPlayer() {
        playing_remote++;
        th_ = std::thread([this] {
            follow_device(stop_, ok_, false, [this](Device& d, auto keep) { feed(d, keep); });
        });
    }
    ~WasapiPlayer() override { stop_ = true; th_.join(); playing_remote--; }
    void play(const int16_t* pcm, int frames) override {
        std::lock_guard<std::mutex> lk(mu_);
        q_.push(pcm, frames);
    }

private:
    template <class Keep>
    void feed(Device& d, Keep keep) {
        ComPtr<IAudioRenderClient> out;
        UINT32 size = 0;
        if (FAILED(d.client->GetService(IID_PPV_ARGS(&out))) || FAILED(d.client->GetBufferSize(&size)) || FAILED(d.client->Start())) return;
        const UINT32 depth = std::min<UINT32>(size, SOUND_RATE * 30 / 1000);
        while (keep()) {
            WaitForSingleObject(d.ev, 20);
            UINT32 pad = 0;
            if (FAILED(d.client->GetCurrentPadding(&pad))) return;
            if (pad >= depth) continue;
            BYTE* p = nullptr;
            if (FAILED(out->GetBuffer(depth - pad, &p))) return;
            {
                std::lock_guard<std::mutex> lk(mu_);
                q_.pull((int16_t*)p, (int)(depth - pad));
            }
            out->ReleaseBuffer(depth - pad, 0);
        }
    }
    std::mutex mu_;
    SoundQueue q_;
    std::atomic<bool> stop_{false}, ok_{false};
    std::thread th_;
};

}

std::unique_ptr<SoundCapture> SoundCapture::start(std::function<void(const int16_t*)> f) { return std::make_unique<WasapiCapture>(std::move(f)); }
std::unique_ptr<SoundPlayer> SoundPlayer::start() { return std::make_unique<WasapiPlayer>(); }
bool sound_supported() { return true; }

}
#endif
