// qcytray: tray app for the QCY MeloBuds Pro on Windows (melobuds fork, user-mode route).
//
//  - icon in the notification area (QCY icon), tooltip with battery and codec;
//  - right click: the headphone settings the QCY phone app has (sent over the QCY BLE
//    service 0xA001, protocol read from the QCY Android app 4.0.7 with jadx) and the codec;
//  - left click: a small window to pick the codec (Windows AAC / Windows SBC / LDAC) and the
//    LDAC quality, with the live link status.
//
// Battery comes from the headphones' BLE advertisement (company 0x521C, no connection).
// Codec changes run usermode\codec-mode.ps1 elevated (UAC). In LDAC mode the radio belongs to
// our BTstack, so Windows BLE is gone and the headphone settings are unavailable until the
// codec goes back to Windows.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>

#include "headphones.h"
#include "version.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>
#include <deque>
#include <condition_variable>
#include <algorithm>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "windowsapp.lib")

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::Advertisement;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;

// ---------------------------------------------------------------- constants

// the earbuds: found among Windows' pairings (headphones.h); 0 until they are paired
static bool chooseOnOpen;
static std::atomic<bool> usingBaseus{false};
static constexpr wchar_t profileKey[] = L"Software\\qcydesktop";
static const wchar_t *ActiveModel() { return usingBaseus ? L"Baseus Bass EP10 Pro" : L"QCY MeloBuds Pro"; }
static std::atomic<uint64_t> g_addr{ 0 };
static const uint16_t kQcyCompany = 0x521C;
static const guid kService{ 0x0000A001, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };
static const guid kWrite{ 0x00001001, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };
static const guid kNotify{ 0x00001002, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };

// QCY single values (DataBean.CMDID_*) this model answers
enum : uint8_t {
    kLowLatency = 9,    // DIYANSHI: 1 on, 2 off
    kAnc = 23,          // ANCSETTING: mode, scene, value
    kToneVolume = 29,   // value, max
    kLdac = 35,         // 1 on, 2 off: on reboots the earbuds and turns dual connection off
    kDual = 36,         // dual-device connection: 1 on, 2 off: on reboots the earbuds and turns LDAC off
    kBalance = 22,      // 0..100, 50 centre
    kEq = 34,           // parametric EQ: index, master gain, 7-byte bands
    kWear = 44,         // PEIDAI: enable, music index, anc index[, tone]
};

#define WM_TRAY (WM_APP + 1)
#define WM_REFRESH (WM_APP + 2)
enum {
    ID_CODEC_AAC = 100, ID_CODEC_SBC, ID_CODEC_LDAC,
    ID_LDAC_HP, ID_LOWLAT, ID_WEAR,
    ID_ANC_ON, ID_ANC_TRANS, ID_ANC_OFF,
    ID_PANEL, ID_REFRESH, ID_STARTUP, ID_EXIT,
    ID_W_AAC = 200, ID_W_SBC, ID_W_LDAC, ID_W_QUALITY, ID_W_APPLY, ID_W_STATUS, ID_W_BATTERY,
};

// ---------------------------------------------------------------- state

struct State {
    std::mutex m;
    uint64_t bleAddr = 0;
    int left = -1, right = -1, box = -1;
    bool leftChg = false, rightChg = false, boxChg = false;
    DWORD lastAdv = 0;
    std::map<uint8_t, std::vector<uint8_t>> values;   // last read single values
    std::set<uint8_t> waiting;                       // ids whose reply is awaited
    std::vector<uint8_t> reportedNoise;
    std::condition_variable replied;
    bool busy = false;
    std::wstring note;
};
static State g;
static HWND g_hwnd, g_panel;
static HINSTANCE g_inst;
static NOTIFYICONDATAW g_nid{};
static std::wstring g_scripts;   // ...\usermode

static std::wstring ExeDir()
{
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    PathRemoveFileSpecW(p);
    return p;
}

// ---------------------------------------------------------------- system state (no admin)

static std::wstring RegString(HKEY root, const wchar_t *path, const wchar_t *name)
{
    wchar_t buf[256];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, path, name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS)
        return L"";
    return buf;
}

static bool RadioOnWinUsb()
{
    HKEY k;
    const wchar_t *base = L"SYSTEM\\CurrentControlSet\\Enum\\USB\\VID_8087&PID_0026";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, base, 0, KEY_READ, &k) != ERROR_SUCCESS)
        return false;
    bool winusb = false;
    wchar_t sub[256];
    for (DWORD i = 0;; i++) {
        DWORD n = 256;
        if (RegEnumKeyExW(k, i, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        std::wstring path = std::wstring(base) + L"\\" + sub;
        if (_wcsicmp(RegString(HKEY_LOCAL_MACHINE, path.c_str(), L"Service").c_str(), L"WINUSB") == 0)
            winusb = true;
    }
    RegCloseKey(k);
    return winusb;
}

static bool ProcessRunning(const wchar_t *exe)
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{ sizeof(e) };
    bool found = false;
    for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e))
        if (_wcsicmp(e.szExeFile, exe) == 0)
            found = true;
    CloseHandle(s);
    return found;
}

static bool AacEnabled()
{
    DWORD v = 1, size = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\BthA2dp\\Parameters",
                     L"BluetoothAacEnable", RRF_RT_REG_DWORD, nullptr, &v, &size) != ERROR_SUCCESS)
        return true;
    return v != 0;
}

enum class Codec { Aac, Sbc, Ldac };
static Codec CurrentCodec()
{
    if (RadioOnWinUsb() || ProcessRunning(L"ldacsvc-bt.exe"))
        return Codec::Ldac;
    return AacEnabled() ? Codec::Aac : Codec::Sbc;
}

static std::wstring ProgramData()
{
    wchar_t p[MAX_PATH];
    GetEnvironmentVariableW(L"ProgramData", p, MAX_PATH);
    return std::wstring(p) + L"\\LdacA2dp";
}

static std::string ReadFileA(const std::wstring &path)
{
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f)
        return "";
    std::string s;
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0)
        s.append(b, n);
    fclose(f);
    return s;
}

