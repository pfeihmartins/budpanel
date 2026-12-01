// qcyble: talks to QCY earphones over their BLE control service (melobuds fork).
//
// Protocol from the QCY Android app 4.0.7 (com.qcymall.qcylibrary.QCYHeadsetClient), read
// statically with jadx:
//   service 0000A001-..., write 00001001-..., notify/read 00001002-...
//   frame   FF <len> { <cmd> <n> <data...> }...    (DataAnalyse.getSendData)
//   read    cmd FE, data = id of the value          (DataBean.getRequestDataCMD)
//   value   cmd <id>, n = 1, data = value           (QCYHeadsetClient.setSingleValue)
//   LDAC is single value 35 (DataBean.CMDID_LDAC).
//
//   qcyble scan [seconds]                 list BLE advertisers (read only)
//   qcyble read <ble-address> [id...]     ask for values (default: 35 = LDAC), print replies
//   qcyble ldac <ble-address> on|off      set LDAC (the only write this tool can make)
#include <windows.h>
#include <objbase.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::Advertisement;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;

static const guid kService{ 0x0000A001, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };
static const guid kWrite{ 0x00001001, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };
static const guid kNotify{ 0x00001002, 0x0000, 0x1000, { 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb } };

static std::string AddrText(uint64_t a)
{
    char b[18];
    snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", (unsigned)(a >> 40) & 255, (unsigned)(a >> 32) & 255,
             (unsigned)(a >> 24) & 255, (unsigned)(a >> 16) & 255, (unsigned)(a >> 8) & 255, (unsigned)a & 255);
    return b;
}

