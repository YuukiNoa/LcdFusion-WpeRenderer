#include "AudioSpectrumWin32.hpp"
#include "Utils/Logging.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#    define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace lcdfusion_wpe
{

namespace
{

constexpr double kPi = 3.14159265358979323846;

const GUID kSubformatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
const GUID kSubformatPcm = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
constexpr GUID kIidMMNotificationClient = {
    0x7991EEC9, 0x7E89, 0x4D85, { 0x83, 0x90, 0x6C, 0x70, 0x3C, 0xEC, 0x60, 0xC0 }
};

class EndpointNotificationClient final : public IMMNotificationClient {
public:
    explicit EndpointNotificationClient(std::atomic<bool>& changedFlag): m_changed(changedFlag) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (! ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, kIidMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_ref; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --m_ref;
        if (r == 0) delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR /*pwstrDeviceId*/, DWORD /*dwNewState*/) override {
        m_changed.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR /*pwstrDeviceId*/) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR /*pwstrDeviceId*/) override {
        m_changed.store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                     LPCWSTR /*pwstrDefaultDeviceId*/) override {
        if (flow == eRender && role == eConsole) {
            m_changed.store(true, std::memory_order_release);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR /*pwstrDeviceId*/,
                                                     const PROPERTYKEY /*key*/) override {
        return S_OK;
    }

private:
    std::atomic<ULONG> m_ref { 1 };
    std::atomic<bool>& m_changed;
};

struct FftTables2048 {
    static constexpr std::size_t N = 2048;
    std::array<std::size_t, N>   bitRev {};
    // Precomputed twiddle factors for stages len = 2, 4, ..., N (total N - 1 entries)
    std::array<std::complex<float>, N> twiddles {};

    FftTables2048() {
        for (std::size_t i = 0; i < N; ++i) {
            std::size_t x = i;
            std::size_t r = 0;
            for (int b = 0; b < 11; ++b) {
                r = (r << 1) | (x & 1u);
                x >>= 1;
            }
            bitRev[i] = r;
        }
        std::size_t offset = 0;
        for (std::size_t len = 2; len <= N; len <<= 1) {
            std::size_t half  = len >> 1;
            double      angle = -2.0 * kPi / static_cast<double>(len);
            for (std::size_t j = 0; j < half; ++j) {
                double a           = angle * static_cast<double>(j);
                twiddles[offset + j] = std::complex<float>(static_cast<float>(std::cos(a)),
                                                           static_cast<float>(std::sin(a)));
            }
            offset += half;
        }
    }
};

const FftTables2048& GetFftTables() {
    static const FftTables2048 kTables;
    return kTables;
}

void Radix2Fft2048(std::array<std::complex<float>, 2048>& a) {
    constexpr std::size_t N      = 2048;
    const auto&           tables = GetFftTables();
    for (std::size_t i = 0; i < N; ++i) {
        std::size_t j = tables.bitRev[i];
        if (i < j) std::swap(a[i], a[j]);
    }
    std::size_t offset = 0;
    for (std::size_t len = 2; len <= N; len <<= 1) {
        std::size_t half = len >> 1;
        for (std::size_t i = 0; i < N; i += len) {
            for (std::size_t j = 0; j < half; ++j) {
                auto u             = a[i + j];
                auto v             = a[i + j + half] * tables.twiddles[offset + j];
                a[i + j]           = u + v;
                a[i + j + half]    = u - v;
            }
        }
        offset += half;
    }
}

enum class WasapiSampleFormat
{
    Unsupported,
    Float32,
    Pcm16,
    Pcm24,
    Pcm32,
};

WasapiSampleFormat DetectSampleFormat(const WAVEFORMATEX* wf) {
    if (! wf) return WasapiSampleFormat::Unsupported;
    bool isFloat = false;
    bool isPcm   = false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        isFloat = true;
    } else if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        isPcm = true;
    } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(ext->SubFormat, kSubformatIeeeFloat) != 0)
            isFloat = true;
        else if (IsEqualGUID(ext->SubFormat, kSubformatPcm) != 0)
            isPcm = true;
    }

    if (isFloat && wf->wBitsPerSample == 32) return WasapiSampleFormat::Float32;
    if (isPcm) {
        if (wf->wBitsPerSample == 16) return WasapiSampleFormat::Pcm16;
        if (wf->wBitsPerSample == 24) return WasapiSampleFormat::Pcm24;
        if (wf->wBitsPerSample == 32) return WasapiSampleFormat::Pcm32;
    }
    return WasapiSampleFormat::Unsupported;
}