static std::string JsonField(const std::string &j, const char *name)
{
    std::string k = std::string("\"") + name + "\"";
    size_t p = j.find(k);
    if (p == std::string::npos)
        return "";
    p = j.find(':', p);
    if (p == std::string::npos)
        return "";
    p++;
    while (p < j.size() && (j[p] == ' ' || j[p] == '"'))
        p++;
    size_t e = p;
    while (e < j.size() && j[e] != ',' && j[e] != '"' && j[e] != '}')
        e++;
    return j.substr(p, e - p);
}

// live link status written every second by the service while it streams
static std::wstring LinkStatus()
{
    std::wstring path = ProgramData() + L"\\status\\" + HeadphonesAddrText(g_addr, L'-') + L".json";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
        return L"";
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t1{ a.ftLastWriteTime.dwLowDateTime, a.ftLastWriteTime.dwHighDateTime }, t2{ now.dwLowDateTime, now.dwHighDateTime };
    if (t2.QuadPart - t1.QuadPart > 50000000ull)   // older than 5 s: not streaming
        return L"";
    std::string j = ReadFileA(path);
    std::string rate = JsonField(j, "sampleRate"), kbps = JsonField(j, "bitrateKbps"), q = JsonField(j, "quality"),
                st = JsonField(j, "streaming");
    char b[160];
    snprintf(b, sizeof b, "%s %.1f kHz, %s kbps (%s)%s", JsonField(j, "codec").c_str(), atoi(rate.c_str()) / 1000.0,
             kbps.c_str(), q.c_str(), st == "true" ? "" : ", em pausa");
    return std::wstring(b, b + strlen(b));
}

// LDAC quality in settings.json (the service re-reads it every second)
static std::string QualitySetting()
{
    std::string j = ReadFileA(ProgramData() + L"\\settings.json");
    std::string q = JsonField(j, "quality"), a = JsonField(j, "adaptive");
    if (q.empty() || a == "true")
        return "Auto";
    return q;
}

static bool WriteQualitySetting(const std::string &choice)   // Auto, HQ, SQ, MQ
{
    std::string quality = choice == "Auto" ? "HQ" : choice;
    bool adaptive = choice == "Auto";
    char j[1024];
    snprintf(j, sizeof j,
             "{\n  \"devices\": {\n    \"%ls\": {\n      \"driver\": \"Ldac\",\n      \"codec\": \"LDAC\",\n"
             "      \"allowMono\": false,\n      \"allowStereo\": true,\n"
             "      \"rate44\": true, \"rate48\": true, \"rate88\": true, \"rate96\": true,\n"
             "      \"bits16\": true, \"bits24\": true,\n      \"channelMode\": \"Stereo\",\n"
             "      \"quality\": \"%s\",\n      \"adaptive\": %s,\n      \"holdSeconds\": 3\n    }\n  }\n}\n",
             HeadphonesAddrText(g_addr).c_str(), quality.c_str(), adaptive ? "true" : "false");
    CreateDirectoryW(ProgramData().c_str(), nullptr);
    FILE *f = _wfopen((ProgramData() + L"\\settings.json").c_str(), L"wb");
    if (!f)
        return false;
    fputs(j, f);
    fclose(f);
    return true;
}

// ---------------------------------------------------------------- BLE (worker threads, MTA)