static uint64_t ParseAddr(const char *s)
{
    uint64_t a = 0;
    for (; *s; s++) {
        int v = (*s >= '0' && *s <= '9') ? *s - '0' : (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 : (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : -1;
        if (v >= 0)
            a = (a << 4) | (uint64_t)v;
    }
    return a;
}

static std::string Hex(const std::vector<uint8_t> &v)
{
    std::string s;
    char b[4];
    for (uint8_t x : v) {
        snprintf(b, sizeof b, "%02x ", x);
        s += b;
    }
    return s;
}

static std::vector<uint8_t> Frame(const std::vector<uint8_t> &body)
{
    std::vector<uint8_t> f{ 0xFF, (uint8_t)body.size() };
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

static int Scan(int seconds)
{
    struct Seen { std::string name; int16_t rssi; bool qcy; std::string uuids; std::string mfg; };
    std::map<uint64_t, Seen> seen;
    std::mutex m;
    BluetoothLEAdvertisementWatcher w;
    w.ScanningMode(BluetoothLEScanningMode::Active);
    w.Received([&](auto const &, BluetoothLEAdvertisementReceivedEventArgs const &e) {
        std::lock_guard<std::mutex> lk(m);
        Seen &s = seen[e.BluetoothAddress()];
        std::string n = to_string(e.Advertisement().LocalName());
        if (!n.empty())
            s.name = n;
        s.rssi = e.RawSignalStrengthInDBm();
        for (auto const &md : e.Advertisement().ManufacturerData()) {
            auto r = DataReader::FromBuffer(md.Data());
            std::vector<uint8_t> v(r.UnconsumedBufferLength());
            r.ReadBytes(v);
            char h[8];
            snprintf(h, sizeof h, "%04X:", md.CompanyId());
            std::string t = std::string(h) + Hex(v);
            if (s.mfg.find(t) == std::string::npos && s.mfg.size() < 400)
                s.mfg += "[" + t + "] ";
        }
        for (auto const &u : e.Advertisement().ServiceUuids()) {
            if (u == kService)
                s.qcy = true;
            wchar_t buf[40];
            StringFromGUID2(u, buf, 40);
            std::string t = to_string(hstring(buf));
            if (s.uuids.find(t) == std::string::npos)
                s.uuids += t + " ";
        }
    });
    w.Start();
    printf("scanning %d s...\n", seconds);
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    w.Stop();
    std::lock_guard<std::mutex> lk(m);
    for (auto &[a, s] : seen)
        printf("%s  %4d dBm  %-28s %s%s %s\n", AddrText(a).c_str(), s.rssi, s.name.c_str(), s.qcy ? "[QCY A001] " : "",
               s.uuids.c_str(), s.mfg.c_str());
    return 0;
}

static int Talk(uint64_t addr, const std::vector<std::vector<uint8_t>> &frames)
{
    auto dev = BluetoothLEDevice::FromBluetoothAddressAsync(addr).get();
    if (!dev) {
        printf("no BLE device %s (out of the case? not advertising?)\n", AddrText(addr).c_str());
        return 1;
    }
    printf("device: %s\n", to_string(dev.Name()).c_str());
    auto sr = dev.GetGattServicesForUuidAsync(kService, BluetoothCacheMode::Uncached).get();
    if (sr.Status() != GattCommunicationStatus::Success || sr.Services().Size() == 0) {
        printf("QCY service A001 not found (status %d)\n", (int)sr.Status());
        return 1;
    }
    auto svc = sr.Services().GetAt(0);
    auto wr = svc.GetCharacteristicsForUuidAsync(kWrite, BluetoothCacheMode::Uncached).get();
    auto nr = svc.GetCharacteristicsForUuidAsync(kNotify, BluetoothCacheMode::Uncached).get();
    if (wr.Characteristics().Size() == 0 || nr.Characteristics().Size() == 0) {
        printf("characteristics 1001/1002 not found\n");
        return 1;
    }
    auto wch = wr.Characteristics().GetAt(0), nch = nr.Characteristics().GetAt(0);
    nch.ValueChanged([](GattCharacteristic const &, GattValueChangedEventArgs const &e) {
        auto r = DataReader::FromBuffer(e.CharacteristicValue());
        std::vector<uint8_t> v(r.UnconsumedBufferLength());
        r.ReadBytes(v);
        printf("< %s\n", Hex(v).c_str());
    });
    auto cs = nch.WriteClientCharacteristicConfigurationDescriptorAsync(GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
    printf("notifications: %s\n", cs == GattCommunicationStatus::Success ? "on" : "failed");
    bool withResponse = (uint32_t)(wch.CharacteristicProperties() & GattCharacteristicProperties::Write) != 0;
    for (auto const &f : frames) {
        DataWriter dw;
        dw.WriteBytes(f);
        auto st = wch.WriteValueAsync(dw.DetachBuffer(), withResponse ? GattWriteOption::WriteWithResponse : GattWriteOption::WriteWithoutResponse).get();
        printf("> %s(%s)\n", Hex(f).c_str(), st == GattCommunicationStatus::Success ? "ok" : "write failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(800));
    }
    std::this_thread::sleep_for(std::chrono::seconds(2));
    dev.Close();
    return 0;
}

int main(int argc, char **argv)
{
    init_apartment();
    std::string cmd = argc > 1 ? argv[1] : "";
    try {
        if (cmd == "scan")
            return Scan(argc > 2 ? atoi(argv[2]) : 10);
        if (cmd == "read" && argc > 2) {
            std::vector<std::vector<uint8_t>> frames;
            if (argc == 3)
                frames.push_back(Frame({ 0xFE, 1, 35 }));
            for (int i = 3; i < argc; i++)
                frames.push_back(Frame({ 0xFE, 1, (uint8_t)atoi(argv[i]) }));
            return Talk(ParseAddr(argv[2]), frames);
        }
        if (cmd == "dual" && argc == 4) {   // dual-device connection (cmd 36): 1 on, 2 off; the earbuds reboot
            std::string v = argv[3];
            if (v != "on" && v != "off")
                return fprintf(stderr, "dual on|off\n"), 2;
            return Talk(ParseAddr(argv[2]), { Frame({ 0xFE, 1, 36 }), Frame({ 36, 1, (uint8_t)(v == "on" ? 1 : 2) }) });
        }
        if (cmd == "ldac" && argc == 4) {
            std::string v = argv[3];
            if (v != "on" && v != "off")
                return fprintf(stderr, "ldac on|off\n"), 2;
            uint8_t val = v == "on" ? 1 : 0;
            return Talk(ParseAddr(argv[2]), { Frame({ 0xFE, 1, 35 }), Frame({ 35, 1, val }), Frame({ 0xFE, 1, 35 }) });
        }
    } catch (hresult_error const &e) {
        printf("error 0x%08X: %s\n", (unsigned)e.code(), to_string(e.message()).c_str());
        return 1;
    }
    fprintf(stderr, "usage: qcyble scan [s] | read <addr> [id...] | ldac <addr> on|off\n");
    return 2;
}