const char* SampleFormatName(WasapiSampleFormat fmt) {
    switch (fmt) {
    case WasapiSampleFormat::Float32: return "float32";
    case WasapiSampleFormat::Pcm16: return "pcm16";
    case WasapiSampleFormat::Pcm24: return "pcm24";
    case WasapiSampleFormat::Pcm32: return "pcm32";
    default: return "unsupported";
    }
}

void WaitHighResOrStop(HANDLE hStopEvent, HANDLE hTimer, double ms) {
    if (hTimer != nullptr) {
        LARGE_INTEGER due {};
        due.QuadPart = -static_cast<LONGLONG>(ms * 10000.0);
        if (SetWaitableTimer(hTimer, &due, 0, nullptr, nullptr, FALSE)) {
            if (hStopEvent != nullptr) {
                HANDLE handles[2] = { hStopEvent, hTimer };
                WaitForMultipleObjects(2, handles, FALSE, static_cast<DWORD>(ms + 20.0));
            } else {
                WaitForSingleObject(hTimer, static_cast<DWORD>(ms + 20.0));
            }
            return;
        }
    }
    if (hStopEvent != nullptr) {
        WaitForSingleObject(hStopEvent, std::max<DWORD>(1, static_cast<DWORD>(ms)));
        return;
    }
    Sleep(std::max<DWORD>(1, static_cast<DWORD>(ms)));
}

} // namespace

WasapiAudioAnalyzer::WasapiAudioAnalyzer() {
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // Smooth asymmetric Hann window peaking at u = 0.72 (toward newest samples):
    // reduces window group delay from ~10.7 ms to ~6.0 ms at 48 kHz while preserving clean sidelobes
    // and coherent gain of ~0.5.
    constexpr double kPeak = 0.72;
    for (std::size_t i = 0; i < kWindowSize; ++i) {
        double u    = static_cast<double>(i) / static_cast<double>(kWindowSize - 1);
        double s    = (u < kPeak) ? (0.5 * u / kPeak) : (0.5 + 0.5 * (u - kPeak) / (1.0 - kPeak));
        m_window[i] = static_cast<float>(0.5 * (1.0 - std::cos(2.0 * kPi * s)));
    }
}

WasapiAudioAnalyzer::~WasapiAudioAnalyzer() {
    Stop();
    if (m_stopEvent) {
        CloseHandle(static_cast<HANDLE>(m_stopEvent));
        m_stopEvent = nullptr;
    }
}

void WasapiAudioAnalyzer::Start() {
    bool expected = false;
    if (! m_running.compare_exchange_strong(expected, true)) return;
    if (m_stopEvent) ResetEvent(static_cast<HANDLE>(m_stopEvent));
    m_thread = std::thread(&WasapiAudioAnalyzer::CaptureLoop, this);
}

void WasapiAudioAnalyzer::Stop() {
    m_running.store(false);
    if (m_stopEvent) SetEvent(static_cast<HANDLE>(m_stopEvent));
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

void WasapiAudioAnalyzer::SetPaused(bool paused) {
    bool wasPaused = m_paused.exchange(paused);
    if (paused && ! wasPaused) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_spectrum = AudioSpectrumData {};
        }
        {
            std::lock_guard<std::mutex> ringLock(m_ringMutex);
            m_ringL.fill(0.0f);
            m_ringR.fill(0.0f);
            m_ringPos = 0;
        }
    }
}

void WasapiAudioAnalyzer::GetSpectrum(AudioSpectrumData& out) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    out = m_spectrum;
}

void WasapiAudioAnalyzer::FeedPcmSamples(const float* left, const float* right,
                                         std::size_t frameCount) {
    if (! left || ! right || frameCount == 0) return;
    {
        std::lock_guard<std::mutex> ringLock(m_ringMutex);
        PushSamplesOnlyLocked(left, right, frameCount);
    }
    const uint32_t sr = m_sampleRate.load(std::memory_order_relaxed);
    float          dt = static_cast<float>(frameCount) / static_cast<float>(sr > 0 ? sr : 48000);
    ComputeBandsFromWindow(std::clamp(dt, 0.005f, 0.05f));
}