static std::vector<uint8_t> Frame(std::initializer_list<uint8_t> body)
{
    std::vector<uint8_t> f{ 0xFF, (uint8_t)body.size() };
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

static void ParseReplies(const std::vector<uint8_t> &v)
{
    if (v.size() < 4 || v[0] != 0xFF)
        return;
    std::lock_guard<std::mutex> lk(g.m);
    for (size_t i = 2; i + 1 < v.size();) {
        uint8_t cmd = v[i], n = v[i + 1];
        if (i + 2 + n > v.size())
            break;
        g.values[cmd] = std::vector<uint8_t>(v.begin() + i + 2, v.begin() + i + 2 + n);
        if (cmd == kAnc) g.reportedNoise = g.values[cmd];
        g.waiting.erase(cmd);
        i += 2 + n;
    }
    g.replied.notify_all();
}

// ---- one BLE session to the earbuds, kept open between changes (BLE worker thread only)
//
// Opening a GATT link and finding the QCY service takes 1-3 s; doing it once and keeping it
// for a while makes each change take a fraction of a second. Released after background reads or a short idle interval,
// or when the earbuds drop it (the phone took them, case closed...).
struct BleSession {
    BluetoothLEDevice dev{ nullptr };
    GattCharacteristic wch{ nullptr }, nch{ nullptr };
    winrt::event_token token{};
    uint64_t addr = 0;
    bool withResponse = false;
    DWORD lastUse = 0;
};
static constexpr DWORD kBleIdleMs = 10000;
static BleSession s_ble;
static std::recursive_mutex s_bleUse;   // one user of s_ble at a time (worker, codec switch)

static void CloseSession()
{
    try {
        if (s_ble.nch)
            s_ble.nch.ValueChanged(s_ble.token);
        if (s_ble.dev)
            s_ble.dev.Close();
    } catch (...) {
    }
    s_ble = BleSession{};
}

static bool OpenSession(std::wstring &err)
{
    uint64_t addr;
    {
        std::lock_guard<std::mutex> lk(g.m);
        addr = g.bleAddr;
    }
    if (!addr)
        return err = L"fones não encontrados por BLE (feche o app QCY no celular)", false;
    if (s_ble.dev && s_ble.addr == addr && s_ble.dev.ConnectionStatus() == BluetoothConnectionStatus::Connected)
        return true;
    CloseSession();
    auto dev = BluetoothLEDevice::FromBluetoothAddressAsync(addr).get();
    if (!dev)
        return err = L"fones fora de alcance", false;
    // cached first (instant when Windows knows the layout), the device itself otherwise
    GattDeviceService svc{ nullptr };
    for (auto mode : { BluetoothCacheMode::Cached, BluetoothCacheMode::Uncached }) {
        auto sr = dev.GetGattServicesForUuidAsync(kService, mode).get();
        if (sr.Status() == GattCommunicationStatus::Success && sr.Services().Size()) {
            svc = sr.Services().GetAt(0);
            break;
        }
    }
    if (!svc) {
        dev.Close();
        return err = L"fones ocupados (feche o app QCY no celular)", false;
    }
    GattCharacteristic wch{ nullptr }, nch{ nullptr };
    for (auto mode : { BluetoothCacheMode::Cached, BluetoothCacheMode::Uncached }) {
        auto result = svc.GetCharacteristicsAsync(mode).get();
        if (result.Status() != GattCommunicationStatus::Success) continue;
        for (auto ch : result.Characteristics()) {
            if (ch.Uuid() == kWrite) wch = ch;
            if (ch.Uuid() == kNotify) nch = ch;
        }
        if (wch && nch) break;
        wch = nch = nullptr;
    }
    if (!wch) {
        dev.Close();
        return err = L"características QCY ausentes", false;
    }
    s_ble.token = nch.ValueChanged([](GattCharacteristic const &, GattValueChangedEventArgs const &e) {
        auto r = DataReader::FromBuffer(e.CharacteristicValue());
        std::vector<uint8_t> v(r.UnconsumedBufferLength());
        r.ReadBytes(v);
        ParseReplies(v);
    });
    if (nch.WriteClientCharacteristicConfigurationDescriptorAsync(GattClientCharacteristicConfigurationDescriptorValue::Notify).get() !=
        GattCommunicationStatus::Success) {
        nch.ValueChanged(s_ble.token);
        dev.Close();
        return err = L"fones ocupados (feche o app QCY no celular)", false;
    }
    s_ble.dev = dev;
    s_ble.wch = wch;
    s_ble.nch = nch;
    s_ble.addr = addr;
    s_ble.withResponse = (uint32_t)(wch.CharacteristicProperties() & GattCharacteristicProperties::Write) != 0;
    return true;
}

static bool WriteFrame(const std::vector<uint8_t> &f)
{
    DataWriter dw;
    dw.WriteBytes(f);
    auto st = s_ble.wch.WriteValueAsync(dw.DetachBuffer(),
                                        s_ble.withResponse ? GattWriteOption::WriteWithResponse : GattWriteOption::WriteWithoutResponse).get();
    return st == GattCommunicationStatus::Success;
}

static bool SingleNoiseChange(const std::vector<std::vector<uint8_t>> &frames)
{
    if (frames.size() != 1) return false;
    const auto &f = frames.front();
    return f.size() == 7 && f[0] == 0xff && f[1] == 5 && f[2] == kAnc && f[3] == 3;
}

// Sends the frames, then reads back the given ids and waits (briefly) for their replies.
static std::atomic<uint64_t> noiseRevision{0};
static bool Gatt(const std::vector<std::vector<uint8_t>> &frames, const std::vector<uint8_t> &readIds, std::wstring &err, uint64_t revision = 0)
{
    std::lock_guard<std::recursive_mutex> use(s_bleUse);
    for (int attempt = 0; attempt < 2; attempt++) {   // a stale link is reopened once
        if (!OpenSession(err))
            return false;
        bool ok = true;
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.reportedNoise.clear();
            g.waiting.clear();
            g.waiting.insert(readIds.begin(), readIds.end());
        }
        try {
            bool noiseConfirmed = false;
            for (auto const &f : frames) {
                ok = WriteFrame(f);
                if (!ok) break;
                if (SingleNoiseChange(frames) && readIds.size() == 1 && readIds.front() == kAnc) {
                    std::unique_lock<std::mutex> lk(g.m);
                    noiseConfirmed = g.replied.wait_for(lk, std::chrono::milliseconds(40), [&] {
                        return (revision && revision != noiseRevision.load()) ||
                               (g.waiting.empty() && g.reportedNoise.size() == 3 &&
                               std::equal(g.reportedNoise.begin(), g.reportedNoise.end(), f.begin() + 4));
                    });
                    if (revision && revision != noiseRevision.load()) {
                        g.waiting.clear();
                        s_ble.lastUse = GetTickCount();
                        return true; // The worker will send the newer mode next.
                    }
                    if (!noiseConfirmed) g.waiting.insert(kAnc);
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
            }
            for (size_t i = 0; ok && !noiseConfirmed && i < readIds.size(); ++i) {
                ok = WriteFrame(Frame({ 0xFE, 1, readIds[i] }));
                if (ok && i + 1 < readIds.size())
                    std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        } catch (...) {
            ok = false;
        }
        if (!ok) {
            CloseSession();
            continue;
        }
        std::unique_lock<std::mutex> lk(g.m);
        g.replied.wait_for(lk, std::chrono::milliseconds(1500), [&] {
            return g.waiting.empty() || (revision && revision != noiseRevision.load());
        });
        g.waiting.clear();
        s_ble.lastUse = GetTickCount();
        return true;
    }
    err = L"os fones não responderam por BLE";
    return false;
}
// ---- LDAC mode: the radio belongs to ldacsvc-bt, which relays BLE for us (btstack_sink.cpp)

static std::wstring ServiceBleFile() { return ProgramData() + L"\\status\\qcy.json"; }

// battery and settings from status\qcy.json (rewritten every 5 s while LDAC runs)
static bool LoadServiceBle(const std::string *reply = nullptr)
{
    std::wstring path = ServiceBleFile();
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
        return false;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER t1{ a.ftLastWriteTime.dwLowDateTime, a.ftLastWriteTime.dwHighDateTime }, t2{ now.dwLowDateTime, now.dwHighDateTime };
    if (t2.QuadPart - t1.QuadPart > 150000000ull)   // older than 15 s: LDAC not running
        return false;
    std::string j = reply ? *reply : ReadFileA(path);
    if (j.empty())
        return false;
    std::lock_guard<std::mutex> lk(g.m);
    if (JsonField(j, "found") == "true") {
        g.left = atoi(JsonField(j, "left").c_str());
        g.right = atoi(JsonField(j, "right").c_str());
        g.box = atoi(JsonField(j, "box").c_str());
        g.leftChg = JsonField(j, "leftChg") == "true";
        g.rightChg = JsonField(j, "rightChg") == "true";
        g.boxChg = JsonField(j, "boxChg") == "true";
    }
    size_t p = j.find("\"values\"");
    if (p != std::string::npos) {
        p = j.find('{', p);
        size_t e = j.find('}', p);
        // "35": "01", "23": "010500"
        while (p != std::string::npos && p < e) {
            size_t k1 = j.find('"', p + 1);
            if (k1 == std::string::npos || k1 > e)
                break;
            size_t k2 = j.find('"', k1 + 1), v1 = j.find('"', k2 + 1), v2 = j.find('"', v1 + 1);
            if (v2 == std::string::npos || v2 > e)
                break;
            int id = atoi(j.substr(k1 + 1, k2 - k1 - 1).c_str());
            std::string hex = j.substr(v1 + 1, v2 - v1 - 1);
            std::vector<uint8_t> v;
            for (size_t i = 0; i + 1 < hex.size(); i += 2)
                v.push_back((uint8_t)strtoul(hex.substr(i, 2).c_str(), nullptr, 16));
            g.values[(uint8_t)id] = v;
            p = v2;
        }
    }
    return true;
}

// hands the frames to ldacsvc-bt and waits for its answer
static bool ServiceBle(const std::vector<std::vector<uint8_t>> &frames, std::wstring &err)
{
    std::lock_guard<std::recursive_mutex> use(s_bleUse);
    static ULONGLONG last = 0;
    last = (std::max)(last + 1, GetTickCount64());
    std::string seq = std::to_string(last);
    std::string body = seq + "\n";
    for (auto const &f : frames) {
        char h[3];
        for (uint8_t b : f) {
            snprintf(h, sizeof h, "%02x", b);
            body += h;
        }
        body += "\n";
    }
    std::wstring req = ProgramData() + L"\\qcy-request.txt", tmp = req + L".tmp";
    FILE *f = _wfopen(tmp.c_str(), L"wb");
    if (!f)
        return err = L"não consegui pedir ao serviço LDAC", false;
    fputs(body.c_str(), f);
    fclose(f);
    MoveFileExW(tmp.c_str(), req.c_str(), MOVEFILE_REPLACE_EXISTING);
    for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < 25000; Sleep(60)) {
        std::string j = ReadFileA(ServiceBleFile());
        if (JsonField(j, "done") != seq)
            continue;
        LoadServiceBle(&j);
        std::string e = JsonField(j, "error");
        if (e.empty())
            return true;
        int n = MultiByteToWideChar(CP_UTF8, 0, e.c_str(), -1, nullptr, 0);
        err.assign(n ? n - 1 : 0, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, e.c_str(), -1, err.data(), n);
        return false;
    }
    return err = L"o serviço LDAC não respondeu", false;
}

// ---- settings changes: queued (no click is lost), applied by one worker, shown at once
//
// The panel shows a change immediately (the value is set locally); the worker sends it and
// reads back just what changed, so the earbuds' real state follows within a moment.
static std::mutex s_qm;
static std::condition_variable s_qcv;
static std::deque<std::vector<std::vector<uint8_t>>> s_queue;
static bool s_workerStarted = false;

static const uint8_t kAllIds[] = { kLdac, kDual, kLowLatency, kWear, kAnc, kToneVolume, kBalance, kEq };

static void BleWorker()
{
    init_apartment(apartment_type::multi_threaded);
    for (;;) {
        uint64_t revision;
        std::vector<std::vector<std::vector<uint8_t>>> jobs;
        {
            std::unique_lock<std::mutex> lk(s_qm);
            if (!s_qcv.wait_for(lk, std::chrono::milliseconds(kBleIdleMs), [] { return !s_queue.empty(); })) {
                lk.unlock();
                // Release the control link between bursts of user interaction.
                std::lock_guard<std::recursive_mutex> use(s_bleUse);
                if (s_ble.dev && GetTickCount() - s_ble.lastUse >= kBleIdleMs)
                    CloseSession();
                continue;
            }
            revision = noiseRevision.load();
            while (!s_queue.empty()) {   // everything clicked meanwhile goes in one go
                jobs.push_back(std::move(s_queue.front()));
                s_queue.pop_front();
            }
        }
        std::vector<std::vector<uint8_t>> frames;
        std::vector<uint8_t> ids;
        bool refresh = false;
        for (auto &j : jobs) {
            if (j.empty())
                refresh = true;
            for (auto &f : j) {
                frames.push_back(f);
                if (f.size() > 2 && f[2] != 0xFE && std::find(ids.begin(), ids.end(), f[2]) == ids.end())
                    ids.push_back(f[2]);
            }
        }
        if (refresh || ids.empty())
            ids.assign(std::begin(kAllIds), std::end(kAllIds));
        std::wstring err;
        bool ok;
        if (CurrentCodec() == Codec::Ldac) {
            ok = ServiceBle(frames, err);   // the LDAC service owns the radio
        } else {
            try {
                std::lock_guard<std::recursive_mutex> use(s_bleUse);
                ok = Gatt(frames, ids, err, SingleNoiseChange(frames) && !refresh ? revision : 0);
                if (frames.empty()) CloseSession();
            } catch (hresult_error const &e) {
                ok = false;
                err = L"erro BLE: " + std::wstring(e.message().c_str());
                std::lock_guard<std::recursive_mutex> use(s_bleUse);
                CloseSession();
            }
        }
        bool more;
        {
            std::lock_guard<std::mutex> lk(s_qm);
            more = !s_queue.empty();
        }
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.busy = more;
            g.note = ok ? L"" : err;
        }
        PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
    }
}

