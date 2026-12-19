// Streams a microphone, pitch-shifted, into a playback device (the virtual cable).
#pragma once

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "pitch_shifter.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

class VoiceLink {
public:
    std::atomic<float> semitones{0};
    std::atomic<bool> silent{false};  // keep streaming, but send silence

    ~VoiceLink() { Stop(); }

    // Posts `message` to `notify` if streaming fails or a device goes away.
    void Start(const std::wstring& micId, const std::wstring& outputId, HWND notify, UINT message) {
        Stop();
        micId_ = micId;
        outputId_ = outputId;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        running_ = true;
        thread_ = std::thread([this, notify, message] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            DWORD task = 0;
            HANDLE priority = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
            bool stopped = Run();
            if (priority) AvRevertMmThreadCharacteristics(priority);
            CoUninitialize();
            running_ = false;
            if (!stopped) PostMessageW(notify, message, 0, 0);
        });
    }

    void Stop() {
        if (thread_.joinable()) {
            SetEvent(stop_);
            thread_.join();
        }
        if (stop_) CloseHandle(stop_);
        stop_ = nullptr;
        running_ = false;
    }

    bool Running() const { return running_; }
    bool Connects(const std::wstring& micId, const std::wstring& outputId) const {
        return micId == micId_ && outputId == outputId_;
    }

private:
    static constexpr UINT32 kRate = 48000;
    static constexpr UINT32 kTarget = kRate / 50;  // keep 20 ms queued in the output

    template <class T>
    struct Ptr {
        T* p = nullptr;
        ~Ptr() { if (p) p->Release(); }
        T* operator->() const { return p; }
        void** Out() { return reinterpret_cast<void**>(&p); }
    };

    static bool Open(IMMDeviceEnumerator* devices, const std::wstring& id, WORD channels, DWORD flags,
                     Ptr<IAudioClient>& client) {
        Ptr<IMMDevice> dev;
        if (FAILED(devices->GetDevice(id.c_str(), &dev.p))) return false;
        if (FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.Out()))) return false;
        WAVEFORMATEX f = {};
        f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        f.nChannels = channels;
        f.nSamplesPerSec = kRate;
        f.wBitsPerSample = 32;
        f.nBlockAlign = static_cast<WORD>(channels * 4);
        f.nAvgBytesPerSec = kRate * f.nBlockAlign;
        flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        return SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000 /* 200 ms */, 0, &f, nullptr));
    }

    // Returns true if asked to stop, false on failure.
    bool Run() {
        struct Event {
            HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            ~Event() { CloseHandle(h); }
        } ready;
        Ptr<IMMDeviceEnumerator> devices;
        Ptr<IAudioClient> in, out;
        Ptr<IAudioCaptureClient> capture;
        Ptr<IAudioRenderClient> render;
        UINT32 capacity = 0;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                    devices.Out())) ||
            !Open(devices.p, micId_, 1, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, in) ||
            !Open(devices.p, outputId_, 2, 0, out) || FAILED(in->SetEventHandle(ready.h)) ||
            FAILED(in->GetService(__uuidof(IAudioCaptureClient), capture.Out())) ||
            FAILED(out->GetService(__uuidof(IAudioRenderClient), render.Out())) ||
            FAILED(out->GetBufferSize(&capacity)) || FAILED(out->Start()) || FAILED(in->Start()))
            return false;

        PitchShifter shifter;
        std::vector<float> block;
        float lastIn = 0, lastOut = 0;
        HANDLE waits[] = {stop_, ready.h};
        for (;;) {
            if (WaitForMultipleObjects(2, waits, FALSE, 500) == WAIT_OBJECT_0) {
                in->Stop();
                out->Stop();
                return true;
            }
            UINT32 packet = 0;
            if (FAILED(capture->GetNextPacketSize(&packet))) return false;
            while (packet) {
                BYTE* data = nullptr;
                UINT32 frames = 0, queued = 0;
                DWORD flags = 0;
                if (FAILED(capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) return false;
                if (FAILED(out->GetCurrentPadding(&queued))) return false;

                // The two devices run on separate clocks. Producing one sample more or
                // less per packet keeps the queue near its target length.
                int adjust = queued + kTarget / 4 < kTarget ? 1 : queued > kTarget + kTarget / 2 ? -1 : 0;
                block.clear();
                if (queued == 0) block.assign(kTarget, 0.0f);
                float pitch = semitones;
                bool mute = silent;
                for (UINT32 i = 0; i < frames; ++i) {
                    float x = flags & AUDCLNT_BUFFERFLAGS_SILENT ? 0.0f : reinterpret_cast<const float*>(data)[i];
                    lastOut = x - lastIn + 0.997f * lastOut;  // remove the mic's constant offset
                    lastIn = x;
                    shifter.Push(lastOut);
                    int count = i == 0 ? 1 + adjust : 1;
                    while (count-- > 0) block.push_back(shifter.Pull(pitch));
                }
                capture->ReleaseBuffer(frames);

                // After a stall, drop audio instead of letting the delay build up.
                UINT32 n = static_cast<UINT32>(block.size());
                if (queued <= kTarget * 4 && n <= capacity - queued) {
                    BYTE* dest = nullptr;
                    if (FAILED(render->GetBuffer(n, &dest))) return false;
                    float* s = reinterpret_cast<float*>(dest);
                    for (float v : block) {
                        if (mute) v = 0;
                        v = v > 1 ? 1 : v < -1 ? -1 : v;
                        *s++ = v;
                        *s++ = v;
                    }
                    render->ReleaseBuffer(n, 0);
                }
                if (FAILED(capture->GetNextPacketSize(&packet))) return false;
            }
        }
    }

    std::wstring micId_, outputId_;
    std::thread thread_;
    HANDLE stop_ = nullptr;
    std::atomic<bool> running_{false};
};