void WasapiAudioAnalyzer::PushSamplesOnlyLocked(const float* left, const float* right,
                                                std::size_t frameCount) {
    for (std::size_t i = 0; i < frameCount; ++i) {
        m_ringL[m_ringPos] = left[i];
        m_ringR[m_ringPos] = right[i];
        m_ringPos          = (m_ringPos + 1) % kWindowSize;
    }
}

void WasapiAudioAnalyzer::EnsureBandTable(uint32_t sampleRate) {
    const uint32_t srU = sampleRate > 0 ? sampleRate : 48000u;
    if (m_bandTableSampleRate == srU) return;

    const double     sr    = static_cast<double>(srU);
    const double     binHz = sr / static_cast<double>(kFftSize);
    const double     fMin  = 30.0;
    const double     fMax  = std::min(12000.0, sr * 0.45);
    constexpr double kExp  = 1.85;

    for (std::size_t b = 0; b < 64; ++b) {
        double    t0 = static_cast<double>(b) / 64.0;
        double    t1 = static_cast<double>(b + 1) / 64.0;
        double    f0 = fMin + (fMax - fMin) * std::pow(t0, kExp);
        double    f1 = fMin + (fMax - fMin) * std::pow(t1, kExp);
        double    fc = 0.5 * (f0 + f1);
        double    b0 = f0 / binHz;
        double    b1 = f1 / binHz;
        BandEntry e {};
        e.b0     = b0;
        e.b1     = b1;
        e.bm     = 0.5 * (b0 + b1);
        e.narrow = (b1 - b0 <= 1.25);
        e.k0     = std::clamp<std::size_t>(static_cast<std::size_t>(std::floor(b0)), 1, kHalfBins);
        e.k1     = std::clamp<std::size_t>(static_cast<std::size_t>(std::ceil(b1)), e.k0, kHalfBins);
        float t  = static_cast<float>(std::pow(std::max(fc, 30.0) / 220.0, 0.45));
        e.tilt   = std::clamp(t, 0.72f, 4.2f);
        m_bandTable[b] = e;
    }
    m_bandTableSampleRate = srU;
}

void WasapiAudioAnalyzer::DecayTowardSilence(float dtSec) {
    constexpr float kTauRelease = 0.055f;
    float           decay       = std::exp(-std::clamp(dtSec, 0.001f, 0.1f) / kTauRelease);

    std::lock_guard<std::mutex> lock(m_mutex);
    for (std::size_t b = 0; b < 64; ++b) {
        m_spectrum.left64[b]  = (m_spectrum.left64[b] < 0.001f) ? 0.0f : (m_spectrum.left64[b] * decay);
        m_spectrum.right64[b] = (m_spectrum.right64[b] < 0.001f) ? 0.0f : (m_spectrum.right64[b] * decay);
    }
    for (std::size_t b = 0; b < 32; ++b) {
        float l0              = m_spectrum.left64[b * 2];
        float l1              = m_spectrum.left64[b * 2 + 1];
        float r0              = m_spectrum.right64[b * 2];
        float r1              = m_spectrum.right64[b * 2 + 1];
        m_spectrum.left32[b]  = 0.65f * (0.5f * (l0 + l1)) + 0.35f * std::max(l0, l1);
        m_spectrum.right32[b] = 0.65f * (0.5f * (r0 + r1)) + 0.35f * std::max(r0, r1);
    }
    for (std::size_t b = 0; b < 16; ++b) {
        float l0              = m_spectrum.left32[b * 2];
        float l1              = m_spectrum.left32[b * 2 + 1];
        float r0              = m_spectrum.right32[b * 2];
        float r1              = m_spectrum.right32[b * 2 + 1];
        m_spectrum.left16[b]  = 0.65f * (0.5f * (l0 + l1)) + 0.35f * std::max(l0, l1);
        m_spectrum.right16[b] = 0.65f * (0.5f * (r0 + r1)) + 0.35f * std::max(r0, r1);
    }
}

