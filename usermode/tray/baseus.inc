#include <winrt/Windows.Devices.Enumeration.h>
#include <memory>

// Baseus Bass EP10 Pro only. GATT identifiers and noise-mode fields are from
// the model-specific public b4s profile (8fd9ff98), based on Baseus Android.
namespace baseus {
enum class Feature : uint8_t { None, Game = 0x23, Spatial = 0x42, Ldac = 0x74, Gesture = 0x21 };
struct Edit {
    Feature feature = Feature::None;
    int value = 0, layout = 0, side = 0;
};
struct Extras {
    int game = -1, spatial = -1, ldac = -1, caseLevel = -1;
    int gesture[4][2] = {{-1,-1},{-1,-1},{-1,-1},{-1,-1}};
    int Read(const Edit &edit) const {
        switch (edit.feature) {
        case Feature::Game: return game;
        case Feature::Spatial: return spatial;
        case Feature::Ldac: return ldac;
        case Feature::Gesture: return gesture[edit.layout][edit.side];
        default: return -1;
        }
    }
};
struct State {
    Extras extras;
    int mode = -1, parameter = -1;
    int left = -1, right = -1;
    bool leftCharging = false, rightCharging = false;
    bool busy = false;
    const wchar_t *status = L"Aguardando fone";
    bool warning = false;
    std::wstring note = L"Consulte o fone para ler o modo atual.";
};
static State state;
static std::mutex stateLock;
static State Snapshot() { std::lock_guard<std::mutex> lock(stateLock); return state; }

struct Reply {
    Extras extras;
    std::mutex lock;
    std::condition_variable ready;
    int mode = -1, parameter = -1;
    int left = -1, right = -1;
    bool leftCharging = false, rightCharging = false;
    bool awaiting = false;
};
static bool ExchangeConfirmed(int wanted, const State &result) { return wanted >= 0 && wanted == result.mode; }
static bool IsEp10(const hstring &name)
{
    for (auto alias : {L"Baseus Bass EP10 Pro", L"Bass EP10 Pro", L"EP10 Pro", L"Baseus EP10 Pro"})
        if (!_wcsicmp(name.c_str(), alias)) return true;
    return false;
}

// The paired audio endpoint and the advertised LE control endpoint can have different addresses.
static BluetoothLEDevice DiscoverControl(State &result)
{
    struct Scan {
        std::mutex lock;
        std::condition_variable ready;
        std::map<uint64_t, BluetoothAddressType> matches;
    };
    auto scan = std::make_shared<Scan>();
    BluetoothLEAdvertisementWatcher watcher;
    watcher.ScanningMode(BluetoothLEScanningMode::Active);
    auto token = watcher.Received(auto_revoke, [scan](auto const &, auto const &event) {
        if (!IsEp10(event.Advertisement().LocalName())) return;
        std::lock_guard<std::mutex> lock(scan->lock);
        scan->matches[event.BluetoothAddress()] = event.BluetoothAddressType();
        scan->ready.notify_one();
    });
    watcher.Start();
    std::unique_lock<std::mutex> lock(scan->lock);
    scan->ready.wait_for(lock, std::chrono::seconds(8), [&]{ return !scan->matches.empty(); });
    if (!scan->matches.empty())
        scan->ready.wait_for(lock, std::chrono::milliseconds(400), [&]{ return scan->matches.size() > 1; });
    auto matches = scan->matches;
    lock.unlock();
    watcher.Stop();
    if (matches.size() != 1) {
        result.status = matches.empty() ? L"Fone não encontrado" : L"Vários fones";
        result.note = matches.empty() ? L"Aproxime o EP10 Pro e atualize os dados." : L"Mais de um EP10 Pro por perto.";
        return nullptr;
    }
    auto [address, type] = *matches.begin();
    return BluetoothLEDevice::FromBluetoothAddressAsync(address, type).get();
}

static void Exchange(int &wanted, State &result, int parameter, Edit edit)
{
    using namespace Windows::Devices::Enumeration;
    auto devices = DeviceInformation::FindAllAsync(BluetoothLEDevice::GetDeviceSelectorFromPairingState(true)).get();
    BluetoothLEDevice phone{nullptr};
    for (auto const &item : devices) {
        if (!IsEp10(item.Name())) continue;
        if (phone) { result.status = L"Vários fones"; result.note = L"Mais de um EP10 Pro pareado."; return; }
        phone = BluetoothLEDevice::FromIdAsync(item.Id()).get();
    }
    result.status = L"Falha de conexão";
    result.note = L"Reconecte o fone e atualize os dados.";
    if (!phone) phone = DiscoverControl(result);
    if (!phone) return;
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
        if (opcode != 0x33) {
            const auto n = reader.UnconsumedBufferLength();
            if (!n) return;
            int v = reader.ReadByte();
            std::lock_guard<std::mutex> guard(reply->lock);
            auto &extra = reply->extras;
            if (opcode == 0x23 && n == 1 && v <= 1) extra.game = v;
            else if (opcode == 0x74 && n == 1 && v <= 1) extra.ldac = v;
            else if (opcode == 0x42 && n <= 2 && v <= 3) extra.spatial = v;
            else if (opcode == 0x27 && n == 2 && v <= 100) extra.caseLevel = v;
            else if (opcode == 0x21 && n == 3 && v < 4) {
                extra.gesture[v][0] = reader.ReadByte();
                extra.gesture[v][1] = reader.ReadByte();
            } else return;
            reply->ready.notify_one();
            return;
        }
        if (opcode != 0x33 || reader.UnconsumedBufferLength() < 2) return;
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
    if (observed.first >= 0 && edit.feature != Feature::None) {
        uint8_t opcode = static_cast<uint8_t>(edit.feature);
        auto value = static_cast<uint8_t>(edit.value);
        if (edit.feature == Feature::Gesture) {
            write({0xba, 0x22, static_cast<uint8_t>(edit.layout),
                   static_cast<uint8_t>(edit.side == 0 ? value : 0xff),
                   static_cast<uint8_t>(edit.side == 1 ? value : 0xff)});
        } else {
            write({0xba, static_cast<uint8_t>(opcode + 1), value});
        }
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
    if (observed.first >= 0) {
        try {
            for (uint8_t op : {0x23, 0x42, 0x74, 0x27}) write({0xba, op});
            for (uint8_t layout = 0; layout < 4; ++layout) write({0xba, 0x21, layout});
            std::unique_lock<std::mutex> guard(reply->lock);
            reply->ready.wait_for(guard, std::chrono::milliseconds(650), [&] {
                const auto &e = reply->extras;
                for (const auto &pair : e.gesture) if (pair[0] < 0) return false;
                return e.game >= 0 && e.spatial >= 0 && e.ldac >= 0 && e.caseLevel >= 0 &&
                       (edit.feature == Feature::None || e.Read(edit) == edit.value);
            });
        } catch (const hresult_error &) {}
        std::lock_guard<std::mutex> guard(reply->lock);
        result.extras = reply->extras;
    }
    result.mode = observed.first;
    result.parameter = observed.second;
    result.status = result.mode >= 0 ? L"Dados atualizados" : L"Sem resposta";
    result.note = result.mode < 0 ? L"O fone não respondeu à consulta." :
                  wanted >= 0 && (wanted != result.mode || (parameter >= 0 && parameter != result.parameter)) ? L"O fone informou outro ajuste." : L"Modo confirmado pelo fone.";
    if (result.mode >= 0 && (edit.feature != Feature::None || wanted >= 0)) {
        bool confirmed = edit.feature != Feature::None ? result.extras.Read(edit) == edit.value :
                         wanted == result.mode && (parameter < 0 || parameter == result.parameter);
        result.status = confirmed ? L"Ajuste aplicado" : L"Ajuste pendente";
        result.warning = !confirmed;
        result.note = confirmed ? L"Ajuste confirmado pelo fone." : L"O fone não confirmou o ajuste. Atualize os dados.";
    }
}
static void Request(int wanted, bool shortcut = false, int parameter = -1, Edit edit = {})
{
    { std::lock_guard<std::mutex> guard(stateLock);
      if (state.busy) return;
      state.busy = true;
      state.status = wanted >= 0 || edit.feature != Feature::None ? L"Aplicando ajuste…" : L"Consultando fone…";
      state.note = state.status; }
    std::thread([wanted, shortcut, parameter, edit]() mutable {
        State result;
        try { init_apartment(apartment_type::multi_threaded); Exchange(wanted, result, parameter, edit); }
        catch (...) { result.status = L"Falha de conexão"; result.note = L"Falha no Bluetooth. Tente atualizar."; }
        std::lock_guard<std::mutex> guard(stateLock);
        state = result;
        if (shortcut && ExchangeConfirmed(wanted, result)) PostMessageW(g_hwnd, WM_APP + 23, result.mode, 0);
        PostMessageW(g_hwnd, WM_REFRESH, 0, 0);
    }).detach();
}
}
