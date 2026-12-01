// ---------------------------------------------------------------- live spectrum (Geral tab)
//
// What Windows is playing, measured: a loopback capture of the default output (the
// headphones in AAC/SBC, the FxSound output in LDAC) analysed with an FFT. Shown against
// each codec's limit (half its sample rate): it tells whether the music really has content
// up to where the codec reaches. It measures the source, not the earbuds' output.

#include <audioclient.h>
#include <complex>

namespace analyzer {

static const int N = 8192;                 // FFT size: ~5.9 Hz per bin at 48 kHz
static std::mutex m;
static std::vector<float> ring(N, 0.0f);   // mono, newest at ringPos
static size_t ringPos = 0;
static unsigned rate = 0;                  // capture rate (Windows' mix rate)
static std::atomic<bool> run{ false }, alive{ false };
static std::atomic<DWORD> lastAudio{ 0 };  // tick of the last non-silent buffer

static void Capture()
{
    init_apartment(apartment_type::multi_threaded);
    while (run) {
        com_ptr<IMMDeviceEnumerator> en;
        com_ptr<IMMDevice> dev;
        com_ptr<IAudioClient> client;
        com_ptr<IAudioCaptureClient> cap;
        WAVEFORMATEX *fmt = nullptr;
        LPWSTR devId = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put()))) ||
            FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, dev.put())) || FAILED(dev->GetId(&devId)) ||
            FAILED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void())) ||
            FAILED(client->GetMixFormat(&fmt)) ||
            FAILED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, fmt, nullptr)) ||
            FAILED(client->GetService(IID_PPV_ARGS(cap.put()))) || FAILED(client->Start())) {
            if (fmt) CoTaskMemFree(fmt);
            if (devId) CoTaskMemFree(devId);
            Sleep(1000);
            continue;
        }
        bool isFloat = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                       (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE *)fmt)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        int ch = fmt->nChannels, bytes = fmt->wBitsPerSample / 8;
        {
            std::lock_guard<std::mutex> lk(m);
            rate = fmt->nSamplesPerSec;
        }
        alive = true;
        std::wstring id = devId;
        CoTaskMemFree(devId);
        DWORD checked = GetTickCount();
        while (run) {
            UINT32 pkt = 0;
            if (FAILED(cap->GetNextPacketSize(&pkt)))
                break;   // device gone (codec switch): open the new default
            if (!pkt) {
                Sleep(5);
                if (GetTickCount() - checked > 1500) {   // default output changed?
                    checked = GetTickCount();
                    com_ptr<IMMDevice> d2;
                    LPWSTR id2 = nullptr;
                    bool changed = SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, d2.put())) &&
                                   SUCCEEDED(d2->GetId(&id2)) && id != id2;
                    if (id2) CoTaskMemFree(id2);
                    if (changed)
                        break;
                }
                continue;
            }
            BYTE *data;
            UINT32 frames;
            DWORD flags;
            if (cap->GetBuffer(&data, &frames, &flags, nullptr, nullptr) != S_OK)
                break;
            std::lock_guard<std::mutex> lk(m);
            bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            for (UINT32 f = 0; f < frames; f++) {
                float v = 0;
                if (!silent) {
                    for (int c = 0; c < ch && c < 2; c++) {
                        const BYTE *p = data + ((size_t)f * ch + c) * bytes;
                        v += isFloat ? *(const float *)p : bytes == 2 ? *(const int16_t *)p / 32768.0f : *(const int32_t *)p / 2147483648.0f;
                    }
                    v /= ch >= 2 ? 2 : 1;
                }
                ring[ringPos] = v;
                ringPos = (ringPos + 1) % N;
            }
            if (!silent)
                lastAudio = GetTickCount();
            cap->ReleaseBuffer(frames);
        }
        client->Stop();
        CoTaskMemFree(fmt);
        alive = false;
    }
}

static void Start()
{
    if (run.exchange(true))
        return;
    std::thread(Capture).detach();
}
static void Stop() { run = false; }

static void Fft(std::vector<std::complex<float>> &a)
{
    size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        float ang = -2 * 3.14159265f / len;
        std::complex<float> wl(cosf(ang), sinf(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<float> w(1);
            for (size_t k = 0; k < len / 2; k++) {
                std::complex<float> u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

// display: log-spaced bars from 20 Hz to 48 kHz (LDAC 96 kHz's limit), dBFS
static const int BARS = 72;
static const float F0 = 20.0f, F1 = 48000.0f;
static float bars[BARS];          // smoothed dB, -100 = nothing
static float topHz = 0;           // highest frequency with content (held)
static DWORD topAt = 0;
static bool ready = false;

static float BarHz(float i) { return F0 * powf(F1 / F0, i / BARS); }

static void Update()
{
    if (!ready) {
        for (float &b : bars)
            b = -100;
        ready = true;
    }
    std::vector<std::complex<float>> a(N);
    unsigned sr;
    {
        std::lock_guard<std::mutex> lk(m);
        sr = rate;
        for (int i = 0; i < N; i++) {
            float w = 0.5f - 0.5f * cosf(2 * 3.14159265f * i / (N - 1));   // Hann
            a[i] = ring[(ringPos + i) % N] * w;
        }
    }
    if (!sr)
        return;
    Fft(a);
    float binHz = (float)sr / N, norm = 2.0f / (N * 0.5f);   // Hann coherent gain 0.5
    float highest = 0;
    for (int i = 1; i < N / 2; i++) {
        float db = 20 * log10f(std::abs(a[i]) * norm + 1e-9f);
        if (db > -78 && i * binHz > 1000)
            highest = i * binHz;
    }
    for (int bIdx = 0; bIdx < BARS; bIdx++) {
        float lo = BarHz((float)bIdx), hi = BarHz(bIdx + 1.0f);
        float peak = -100;
        if (lo < sr / 2.0f) {
            int k0 = (int)(lo / binHz), k1 = (int)(hi / binHz);
            if (k1 <= k0)
                k1 = k0 + 1;
            for (int k = k0; k <= k1 && k < N / 2; k++)
                peak = fmaxf(peak, 20 * log10f(std::abs(a[k]) * norm + 1e-9f));
        }
        // fast attack, gentle fall
        bars[bIdx] = peak > bars[bIdx] ? peak : fmaxf(peak, bars[bIdx] - 2.5f);
    }
    if (highest >= topHz || GetTickCount() - topAt > 1500) {
        topHz = highest;
        topAt = GetTickCount();
    }
}

}  // namespace analyzer
