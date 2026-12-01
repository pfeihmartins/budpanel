// Global shortcuts are owned by the tray message window and saved per Windows user.
namespace shortcuts {
enum { CycleNoise = 6 };
struct Binding {
    const wchar_t *name, *label;
    DWORD chord = 0;
    int registered = 0;
};
static Binding bindings[] = {
    { L"Anc", L"Cancelamento de ruído" }, { L"Transparency", L"Transparência" },
    { L"Normal", L"Modo normal" }, { L"AAC", L"Codec AAC" },
    { L"SBC", L"Codec SBC" }, { L"LDAC", L"Codec LDAC" },
    { L"CycleNoise", L"Alternar os três modos de ruído" }
};
static constexpr wchar_t path[] = L"Software\\qcydesktop\\Shortcuts";
static bool Register(int id, DWORD chord)
{
    UINT flags = HIBYTE(chord);
    UINT mods = ((flags & HOTKEYF_ALT) ? MOD_ALT : 0) |
                ((flags & HOTKEYF_CONTROL) ? MOD_CONTROL : 0) |
                ((flags & HOTKEYF_SHIFT) ? MOD_SHIFT : 0);
    return mods && LOBYTE(chord) && RegisterHotKey(g_hwnd, id, mods | MOD_NOREPEAT, LOBYTE(chord));
}
static void Load()
{
    for (int i = 0; i < _countof(bindings); ++i) {
        auto &b = bindings[i];
        DWORD size = sizeof(b.chord);
        if (RegGetValueW(HKEY_CURRENT_USER, path, b.name, RRF_RT_REG_DWORD,
                         nullptr, &b.chord, &size) == ERROR_SUCCESS && Register(100 + i, b.chord))
            b.registered = 100 + i;
    }
}
static int Lookup(int id)
{
    for (int i = 0; id && i < _countof(bindings); ++i)
        if (bindings[i].registered == id) return i;
    return -1;
}
static const wchar_t *Save(int i, DWORD chord)
{
    auto &b = bindings[i];
    if (chord == b.chord && (!chord || b.registered)) return nullptr;
    int id = b.registered == 100 + i ? 200 + i : 100 + i;
    if (chord && !Register(id, chord)) return L"Combinação indisponível. Tente outra.";
    if (RegSetKeyValueW(HKEY_CURRENT_USER, path, b.name, REG_DWORD, &chord, sizeof(chord)) != ERROR_SUCCESS) {
        if (chord) UnregisterHotKey(g_hwnd, id);
        return L"Não foi possível salvar. Tente novamente.";
    }
    if (b.registered) UnregisterHotKey(g_hwnd, b.registered);
    b.registered = chord ? id : 0;
    b.chord = chord;
    return nullptr;
}
static std::wstring Label(DWORD chord)
{
    if (!chord) return L"Definir";
    UINT vk = LOBYTE(chord), mods = HIBYTE(chord);
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    wchar_t key[64]{};
    GetKeyNameTextW((scan << 16) | ((mods & HOTKEYF_EXT) ? (1 << 24) : 0), key, _countof(key));
    std::wstring label;
    if (mods & HOTKEYF_CONTROL) label += L"Ctrl + ";
    if (mods & HOTKEYF_ALT) label += L"Alt + ";
    if (mods & HOTKEYF_SHIFT) label += L"Shift + ";
    return label + key;
}
}