static void RunBle(std::vector<std::vector<uint8_t>> frames)
{
    if (usingBaseus) return;
    {
        // show it now: set the values locally, the read-back confirms (or corrects) them
        std::lock_guard<std::mutex> lk(g.m);
        for (auto &f : frames)
            if (f.size() >= 4 && f[0] == 0xFF && f[2] != 0xFE)
                g.values[f[2]] = std::vector<uint8_t>(f.begin() + 4, f.end());
        g.busy = true;
    }
    {
        std::lock_guard<std::mutex> lk(s_qm);
        if (SingleNoiseChange(frames)) ++noiseRevision;
        if (!s_queue.empty() && SingleNoiseChange(s_queue.back()) && SingleNoiseChange(frames))
            s_queue.back() = std::move(frames);
        else
            s_queue.push_back(std::move(frames));
        if (!s_workerStarted) {
            s_workerStarted = true;
            std::thread(BleWorker).detach();
        }
    }
    g.replied.notify_all();
    s_qcv.notify_one();
    PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
}
// Passive watch of the advertisements: battery and the headphones' BLE address.
static void StartAdvertisementWatch()
{
    std::thread([]() {
        init_apartment(apartment_type::multi_threaded);
        for (;;) {
            try {
                BluetoothLEAdvertisementWatcher w;
                w.ScanningMode(BluetoothLEScanningMode::Passive);
                w.Received([](auto const &, BluetoothLEAdvertisementReceivedEventArgs const &e) {
                    for (auto const &md : e.Advertisement().ManufacturerData()) {
                        if (md.CompanyId() != kQcyCompany)
                            continue;
                        auto r = DataReader::FromBuffer(md.Data());
                        std::vector<uint8_t> d(r.UnconsumedBufferLength());
                        r.ReadBytes(d);
                        if (d.size() < 17)
                            continue;
                        // Devicebind.refreshInfoFromAVData: classic MAC at 12 11 13 16 15 14
                        uint64_t mac = ((uint64_t)d[12] << 40) | ((uint64_t)d[11] << 32) | ((uint64_t)d[13] << 24) |
                                       ((uint64_t)d[16] << 16) | ((uint64_t)d[15] << 8) | d[14];
                        if (!g_addr || mac != g_addr)
                            continue;
                        bool changed;
                        {
                            std::lock_guard<std::mutex> lk(g.m);
                            int l = d[5] & 127, rr = d[6] & 127, b = d[7] & 127;
                            changed = l != g.left || rr != g.right || b != g.box || !g.bleAddr;
                            g.bleAddr = e.BluetoothAddress();
                            g.left = l; g.right = rr; g.box = b;
                            g.leftChg = (d[5] >> 7) && l > 0 && l <= 100;
                            g.rightChg = (d[6] >> 7) && rr > 0 && rr <= 100;
                            g.boxChg = d[7] >> 7;
                            g.lastAdv = GetTickCount();
                        }
                        if (changed)
                            PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
                    }
                });
                w.Start();
                // runs until the radio disappears (LDAC mode); then retry every 10 s
                while (w.Status() == BluetoothLEAdvertisementWatcherStatus::Started ||
                       w.Status() == BluetoothLEAdvertisementWatcherStatus::Created)
                    std::this_thread::sleep_for(std::chrono::seconds(5));
            } catch (...) {
            }
            std::this_thread::sleep_for(std::chrono::seconds(10));
        }
    }).detach();
}