void WasapiAudioAnalyzer::ComputeBandsFromWindow(float dtSec) {
    std::array<float, 64> rawL {};
    std::array<float, 64> rawR {};

    {
        std::lock_guard<std::mutex> ringLock(m_ringMutex);
        const uint32_t              sr = m_sampleRate.load(std::memory_order_relaxed);
        EnsureBandTable(sr);

        // Remove DC offset so low bands [0..2] never get biased by DC drift.
        float meanL = 0.0f;
        float meanR = 0.0f;
        for (std::size_t i = 0; i < kWindowSize; ++i) {
            meanL += m_ringL[i];
            meanR += m_ringR[i];
        }
        meanL /= static_cast<float>(kWindowSize);
        meanR /= static_cast<float>(kWindowSize);

        // Pack both real channels into one complex FFT: Z[i] = L[i] + j*R[i] (2x faster than two FFTs).
        for (std::size_t i = 0; i < kWindowSize; ++i) {
            std::size_t idx = (m_ringPos + i) % kWindowSize;
            float       w   = m_window[i];
            m_fftBuf[i]     = std::complex<float>((m_ringL[idx] - meanL) * w,
                                                  (m_ringR[idx] - meanR) * w);
        }
        for (std::size_t i = kWindowSize; i < kFftSize; ++i) {
            m_fftBuf[i] = std::complex<float>(0.0f, 0.0f);
        }

        Radix2Fft2048(m_fftBuf);

        // Unpack L and R single-sided magnitudes via conjugate symmetry:
        //   L[k] = 0.5 * (Z[k] + conj(Z[N-k])),  R[k] = -0.5j * (Z[k] - conj(Z[N-k]))
        constexpr float kNormHalf = 0.5f / (static_cast<float>(kWindowSize) * 0.25f);
        m_magSpecL[0]             = 0.0f;
        m_magSpecR[0]             = 0.0f;
        for (std::size_t k = 1; k <= kHalfBins; ++k) {
            const auto& zPos = m_fftBuf[k];
            const auto& zNeg = m_fftBuf[(k == kHalfBins) ? kHalfBins : (kFftSize - k)];
            const float lr   = zPos.real() + zNeg.real();
            const float li   = zPos.imag() - zNeg.imag();
            const float rr   = zPos.imag() + zNeg.imag();
            const float ri   = zNeg.real() - zPos.real();
            m_magSpecL[k]    = std::hypot(lr, li) * kNormHalf;
            m_magSpecR[k]    = std::hypot(rr, ri) * kNormHalf;
        }

        auto sampleFracBin = [](const std::array<float, kHalfBins + 1>& spec, double binF) -> float {
            double clamped = std::clamp(binF, 1.0, static_cast<double>(kHalfBins - 1));
            auto   i0      = static_cast<std::size_t>(std::floor(clamped));
            auto   i1      = (i0 + 1 <= kHalfBins) ? (i0 + 1) : kHalfBins;
            float  frac    = static_cast<float>(clamped - static_cast<double>(i0));
            return spec[i0] * (1.0f - frac) + spec[i1] * frac;
        };

        auto shapeMagnitude = [](float mag, float tilt) -> float {
            float v = mag * tilt * 2.2f;
            if (v < 0.005f) return 0.0f;
            v -= 0.005f;
            if (v > 1.0f) {
                v = 1.0f + (v - 1.0f) / (1.0f + 0.55f * (v - 1.0f));
            }
            return std::clamp(v, 0.0f, 1.6f);
        };

        for (std::size_t b = 0; b < 64; ++b) {
            const auto& be   = m_bandTable[b];
            float       valL = 0.0f;
            float       valR = 0.0f;
            if (be.narrow) {
                valL = 0.25f * sampleFracBin(m_magSpecL, be.b0) + 0.50f * sampleFracBin(m_magSpecL, be.bm) +
                       0.25f * sampleFracBin(m_magSpecL, be.b1);
                valR = 0.25f * sampleFracBin(m_magSpecR, be.b0) + 0.50f * sampleFracBin(m_magSpecR, be.bm) +
                       0.25f * sampleFracBin(m_magSpecR, be.b1);
            } else {
                float       sumSqL = 0.0f, sumSqR = 0.0f;
                float       peakL = 0.0f, peakR = 0.0f;
                std::size_t cnt = 0;
                for (std::size_t k = be.k0; k <= be.k1; ++k) {
                    float mL = m_magSpecL[k];
                    float mR = m_magSpecR[k];
                    sumSqL += mL * mL;
                    sumSqR += mR * mR;
                    peakL = std::max(peakL, mL);
                    peakR = std::max(peakR, mR);
                    ++cnt;
                }
                float rmsL = std::sqrt(sumSqL / static_cast<float>(std::max<std::size_t>(1, cnt)));
                float rmsR = std::sqrt(sumSqR / static_cast<float>(std::max<std::size_t>(1, cnt)));
                valL       = 0.65f * rmsL + 0.35f * peakL;
                valR       = 0.65f * rmsR + 0.35f * peakR;
            }

            rawL[b] = shapeMagnitude(valL, be.tilt);
            rawR[b] = shapeMagnitude(valR, be.tilt);
        }
    }

    // Time-normalized fast-attack / crisp-release envelope:
    // Near-instant attack (tau = 4 ms -> >92% on first 10 ms packet) avoids double-lag with shader smoothing,
    // while tauRelease = 55 ms gives smooth, responsive decay matching Wallpaper Engine.
    const float dt           = std::clamp(dtSec, 0.001f, 0.1f);
    const float alphaAttack  = 1.0f - std::exp(-dt / 0.004f);
    const float alphaRelease = 1.0f - std::exp(-dt / 0.055f);

    std::lock_guard<std::mutex> lock(m_mutex);
    for (std::size_t b = 0; b < 64; ++b) {
        float aL              = (rawL[b] >= m_spectrum.left64[b]) ? alphaAttack : alphaRelease;
        float aR              = (rawR[b] >= m_spectrum.right64[b]) ? alphaAttack : alphaRelease;
        m_spectrum.left64[b]  = m_spectrum.left64[b] + (rawL[b] - m_spectrum.left64[b]) * aL;
        m_spectrum.right64[b] = m_spectrum.right64[b] + (rawR[b] - m_spectrum.right64[b]) * aR;
    }
    for (std::size_t b = 0; b < 32; ++b) {
        float l0              = m_spectrum.left64[b * 2];
        float l1              = m_spectrum.left64[b * 2 + 1];
        float r0              = m_spectrum.right64[b * 2];
        float r1              = m_spectrum.right64[b * 2 + 1];
        m_spectrum.left32[b]  = 0.65f * (0.5f * (l0 + l1)) + 0.35f * std::max(l0, l1);
        m_spectrum.right32[b] = 0.65f * (0.5f * (r0 + r1)) + 0.35f * std::max(r0, r1);
    }
    for (std::size_t b = 0; b < 16; ++b) {
        float l0              = m_spectrum.left32[b * 2];
        float l1              = m_spectrum.left32[b * 2 + 1];
        float r0              = m_spectrum.right32[b * 2];
        float r1              = m_spectrum.right32[b * 2 + 1];
        m_spectrum.left16[b]  = 0.65f * (0.5f * (l0 + l1)) + 0.35f * std::max(l0, l1);
        m_spectrum.right16[b] = 0.65f * (0.5f * (r0 + r1)) + 0.35f * std::max(r0, r1);
    }
}

