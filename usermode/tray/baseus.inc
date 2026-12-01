#include <winrt/Windows.Devices.Enumeration.h>
#include <memory>

// Baseus Bass EP10 Pro only. GATT identifiers and noise-mode fields are from
// the model-specific public b4s profile (8fd9ff98), based on Baseus Android.
namespace baseus {
struct State {
    int mode = -1, parameter = -1;
    int left = -1, right = -1;
    bool leftCharging = false, rightCharging = false;
    bool busy = false;
    std::wstring note = L"Consulte o fone para ler o modo atual.";
};
static State state;
static std::mutex stateLock;
static State Snapshot() { std::lock_guard<std::mutex> lock(stateLock); return state; }

struct Reply {
    std::mutex lock;
    std::condition_variable ready;
    int mode = -1, parameter = -1;
    int left = -1, right = -1;
    bool leftCharging = false, rightCharging = false;
    bool awaiting = false;
};
static bool ExchangeConfirmed(int wanted, const State &result) { return wanted >= 0 && wanted == result.mode; }
static void Exchange(int &wanted, State &result, int parameter)
{
    using namespace Windows::Devices::Enumeration;
    auto devices = DeviceInformation::FindAllAsync(BluetoothLEDevice::GetDeviceSelectorFromPairingState(true)).get();
    BluetoothLEDevice phone{nullptr};
    for (auto const &item : devices) {
        auto name = item.Name();
        if (_wcsicmp(name.c_str(), L"Baseus Bass EP10 Pro") && _wcsicmp(name.c_str(), L"Bass EP10 Pro") &&
            _wcsicmp(name.c_str(), L"EP10 Pro") && _wcsicmp(name.c_str(), L"Baseus EP10 Pro")) continue;
        if (phone) { result.note = L"Mais de um EP10 Pro pareado."; return; }
        phone = BluetoothLEDevice::FromIdAsync(item.Id()).get();
    }
    if (!phone) { result.note = L"Pareie o EP10 Pro no Bluetooth do Windows."; return; }
    auto services = phone.GetGattServicesForUuidAsync(guid(L"53527aa4-29f7-ae11-4e74-997334782568"), BluetoothCacheMode::Uncached).get();
    if (services.Status() != GattCommunicationStatus::Success || !services.Services().Size()) {
        result.note = L"Serviço indisponível. Reconecte o fone."; return;
    }
    auto svc = services.Services().GetAt(0);
    auto characteristic = [&](const wchar_t *id) {
        auto list = svc.GetCharacteristicsForUuidAsync(guid(id), BluetoothCacheMode::Uncached).get();
        if (list.Status() != GattCommunicationStatus::Success || !list.Characteristics().Size())
            throw hresult_error(E_FAIL);
        return list.Characteristics().GetAt(0);
    };
    auto tx = characteristic(L"ee684b1a-1e9b-ed3e-ee55-f894667e92ac");
    auto rx = characteristic(L"654b749c-e37f-ae1f-ebab-40ca133e3690");
    auto reply = std::make_shared<Reply>();
    auto token = rx.ValueChanged(auto_revoke, [reply](auto const &, GattValueChangedEventArgs const &args) {
        auto reader = DataReader::FromBuffer(args.CharacteristicValue());
        if (reader.UnconsumedBufferLength() < 2 || reader.ReadByte() != 0xaa) return;
        auto opcode = reader.ReadByte();
        if (opcode == 0x02 && reader.UnconsumedBufferLength() == 4) {
            unsigned left = reader.ReadByte(), leftSide = reader.ReadByte();
            unsigned right = reader.ReadByte(), rightSide = reader.ReadByte();
            if (leftSide != 0 || rightSide != 1 || (left & 127) > 100 || (right & 127) > 100) return;
            std::lock_guard<std::mutex> lock(reply->lock);
            reply->left = left & 127; reply->right = right & 127;
            reply->leftCharging = (left & 128) != 0; reply->rightCharging = (right & 128) != 0;
            reply->ready.notify_one();
            return;
        }
        if (opcode != 0x33 || reader.UnconsumedBufferLength() < 4) return;
        int mode = reader.ReadByte(), parameter = reader.ReadByte();
        if (mode > 2) return;
        std::lock_guard<std::mutex> lock(reply->lock);
        if (!reply->awaiting) return;
        reply->mode = mode;
        reply->parameter = parameter;
        reply->ready.notify_one();
    });
    if (rx.WriteClientCharacteristicConfigurationDescriptorAsync(GattClientCharacteristicConfigurationDescriptorValue::Notify).get() != GattCommunicationStatus::Success)
        throw hresult_error(E_FAIL);
    auto write = [&](std::vector<uint8_t> bytes) {
        DataWriter writer;
        writer.WriteBytes(bytes);
        auto option = (tx.CharacteristicProperties() & GattCharacteristicProperties::Write) != GattCharacteristicProperties::None
                    ? GattWriteOption::WriteWithResponse : GattWriteOption::WriteWithoutResponse;
        if (tx.WriteValueAsync(writer.DetachBuffer(), option).get() != GattCommunicationStatus::Success)
            throw hresult_error(E_FAIL);
    };
    auto query = [&]() {
        { std::lock_guard<std::mutex> guard(reply->lock); reply->mode = -1; reply->awaiting = true; }
        write({0xba, 0x33});
        std::unique_lock<std::mutex> guard(reply->lock);
        reply->ready.wait_for(guard, std::chrono::seconds(3), [&]{return reply->mode >= 0;});
        reply->awaiting = false;
        return std::make_pair(reply->mode, reply->parameter);
    };
    auto observed = query();
    if (wanted == 3 && observed.first >= 0) wanted = (observed.first + 1) % 3;
    bool changeScene = wanted == 1 && parameter >= 0 && observed.second != parameter;
    if (observed.first >= 0 && wanted >= 0 && (observed.first != wanted || changeScene)) {
        write({0xba, 0x34, static_cast<uint8_t>(wanted), static_cast<uint8_t>(wanted == 1 ? (parameter >= 0 ? parameter : 104) : 255)});
        observed = query();
    }
    if (observed.first >= 0) {
        // Battery is optional. A failed battery read must not discard a confirmed ANC response.
        try {
            write({0xba, 0x02});
            std::unique_lock<std::mutex> guard(reply->lock);
            reply->ready.wait_for(guard, std::chrono::milliseconds(350), [&]{ return reply->left >= 0; });
            result.left = reply->left; result.right = reply->right;
            result.leftCharging = reply->leftCharging; result.rightCharging = reply->rightCharging;
        } catch (const hresult_error &) {}
    }
    result.mode = observed.first;
    result.parameter = observed.second;
    result.note = result.mode < 0 ? L"O fone não respondeu à consulta." :
                  wanted >= 0 && (wanted != result.mode || (parameter >= 0 && parameter != result.parameter)) ? L"O fone informou outro ajuste." : L"Modo confirmado pelo fone.";
}
static void Request(int wanted, bool shortcut = false, int parameter = -1)
{
    { std::lock_guard<std::mutex> guard(stateLock);
      if (state.busy) return;
      state.busy = true; state.note = L"Consultando o EP10 Pro…"; }
    std::thread([wanted, shortcut, parameter]() mutable {
        State result;
        try { init_apartment(apartment_type::multi_threaded); Exchange(wanted, result, parameter); }
        catch (...) { result.note = L"Falha no Bluetooth. Tente atualizar."; }
        std::lock_guard<std::mutex> guard(stateLock);
        state = result;
        if (shortcut && ExchangeConfirmed(wanted, result)) PostMessageW(g_hwnd, WM_APP + 23, result.mode, 0);
        PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
    }).detach();
}
}