// ---------------------------------------------------------------- codec switch (no UAC)
//
// The scheduled tasks "\QCY MeloBuds\Codec AAC|SBC|LDAC" (install-tray-tasks.ps1) run
// qcycodec.exe as LocalSystem and may be started by the signed-in user. The user-side part
// stays here: the FxSound app passes its endpoint on to the speakers, so it is closed while
// LDAC captures that endpoint and reopened afterwards. Apps keep playing to the FxSound
// endpoint the whole time, so they never notice the switch; only the radio hands over.

// ---- default output while LDAC runs
//
// LDAC captures the FxSound endpoint, so it has to be Windows' default output: the volume
// slider and the media keys act on the default, and apps that follow the default play there.
// The previous default (the headphones' own endpoint) comes back with AAC/SBC.

struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID kPolicyConfigClient = { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };

// id of the active render endpoint whose name contains `match` ("" = current default)
static std::wstring EndpointId(const wchar_t *match)
{
    com_ptr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(en.put()))))
        return L"";
    std::wstring found;
    if (!*match) {
        com_ptr<IMMDevice> d;
        LPWSTR id = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, d.put())) && SUCCEEDED(d->GetId(&id))) {
            found = id;
            CoTaskMemFree(id);
        }
        return found;
    }
    com_ptr<IMMDeviceCollection> all;
    UINT n = 0;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, all.put())))
        return L"";
    all->GetCount(&n);
    for (UINT i = 0; i < n && found.empty(); i++) {
        com_ptr<IMMDevice> d;
        com_ptr<IPropertyStore> ps;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(all->Item(i, d.put())) && SUCCEEDED(d->OpenPropertyStore(STGM_READ, ps.put())) &&
            SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && StrStrIW(v.pwszVal, match)) {
            LPWSTR id = nullptr;
            if (SUCCEEDED(d->GetId(&id))) {
                found = id;
                CoTaskMemFree(id);
            }
        }
        PropVariantClear(&v);
    }
    return found;
}

static bool SetDefaultOutput(const std::wstring &id)
{
    if (id.empty())
        return false;
    com_ptr<IPolicyConfig> pc;
    if (FAILED(CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), pc.put_void())))
        return false;
    bool ok = true;
    for (ERole r : { eConsole, eMultimedia, eCommunications })
        ok &= SUCCEEDED(pc->SetDefaultEndpoint(id.c_str(), r));
    return ok;
}

static std::wstring g_prevDefault;   // default output before LDAC
static int Value(uint8_t id, size_t idx = 0);

static std::atomic<int> g_switching{ -1 };   // target codec while switching, -1 otherwise
static std::wstring g_fxPath;                // FxSound app closed for LDAC, to reopen

static bool RunTask(const wchar_t *name)
{
    std::wstring cmd = std::wstring(L"schtasks.exe /run /tn \"\\QCY MeloBuds\\") + name + L"\"";
    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 10000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0;
}

static std::wstring CloseFxSound()
{
    std::wstring path;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{ sizeof(e) };
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, L"FxSound.exe") != 0)
            continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, e.th32ProcessID);
        if (!h)
            continue;
        wchar_t p[MAX_PATH];
        DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, p, &n))
            path = p;
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 2000);
        CloseHandle(h);
    }
    CloseHandle(snap);
    return path;
}