void WasapiAudioAnalyzer::CaptureLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool    comOk = SUCCEEDED(hrCom);

    HANDLE hStop  = static_cast<HANDLE>(m_stopEvent);
    HANDLE hTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (! hTimer) {
        hTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }

    bool loggedUnsupportedFormat = false;

    while (m_running.load()) {
        if (m_paused.load()) {
            WaitHighResOrStop(hStop, hTimer, 30.0);
            continue;
        }

        IMMDeviceEnumerator*        enumerator = nullptr;
        IMMDevice*                  device     = nullptr;
        IAudioClient*               client     = nullptr;
        IAudioCaptureClient*        capture    = nullptr;
        WAVEFORMATEX*               wfex       = nullptr;
        EndpointNotificationClient* notifCli   = nullptr;
        bool                        notifReg   = false;
        std::atomic<bool>           deviceChanged { false };

        auto cleanup = [&]() {
            if (client) client->Stop();
            if (capture) { capture->Release(); capture = nullptr; }
            if (client) { client->Release(); client = nullptr; }
            if (wfex) { CoTaskMemFree(wfex); wfex = nullptr; }
            if (device) { device->Release(); device = nullptr; }
            if (enumerator && notifCli && notifReg) {
                enumerator->UnregisterEndpointNotificationCallback(notifCli);
                notifReg = false;
            }
            if (notifCli) { notifCli->Release(); notifCli = nullptr; }
            if (enumerator) { enumerator->Release(); enumerator = nullptr; }
        };

        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                                      nullptr,
                                      CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr) || ! enumerator) {
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        notifCli = new EndpointNotificationClient(deviceChanged);
        if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(notifCli))) {
            notifReg = true;
        }

        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || ! device) {
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        hr = device->Activate(__uuidof(IAudioClient),
                              CLSCTX_ALL,
                              nullptr,
                              reinterpret_cast<void**>(&client));
        if (FAILED(hr) || ! client) {
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        hr = client->GetMixFormat(&wfex);
        if (FAILED(hr) || ! wfex || wfex->nChannels == 0) {
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        const WasapiSampleFormat sampleFmt = DetectSampleFormat(wfex);
        if (sampleFmt == WasapiSampleFormat::Unsupported) {
            if (! loggedUnsupportedFormat) {
                loggedUnsupportedFormat = true;
                LOG_ERROR("WasapiAudioAnalyzer: unsupported mix format tag=%u bits=%u (suppressing repeat logs)",
                          static_cast<unsigned>(wfex->wFormatTag),
                          static_cast<unsigned>(wfex->wBitsPerSample));
            }
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }
        loggedUnsupportedFormat = false;

        REFERENCE_TIME defPeriod = 100000; // 10 ms default
        REFERENCE_TIME minPeriod = 30000;
        (void)client->GetDevicePeriod(&defPeriod, &minPeriod);
        // Keep shared loopback buffer tight (~20 ms) for low latency while avoiding underruns.
        REFERENCE_TIME bufDuration = std::clamp<REFERENCE_TIME>(defPeriod * 2, 200000, 400000);

        hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, bufDuration, 0, wfex, nullptr);
        if (FAILED(hr)) {
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        hr = client->GetService(__uuidof(IAudioCaptureClient),
                                reinterpret_cast<void**>(&capture));
        if (FAILED(hr) || ! capture) {
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        hr = client->Start();
        if (FAILED(hr)) {
            LOG_ERROR("WasapiAudioAnalyzer: IAudioClient::Start failed hr=0x%08X", static_cast<unsigned>(hr));
            cleanup();
            WaitHighResOrStop(hStop, hTimer, 400.0);
            continue;
        }

        const uint32_t sampleRate = wfex->nSamplesPerSec > 0 ? wfex->nSamplesPerSec : 48000u;
        m_sampleRate.store(sampleRate, std::memory_order_relaxed);
        const uint32_t channels = wfex->nChannels;
        LOG_INFO("WasapiAudioAnalyzer: loopback active (%u Hz, %u ch, %s, buf=%.1fms)",
                 sampleRate,
                 channels,
                 SampleFormatName(sampleFmt),
                 static_cast<double>(bufDuration) / 10000.0);

        auto lastAnalyzeTime = std::chrono::steady_clock::now();
        auto lastPacketTime  = lastAnalyzeTime;

        bool loggedUnsupportedFormat = false;

    while (m_running.load()) {
            if (m_paused.load()) {
                WaitHighResOrStop(hStop, hTimer, 30.0);
                lastAnalyzeTime = std::chrono::steady_clock::now();
                lastPacketTime  = lastAnalyzeTime;
                continue;
            }

            if (deviceChanged.load(std::memory_order_acquire)) {
                LOG_INFO("WasapiAudioAnalyzer: default audio endpoint changed, reconnecting loopback");
                {
                    std::lock_guard<std::mutex> ringLock(m_ringMutex);
                    m_ringL.fill(0.0f);
                    m_ringR.fill(0.0f);
                    m_ringPos = 0;
                }
                break;
            }

            UINT32 packetLength = 0;
            hr                  = capture->GetNextPacketSize(&packetLength);
            if (FAILED(hr)) break;

            auto now = std::chrono::steady_clock::now();

            if (packetLength == 0) {
                // Only decay toward silence if WASAPI loopback has produced no packets for > 35 ms.
                double silentMs = std::chrono::duration<double, std::milli>(now - lastPacketTime).count();
                if (silentMs >= 35.0) {
                    float dt        = std::chrono::duration<float>(now - lastAnalyzeTime).count();
                    lastAnalyzeTime = now;
                    DecayTowardSilence(dt);
                    WaitHighResOrStop(hStop, hTimer, 16.0);
                } else {
                    WaitHighResOrStop(hStop, hTimer, 6.5);
                }
                continue;
            }

            // Drain all queued packets directly into the ring buffer, then analyze once.
            bool anySamples = false;
            bool allSilent  = true;
            while (packetLength > 0 && m_running.load()) {
                BYTE*  data      = nullptr;
                UINT32 numFrames = 0;
                DWORD  flags     = 0;

                hr = capture->GetBuffer(&data, &numFrames, &flags, nullptr, nullptr);
                if (FAILED(hr)) break;

                if (numFrames > 0) {
                    anySamples = true;
                    std::lock_guard<std::mutex> ringLock(m_ringMutex);
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            m_ringL[m_ringPos] = 0.0f;
                            m_ringR[m_ringPos] = 0.0f;
                            m_ringPos          = (m_ringPos + 1) % kWindowSize;
                        }
                    } else {
                        allSilent = false;
                        if (sampleFmt == WasapiSampleFormat::Float32) {
                            const auto* f = reinterpret_cast<const float*>(data);
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                float l            = f[i * channels];
                                float r            = (channels > 1) ? f[i * channels + 1] : l;
                                m_ringL[m_ringPos] = l;
                                m_ringR[m_ringPos] = r;
                                m_ringPos          = (m_ringPos + 1) % kWindowSize;
                            }
                        } else if (sampleFmt == WasapiSampleFormat::Pcm16) {
                            const auto*     s      = reinterpret_cast<const int16_t*>(data);
                            constexpr float kScale = 1.0f / 32768.0f;
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                float l            = static_cast<float>(s[i * channels]) * kScale;
                                float r            = (channels > 1) ? static_cast<float>(s[i * channels + 1]) * kScale : l;
                                m_ringL[m_ringPos] = l;
                                m_ringR[m_ringPos] = r;
                                m_ringPos          = (m_ringPos + 1) % kWindowSize;
                            }
                        } else if (sampleFmt == WasapiSampleFormat::Pcm24) {
                            constexpr float kScale      = 1.0f / 8388608.0f;
                            const std::size_t frameBytes = static_cast<std::size_t>(channels) * 3u;
                            auto readS24 = [](const BYTE* p) -> float {
                                int32_t v = (static_cast<int32_t>(p[0])) |
                                            (static_cast<int32_t>(p[1]) << 8) |
                                            (static_cast<int32_t>(static_cast<int8_t>(p[2])) << 16);
                                return static_cast<float>(v) * kScale;
                            };
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                const BYTE* base   = data + static_cast<std::size_t>(i) * frameBytes;
                                float       l      = readS24(base);
                                float       r      = (channels > 1) ? readS24(base + 3) : l;
                                m_ringL[m_ringPos] = l;
                                m_ringR[m_ringPos] = r;
                                m_ringPos          = (m_ringPos + 1) % kWindowSize;
                            }
                        } else if (sampleFmt == WasapiSampleFormat::Pcm32) {
                            const auto*     s      = reinterpret_cast<const int32_t*>(data);
                            constexpr float kScale = 1.0f / 2147483648.0f;
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                float l            = static_cast<float>(s[i * channels]) * kScale;
                                float r            = (channels > 1) ? static_cast<float>(s[i * channels + 1]) * kScale : l;
                                m_ringL[m_ringPos] = l;
                                m_ringR[m_ringPos] = r;
                                m_ringPos          = (m_ringPos + 1) % kWindowSize;
                            }
                        }
                    }
                }

                capture->ReleaseBuffer(numFrames);
                hr = capture->GetNextPacketSize(&packetLength);
                if (FAILED(hr)) break;
            }
            if (FAILED(hr)) break;

            if (anySamples) {
                now             = std::chrono::steady_clock::now();
                float dt        = std::chrono::duration<float>(now - lastAnalyzeTime).count();
                lastAnalyzeTime = now;
                lastPacketTime  = now;
                if (allSilent) {
                    DecayTowardSilence(dt);
                } else {
                    ComputeBandsFromWindow(dt);
                }
            }

            WaitHighResOrStop(hStop, hTimer, allSilent ? 16.0 : 6.5);
        }

        const bool wasDeviceChange = deviceChanged.load(std::memory_order_acquire);
        cleanup();
        if (m_running.load()) WaitHighResOrStop(hStop, hTimer, wasDeviceChange ? 25.0 : 250.0);
    }

    if (hTimer) CloseHandle(hTimer);
    if (comOk) CoUninitialize();
}

} // namespace lcdfusion_wpe