static void SwitchCodec(Codec c)
{
    if (usingBaseus || g_switching >= 0 || c == CurrentCodec())
        return;
    g_switching = (int)c;
    PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
    std::thread([c]() {
        auto done = [](const std::wstring &note) {
            {
                std::lock_guard<std::mutex> lk(g.m);
                g.note = note;
            }
            g_switching = -1;
            PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
        };
        init_apartment(apartment_type::multi_threaded);
        DWORD t0 = GetTickCount();
        if (c == Codec::Ldac) {
            // the headphones offer LDAC only with their own LDAC setting on: check it (and
            // turn it on) over Windows' BLE while the radio is still Windows'
            if (!RadioOnWinUsb()) {
                std::wstring err;
                bool ok = false;
                try {
                    ok = Gatt({}, { kLdac, kDual }, err);
                    // LDAC turns the dual connection off: remember it, to give it back afterwards
                    if (ok && Value(kLdac) != 1) {
                        DWORD was = Value(kDual) == 1;
                        RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\QCY MeloBuds", L"DualBeforeLdac", REG_DWORD, &was, sizeof was);
                    }
                    if (ok && Value(kLdac) != 1) {
                        ok = Gatt({ Frame({ kLdac, 1, 1 }) }, { kLdac }, err);
                        if (ok) {   // they reboot right away: the reply may not come
                            std::lock_guard<std::mutex> lk(g.m);
                            g.values[kLdac] = { 1 };
                        }
                    }
                } catch (...) {
                    ok = false;
                }
                if (!ok)   // their BLE side is busy (usually the phone's QCY app): LDAC may be off
                    return done(L"não deu para ligar o LDAC nos fones: feche o app QCY no celular");
                if (Value(kLdac) != 1)
                    return done(L"os fones não aceitaram ligar o LDAC");
            }
            {
                // our GATT link to the earbuds goes through Windows' radio: drop it before the swap
                std::lock_guard<std::recursive_mutex> use(s_bleUse);
                CloseSession();
            }
            std::wstring fx = CloseFxSound();
            if (!fx.empty())
                g_fxPath = fx;
            std::wstring fxId = EndpointId(L"FxSound"), cur = EndpointId(L"");
            if (fxId.empty())   // still named as the headphones from an earlier LDAC session
                fxId = EndpointId(L"MeloBuds Pro · LDAC");
            if (cur != fxId)
                g_prevDefault = cur;
            if (!SetDefaultOutput(fxId))
                return done(L"saída FxSound não encontrada: o LDAC precisa dela");
            if (!RunTask(L"Codec LDAC"))
                return done(L"tarefa \"Codec LDAC\" ausente: rode install-tray-tasks.ps1");
            while (GetTickCount() - t0 < 50000 && LinkStatus().empty())   // streaming status appears
                Sleep(250);
            return done(LinkStatus().empty() ? L"LDAC não conectou (fones ligados e fora do estojo?)" : L"");
        }
        // leaving LDAC: dual connection back on (the earbuds reboot with LDAC off), so the phone
        // can connect again; sent through the LDAC service while it still holds the radio
        DWORD dualWas = 0, sz = sizeof dualWas;
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\QCY MeloBuds", L"DualBeforeLdac", RRF_RT_REG_DWORD, nullptr, &dualWas, &sz);
        if (CurrentCodec() == Codec::Ldac && ProcessRunning(L"ldacsvc-bt.exe") && dualWas == 1) {
            std::wstring err;
            ServiceBle({ Frame({ kDual, 1, 1 }) }, err);   // the reboot drops the link: no reply expected
        }
        RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\QCY MeloBuds", L"DualBeforeLdac");
        if (!RunTask(c == Codec::Sbc ? L"Codec SBC" : L"Codec AAC"))
            return done(L"tarefa de codec ausente: rode install-tray-tasks.ps1");
        while (GetTickCount() - t0 < 50000 && (RadioOnWinUsb() || ProcessRunning(L"ldacsvc-bt.exe") || CurrentCodec() != c))
            Sleep(250);
        // the headphones' own endpoint is the default again once Windows has them back
        for (DWORD t1 = GetTickCount(); GetTickCount() - t1 < 60000; Sleep(500)) {
            std::wstring hp = EndpointId(L"MeloBuds");
            if (!hp.empty()) {
                SetDefaultOutput(!g_prevDefault.empty() && g_prevDefault != EndpointId(L"FxSound") ? g_prevDefault : hp);
                g_prevDefault.clear();
                break;
            }
        }
        if (!g_fxPath.empty() && !ProcessRunning(L"FxSound.exe")) {
            ShellExecuteW(nullptr, L"open", g_fxPath.c_str(), nullptr, nullptr, SW_SHOWMINNOACTIVE);
            g_fxPath.clear();
        }
        done(L"");
    }).detach();
}

// ---------------------------------------------------------------- startup (HKCU Run)

static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool StartupOn() { return !RegString(HKEY_CURRENT_USER, kRunKey, L"QCY MeloBuds").empty(); }
static void ToggleStartup()
{
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS)
        return;
    if (StartupOn()) {
        RegDeleteValueW(k, L"QCY MeloBuds");
    } else {
        wchar_t p[MAX_PATH];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        std::wstring v = std::wstring(L"\"") + p + L"\"";
        RegSetValueExW(k, L"QCY MeloBuds", 0, REG_SZ, (const BYTE *)v.c_str(), (DWORD)((v.size() + 1) * 2));
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------- texts

static std::wstring BatteryText()
{
    std::lock_guard<std::mutex> lk(g.m);
    if (g.left < 0)
        return L"bateria: aguardando os fones";
    auto one = [](int v, bool chg) {
        if (v <= 0 || v > 100)
            return std::wstring(L"--");
        return std::to_wstring(v) + L"%" + (chg ? L"\u26A1" : L"");
    };
    return L"Esquerdo " + one(g.left, g.leftChg) + L"   Direito " + one(g.right, g.rightChg);
}

static std::wstring CodecText(Codec c)
{
    switch (c) {
    case Codec::Ldac: return L"LDAC (até 96 kHz)";
    case Codec::Sbc: return L"Windows — SBC";
    default: return L"Windows — AAC";
    }
}

static int Value(uint8_t id, size_t idx)
{
    std::lock_guard<std::mutex> lk(g.m);
    auto it = g.values.find(id);
    if (it == g.values.end() || it->second.size() <= idx)
        return -1;
    return it->second[idx];
}

static HICON TrayIcon(int resource)
{
    return (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(resource), IMAGE_ICON,
                             GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
}

static void SetPanelTrayIcon(float progress)
{
    int frame = (int)(progress * 8.f + .5f);
    int resource = frame == 0 ? 2 : frame == 8 ? 3 : 10 + frame;
    HICON icon = TrayIcon(resource);
    if (!icon || icon == g_nid.hIcon) return;
    g_nid.hIcon = icon;
    auto update = g_nid;
    update.uFlags = NIF_ICON;
    Shell_NotifyIconW(NIM_MODIFY, &update);
}

#include "baseus.inc"

static void UpdateTip()
{
    Codec c = CurrentCodec();
    std::wstring tip = L"QCY MeloBuds Pro\n" + BatteryText() + L"\n" + CodecText(c);
    std::wstring link = LinkStatus();
    if (!link.empty())
        tip += L"\n" + link;
    if (usingBaseus) tip = std::wstring(ActiveModel()) + L"\n" + baseus::Snapshot().note;
    if (tip == g_nid.szTip) return;
    wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    auto update = g_nid;
    update.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &update);
}

// ---------------------------------------------------------------- right-click menu

static void ShowMenu()
{
    Codec c = CurrentCodec();
    bool ble = g_switching < 0;   // in LDAC mode the service relays BLE (ServiceBle)
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, L"QCY MeloBuds Pro");
    AppendMenuW(m, MF_STRING | MF_DISABLED, 0, BatteryText().c_str());
    std::wstring note;
    {
        std::lock_guard<std::mutex> lk(g.m);
        note = g.busy ? L"lendo os fones..." : g.note;
    }
    if (!note.empty())
        AppendMenuW(m, MF_STRING | MF_DISABLED, 0, note.c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    HMENU codec = CreatePopupMenu();
    AppendMenuW(codec, MF_STRING | (c == Codec::Aac ? MF_CHECKED : 0), ID_CODEC_AAC, L"Windows — AAC");
    AppendMenuW(codec, MF_STRING | (c == Codec::Sbc ? MF_CHECKED : 0), ID_CODEC_SBC, L"Windows — SBC");
    AppendMenuW(codec, MF_STRING | (c == Codec::Ldac ? MF_CHECKED : 0), ID_CODEC_LDAC, L"LDAC (até 96 kHz)");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)codec, (L"Codec: " + CodecText(c)).c_str());

    UINT dis = ble ? 0 : MF_GRAYED;
    HMENU anc = CreatePopupMenu();
    int ancMode = Value(kAnc);
    AppendMenuW(anc, MF_STRING | dis | (ancMode == 1 ? MF_CHECKED : 0), ID_ANC_ON, L"Cancelamento de ruído");
    AppendMenuW(anc, MF_STRING | dis | (ancMode == 3 ? MF_CHECKED : 0), ID_ANC_TRANS, L"Transparência");
    AppendMenuW(anc, MF_STRING | dis | (ancMode == 2 ? MF_CHECKED : 0), ID_ANC_OFF, L"Desligado");
    AppendMenuW(m, MF_POPUP | dis, (UINT_PTR)anc, L"Controle de ruído");
    AppendMenuW(m, MF_STRING | dis | (Value(kLowLatency) == 1 ? MF_CHECKED : 0), ID_LOWLAT, L"Modo jogo (baixa latência)");
    AppendMenuW(m, MF_STRING | dis | (Value(kWear) == 1 ? MF_CHECKED : 0), ID_WEAR, L"Detecção de uso (pausar ao tirar)");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_PANEL, L"Abrir painel de codec...");
    AppendMenuW(m, MF_STRING | dis, ID_REFRESH, L"Atualizar dos fones");
    AppendMenuW(m, MF_STRING | (StartupOn() ? MF_CHECKED : 0), ID_STARTUP, L"Iniciar com o Windows");
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Sair");

    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_hwnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, p.x, p.y, 0, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

#include "shortcuts.inc"
#include "panel.inc"
#include "traytip.inc"

// ---------------------------------------------------------------- main window

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    static UINT taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (msg == taskbarCreated) {
        trayTip::Close();
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        Shell_NotifyIconW(NIM_SETVERSION, &g_nid);
        return 0;
    }
    switch (msg) {
    case WM_HOTKEY: {
        int action = shortcuts::Lookup((int)wp);
        if (action >= 0 && panel::editingShortcut >= 0) {
            panel::FinishShortcut(shortcuts::bindings[action].chord);
            return 0;
        }
        if (action >= 0 && !panel::modal && g_switching < 0) {
            if (usingBaseus) {
                if (action < 3 || action == shortcuts::CycleNoise)
                    baseus::Request(action == shortcuts::CycleNoise ? 3 : (action + 1) % 3, true);
                return 0;
            }
            static const panel::Hit hits[] = { panel::hAncOn, panel::hAncTrans, panel::hAncOff,
                panel::hAac, panel::hSbc, panel::hLdac };
            if (action == shortcuts::CycleNoise) {
                int mode = Value(kAnc);
                action = mode == 1 ? 1 : mode == 3 ? 2 : 0;
            }
            panel::Click(hits[action]);
            trayTip::ShowShortcut(action);
        }
        return 0;
    }
    case WM_TRAY:
        if (LOWORD(lp) == WM_MOUSEMOVE || LOWORD(lp) == NIN_POPUPOPEN) {
            trayTip::Hover({(short)LOWORD(wp), (short)HIWORD(wp)}, LOWORD(lp) == NIN_POPUPOPEN);
            return 0;
        }
        if (LOWORD(lp) == NIN_POPUPCLOSE) {
            trayTip::CancelHover();
            if (trayTip::shortcutAction < 0) trayTip::Fade(false);
            return 0;
        }
        if (LOWORD(lp) == WM_CONTEXTMENU ||
            LOWORD(lp) == NIN_SELECT || LOWORD(lp) == NIN_KEYSELECT)
            trayTip::Close();
        // NOTIFYICON_VERSION_4: one click gives WM_LBUTTONUP and NIN_SELECT (and a right click
        // WM_RBUTTONUP and WM_CONTEXTMENU); react to one of each or the panel opens and closes
        if (LOWORD(lp) == WM_CONTEXTMENU)
            ShowTrayMenu();
        else if (LOWORD(lp) == NIN_SELECT || LOWORD(lp) == NIN_KEYSELECT) {
            panel::demo = false;   // a real click always shows the real battery
            ShowPanel();
        }
        return 0;
    case WM_APP + 9:   // --show
        panel::pinUntil = GetTickCount() + 4000;
        panel::demo = lp == 1;
        if (wp == 5)
            ShowPanelPage(4);
        else if (wp == 4)
            ShowTrayMenu();
        else
            ShowPanelPage((int)wp);
        return 0;
    case WM_APP + 23:
        if (usingBaseus && wp < 3) trayTip::ShowShortcut((int)((wp + 2) % 3));
        return 0;
    case WM_REFRESH:
        UpdateTip();
        if (trayTip::window) InvalidateRect(trayTip::window, nullptr, FALSE);
        PanelRefresh();
        return 0;
    case WM_TIMER:
        if (wp == trayTip::hoverTimer) { trayTip::HoverTick(); return 0; }
        if (!g_addr)   // paired meanwhile?
            g_addr = FindHeadphones();
        LoadServiceBle();   // LDAC mode: battery from the service
        UpdateTip();
        if (trayTip::window) InvalidateRect(trayTip::window, nullptr, FALSE);
        PanelRefresh();
        return 0;
    case WM_COMMAND: {
        switch (LOWORD(wp)) {
        case ID_CODEC_AAC: SwitchCodec(Codec::Aac); break;
        case ID_CODEC_SBC: SwitchCodec(Codec::Sbc); break;
        case ID_CODEC_LDAC: SwitchCodec(Codec::Ldac); break;
        case ID_LOWLAT: panel::Click(panel::hGame); break;
        case ID_WEAR: panel::Click(panel::hWear); break;
        case ID_ANC_ON: panel::Click(panel::hAncOn); break;
        case ID_ANC_TRANS: panel::Click(panel::hAncTrans); break;
        case ID_ANC_OFF: panel::Click(panel::hAncOff); break;
        case ID_PANEL: ShowPanel(); break;
        case ID_REFRESH: RunBle({}); break;
        case ID_STARTUP: ToggleStartup(); break;
        case ID_EXIT: DestroyWindow(h); break;
        }
        return 0;
    }
    case WM_DESTROY:
        trayTip::Close();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\QcyMeloBudsTray");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // qcytray.exe --codec ldac|aac|sbc: asks the running copy to switch, as the panel does
        int argc = 0;
        LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        // qcytray.exe --show panel|som|settings|menu: opens it in the running copy (checks)
        if (argc >= 3 && _wcsicmp(argv[1], L"--show") == 0) {
            WPARAM what = _wcsicmp(argv[2], L"atalhos") == 0 ? 5 : _wcsicmp(argv[2], L"menu") == 0 ? 4 : _wcsicmp(argv[2], L"settings") == 0 ? 3 : _wcsicmp(argv[2], L"som") == 0 ? 1 : 0;
            if (HWND w = FindWindowExW(HWND_MESSAGE, nullptr, L"QcyTrayWnd", nullptr))
                PostMessageW(w, WM_APP + 9, what, argc >= 4 && _wcsicmp(argv[3], L"demo") == 0);
        }
        if (argc >= 3 && _wcsicmp(argv[1], L"--codec") == 0) {
            UINT id = _wcsicmp(argv[2], L"ldac") == 0 ? ID_CODEC_LDAC : _wcsicmp(argv[2], L"sbc") == 0 ? ID_CODEC_SBC : ID_CODEC_AAC;
            if (HWND w = FindWindowExW(HWND_MESSAGE, nullptr, L"QcyTrayWnd", nullptr))
                PostMessageW(w, WM_COMMAND, id, 0);
        }
        return 0;
    }
    DWORD model = 0, bytes = sizeof(model);
    chooseOnOpen = RegGetValueW(HKEY_CURRENT_USER, profileKey, L"ActiveModel", RRF_RT_REG_DWORD, nullptr, &model, &bytes) != ERROR_SUCCESS;
    usingBaseus = model == 1;
    g_inst = inst;
    g_addr = FindHeadphones();
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // WIC for the panel logo

    // scripts: <exe>\..\..\usermode when run from build\..., or next to the exe
    std::wstring d = ExeDir();
    for (std::wstring c : { d, d + L"\\..\\..\\usermode", d + L"\\..\\usermode" }) {
        if (PathFileExistsW((c + L"\\codec-mode.ps1").c_str())) {
            wchar_t full[MAX_PATH];
            GetFullPathNameW(c.c_str(), MAX_PATH, full, nullptr);
            g_scripts = full;
            break;
        }
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"QcyTrayWnd";
    RegisterClassW(&wc);
    WNDCLASSW pc{};
    pc.lpfnWndProc = PanelProc;
    pc.hInstance = inst;
    pc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    pc.lpszClassName = L"QcyTrayPanel";
    RegisterClassW(&pc);
    WNDCLASSW mc{};
    mc.lpfnWndProc = trayMenu::Proc;
    mc.hInstance = inst;
    mc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    mc.lpszClassName = L"QcyTrayMenu";
    RegisterClassW(&mc);
    mc.lpfnWndProc = trayTip::Proc;
    mc.lpszClassName = L"QcyTrayTip";
    RegisterClassW(&mc);
    g_hwnd = CreateWindowExW(0, L"QcyTrayWnd", L"QCY MeloBuds", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);

    shortcuts::Load();
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = TrayIcon(2);
    wcscpy_s(g_nid.szTip, ActiveModel());
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_nid.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &g_nid);

    SetTimer(g_hwnd, 1, 5000, nullptr);
    StartAdvertisementWatch();
    // AAC is the default: a radio left in LDAC mode with nothing running (Windows restarted
    // during an LDAC session) gives no Bluetooth at all, so it goes back to Windows now.
    if (RadioOnWinUsb() && !ProcessRunning(L"ldacsvc-bt.exe") && !ProcessRunning(L"qcycodec.exe"))
        SwitchCodec(Codec::Aac);
    // first read of the headphone settings once the advertisement gave the BLE address
    std::thread([]() {
        for (int i = 0; i < 30; i++) {
            {
                std::lock_guard<std::mutex> lk(g.m);
                if (g.bleAddr)
                    break;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (!g.bleAddr || std::all_of(std::begin(kAllIds), std::end(kAllIds),
                    [](uint8_t id) { return g.values.count(id) != 0; })) return;
        }
        if (CurrentCodec() != Codec::Ldac)
            RunBle({});
    }).detach();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(single);
    return 0;
}
