// qcycodec: switches the MeloBuds codec fast, natively (melobuds fork, user-mode route).
//
//   qcycodec ldac   radio -> WinUSB (live), then runs ldacsvc-bt until another codec is chosen
//   qcycodec aac    stops ldacsvc-bt, radio -> Intel driver, BthA2dp AAC allowed
//   qcycodec sbc    same, AAC off (BluetoothAacEnable = 0)
//
// Runs as LocalSystem from the tasks "\QCY MeloBuds\Codec ..." (install-tray-tasks.ps1), which
// the signed-in user may start, so qcytray.exe switches without a UAC prompt. Same steps as
// radio-mode.ps1 / codec-mode.ps1, without PowerShell start-up, Add-Type or a full PnP scan.
// Needs the Intel Smart Sound Bluetooth offload off (offload-mode.ps1 -Mode Off).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <tlhelp32.h>
#include <shlwapi.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>

#include <cstdio>
#include <string>
#include "headphones.h"
#include <vector>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")

static const wchar_t kRadioHwid[] = L"USB\\VID_8087&PID_0026";
// the earbuds (headphones.h): "AA:BB:CC:DD:EE:FF" and "AABBCCDDEEFF", set in wmain
static std::wstring kAddr, kAddrHex;
static std::wstring g_root;   // melobuds-ldac (development tree)
// Where the pieces are. Installed (package\Install.ps1): everything next to qcycodec.exe, in
// "<dir>\firmware" and "<dir>\driver"; logs in %ProgramData%\LdacA2dp\logs. Otherwise the
// development tree, as the build scripts lay it out.
static std::wstring g_exeDir;
static bool g_installed = false;
static std::wstring LdacsvcPath() { return g_installed ? g_exeDir + L"\\ldacsvc-bt.exe" : g_root + L"\\build\\cmake\\ldacsvc-bt.exe"; }
static std::wstring FirmwareDir() { return g_installed ? g_exeDir + L"\\firmware" : g_root + L"\\build\\firmware"; }
static std::wstring WinUsbInf() { return g_installed ? g_exeDir + L"\\driver\\IntelBtWinUsb.inf" : g_root + L"\\usermode\\winusb-intel\\IntelBtWinUsb.inf"; }
static std::wstring TrayExe() { return g_installed ? g_exeDir + L"\\qcytray.exe" : g_root + L"\\build\\tray\\qcytray.exe"; }
static std::wstring LogDir();
static std::wstring g_ldacOutputId;   // endpoint id of the LDAC output (renamed while LDAC runs), for ldacsvc-bt
static FILE *g_log;

static void Log(const wchar_t *fmt, ...)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t msg[600];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);
    fwprintf(stdout, L"%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, msg);
    if (g_log) {
        fwprintf(g_log, L"%02d:%02d:%02d.%03d [qcycodec] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, msg);
        fflush(g_log);
    }
}

static std::wstring DataDir()
{
    wchar_t p[MAX_PATH];
    GetEnvironmentVariableW(L"ProgramData", p, MAX_PATH);
    return std::wstring(p) + L"\\LdacA2dp";
}

// ---------------------------------------------------------------- the radio devnode

struct Radio {
    HDEVINFO set = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA dev{ sizeof(SP_DEVINFO_DATA) };
    std::wstring id;
    ~Radio() { if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set); }
};

static bool FindRadio(Radio &r)
{
    r.set = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (r.set == INVALID_HANDLE_VALUE)
        return false;
    for (DWORD i = 0; SetupDiEnumDeviceInfo(r.set, i, &r.dev); i++) {
        wchar_t ids[1024] = {};
        if (!SetupDiGetDeviceRegistryPropertyW(r.set, &r.dev, SPDRP_HARDWAREID, nullptr, (PBYTE)ids, sizeof(ids) - 4, nullptr))
            continue;
        for (wchar_t *p = ids; *p; p += wcslen(p) + 1)
            if (_wcsnicmp(p, kRadioHwid, wcslen(kRadioHwid)) == 0) {
                wchar_t inst[512];
                SetupDiGetDeviceInstanceIdW(r.set, &r.dev, inst, 512, nullptr);
                r.id = inst;
                return true;
            }
    }
    return false;
}

static std::wstring RadioService(Radio &r)
{
    wchar_t s[128] = {};
    SetupDiGetDeviceRegistryPropertyW(r.set, &r.dev, SPDRP_SERVICE, nullptr, (PBYTE)s, sizeof(s) - 2, nullptr);
    return s;
}

// Installs the compatible driver from one INF whose provider matches (and version, if given).
static bool InstallFromInf(Radio &r, const std::wstring &inf, const wchar_t *provider, const wchar_t *version, bool &reboot)
{
    SP_DEVINSTALL_PARAMS_W p{ sizeof(p) };
    SetupDiGetDeviceInstallParamsW(r.set, &r.dev, &p);
    p.Flags |= DI_ENUMSINGLEINF;
    p.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    wcsncpy_s(p.DriverPath, inf.c_str(), _TRUNCATE);
    if (!SetupDiSetDeviceInstallParamsW(r.set, &r.dev, &p) || !SetupDiBuildDriverInfoList(r.set, &r.dev, SPDIT_COMPATDRIVER)) {
        Log(L"driver list from %s failed (0x%08X)", inf.c_str(), GetLastError());
        return false;
    }
    bool ok = false;
    SP_DRVINFO_DATA_W d{ sizeof(d) };
    for (DWORD i = 0; SetupDiEnumDriverInfoW(r.set, &r.dev, SPDIT_COMPATDRIVER, i, &d); i++) {
        if (_wcsicmp(d.ProviderName, provider) != 0)
            continue;
        if (version && *version) {
            wchar_t v[64];
            swprintf_s(v, L"%u.%u.%u.%u", (unsigned)(d.DriverVersion >> 48), (unsigned)(d.DriverVersion >> 32) & 0xFFFF,
                       (unsigned)(d.DriverVersion >> 16) & 0xFFFF, (unsigned)d.DriverVersion & 0xFFFF);
            if (wcscmp(v, version) != 0)
                continue;
        }
        BOOL rb = FALSE;
        ok = DiInstallDevice(nullptr, r.set, &r.dev, &d, 0, &rb) != FALSE;
        reboot = rb != FALSE;
        if (!ok)
            Log(L"DiInstallDevice failed (0x%08X)", GetLastError());
        break;
    }
    SetupDiDestroyDriverInfoList(r.set, &r.dev, SPDIT_COMPATDRIVER);
    return ok;
}

static bool NeedsRestart(const std::wstring &id)
{
    DEVINST di;
    ULONG status = 0, problem = 0;
    if (CM_Locate_DevNodeW(&di, (DEVINSTID_W)id.c_str(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS)
        return false;
    CM_Get_DevNode_Status(&status, &problem, di, 0);
    return (status & DN_NEED_RESTART) != 0;
}

// ---------------------------------------------------------------- services, processes

static bool ServiceCtl(const wchar_t *name, bool start)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE s = scm ? OpenServiceW(scm, name, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS) : nullptr;
    bool ok = false;
    if (s) {
        SERVICE_STATUS st{};
        if (start)
            StartServiceW(s, 0, nullptr);
        else
            ControlService(s, SERVICE_CONTROL_STOP, &st);
        DWORD want = start ? SERVICE_RUNNING : SERVICE_STOPPED;
        for (int i = 0; i < 100; i++) {   // up to 10 s
            if (QueryServiceStatus(s, &st) && st.dwCurrentState == want) {
                ok = true;
                break;
            }
            Sleep(100);
        }
        CloseServiceHandle(s);
    }
    if (scm)
        CloseServiceHandle(scm);
    return ok;
}

// Windows audio holds the headphones' endpoint: stop it for the driver change. Services that
// depend on it (AarSvc, Realtek's RtkAudioUniversalService, midisrv...) have to stop first,
// or the SCM refuses to stop Audiosrv (ERROR_DEPENDENT_SERVICES_RUNNING) and the swap is
// vetoed by audiodg. The ones that were running are started again afterwards.
static std::vector<std::wstring> g_stoppedDeps;

static void PauseAudio()
{
    g_stoppedDeps.clear();
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    SC_HANDLE aeb = scm ? OpenServiceW(scm, L"AudioEndpointBuilder", SERVICE_ENUMERATE_DEPENDENTS) : nullptr;
    if (aeb) {
        DWORD need = 0, count = 0;
        EnumDependentServicesW(aeb, SERVICE_ACTIVE, nullptr, 0, &need, &count);
        std::vector<BYTE> buf(need + 16);
        // listed so that each one comes before what it depends on: the order to stop them
        if (EnumDependentServicesW(aeb, SERVICE_ACTIVE, (LPENUM_SERVICE_STATUSW)buf.data(), (DWORD)buf.size(), &need, &count)) {
            auto *e = (LPENUM_SERVICE_STATUSW)buf.data();
            for (DWORD i = 0; i < count; i++)
                g_stoppedDeps.push_back(e[i].lpServiceName);
        }
        CloseServiceHandle(aeb);
    }
    if (scm)
        CloseServiceHandle(scm);
    for (auto &s : g_stoppedDeps)
        if (!ServiceCtl(s.c_str(), false))
            Log(L"could not stop %s", s.c_str());
    if (!ServiceCtl(L"AudioEndpointBuilder", false))
        Log(L"could not stop AudioEndpointBuilder");
}

static void ResumeAudio()
{
    ServiceCtl(L"Audiosrv", true);   // starts AudioEndpointBuilder too
    for (auto it = g_stoppedDeps.rbegin(); it != g_stoppedDeps.rend(); ++it)
        if (_wcsicmp(it->c_str(), L"Audiosrv") != 0)
            ServiceCtl(it->c_str(), true);
}

static int KillProcess(const wchar_t *exe)
{
    int n = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{ sizeof(e) };
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, exe) != 0)
            continue;
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, e.th32ProcessID);
        if (h) {
            TerminateProcess(h, 0);
            WaitForSingleObject(h, 3000);
            CloseHandle(h);
            n++;
        }
    }
    CloseHandle(snap);
    return n;
}

static bool ProcessRunning(const wchar_t *exe)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W e{ sizeof(e) };
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e))
        found |= _wcsicmp(e.szExeFile, exe) == 0;
    CloseHandle(snap);
    return found;
}

// ---------------------------------------------------------------- radio-previous.json (radio-mode.ps1)

static std::wstring JsonValue(const std::string &j, const char *key)
{
    std::string k = std::string("\"") + key + "\"";
    size_t p = j.find(k);
    if (p == std::string::npos)
        return L"";
    p = j.find('"', j.find(':', p) + 1);
    size_t e = j.find('"', p + 1);
    std::string v = j.substr(p + 1, e - p - 1);
    return std::wstring(v.begin(), v.end());
}

static bool PreviousDriver(std::wstring &inf, std::wstring &provider, std::wstring &version)
{
    FILE *f = _wfopen((DataDir() + L"\\radio-previous.json").c_str(), L"rb");
    if (!f)
        return false;
    std::string j;
    char b[2048];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0)
        j.append(b, n);
    fclose(f);
    if (j.size() >= 3 && (unsigned char)j[0] == 0xEF)
        j = j.substr(3);   // UTF-8 BOM
    inf = JsonValue(j, "Inf");
    provider = JsonValue(j, "Provider");
    version = JsonValue(j, "Version");
    return !inf.empty() && !provider.empty();
}

// ---------------------------------------------------------------- the switches

// A driver change right after the previous one meets the radio still settling (firmware
// reboot, the Windows stack reconnecting): PnP then blocks for good on the swap. So every
// swap waits until the last one is 15 s old and the radio's devnode has started.
static std::wstring LastSwapFile() { return DataDir() + L"\\last-radio-swap.txt"; }

static bool RadioReady(Radio &r)
{
    ULONGLONG last = 0;
    if (FILE *f = _wfopen(LastSwapFile().c_str(), L"rb")) {
        fscanf(f, "%llu", &last);
        fclose(f);
    }
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULONGLONG t = ((ULONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime) / 10000000ull;   // s
    if (last && t < last + 15) {
        Log(L"last radio swap %llu s ago: waiting", t - last);
        Sleep((DWORD)(last + 15 - t) * 1000);
    }
    for (int i = 0; i < 100; i++) {   // up to 20 s for the devnode to start
        DEVINST di;
        ULONG status = 0, problem = 0;
        if (CM_Locate_DevNodeW(&di, (DEVINSTID_W)r.id.c_str(), CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS &&
            CM_Get_DevNode_Status(&status, &problem, di, 0) == CR_SUCCESS && (status & DN_STARTED))
            return true;
        Sleep(200);
    }
    Log(L"radio not started (a previous change still pending?): not touching it");
    return false;
}

static void MarkSwap()
{
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    if (FILE *f = _wfopen(LastSwapFile().c_str(), L"wb")) {
        fprintf(f, "%llu", ((ULONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime) / 10000000ull);
        fclose(f);
    }
}

static int ToLdacRadio(Radio &r)   // 0 ok, 1 failed, 2 vetoed (Intel driver back)
{
    if (_wcsicmp(RadioService(r).c_str(), L"WINUSB") == 0)
        return 0;
    if (!RadioReady(r))
        return 1;
    MarkSwap();
    std::wstring inf = WinUsbInf();
    PauseAudio();
    Log(L"audio paused");
    // DiInstallDevice can block for good when the Windows stack is still settling on the
    // radio (a switch right after the previous one): audio must come back regardless.
    struct Job { Radio *r; std::wstring inf; bool reboot = false, ok = false; };   // r: not a copy (it owns the device set)
    auto *job = new Job{ &r, inf };
    HANDLE th = CreateThread(nullptr, 0, [](void *p) -> DWORD {
        auto *j = (Job *)p;
        j->ok = InstallFromInf(*j->r, j->inf, L"melobuds-ldac (local)", nullptr, j->reboot);
        return 0;
    }, job, 0, nullptr);
    bool finished = WaitForSingleObject(th, 20000) == WAIT_OBJECT_0;
    CloseHandle(th);
    ResumeAudio();
    if (!finished) {
        Log(L"radio switch still pending after 20 s: audio resumed, the switch goes on in the background");
        // job leaks on purpose: the thread may still write to it
        for (int i = 0; i < 100 && _wcsicmp(RadioService(r).c_str(), L"WINUSB") != 0; i++)
            Sleep(200);
        return _wcsicmp(RadioService(r).c_str(), L"WINUSB") == 0 ? 0 : 1;
    }
    bool ok = job->ok, reboot = job->reboot;
    delete job;
    Log(L"radio -> WinUSB: %s%s", ok ? L"ok" : L"failed", reboot ? L" (restart requested)" : L"");
    if (ok && (reboot || NeedsRestart(r.id))) {
        // vetoed: put the Intel driver back so nothing is left half done
        std::wstring pinf, prov, ver;
        if (PreviousDriver(pinf, prov, ver)) {
            bool rb;
            InstallFromInf(r, L"C:\\Windows\\INF\\" + pinf, prov.c_str(), ver.c_str(), rb);
        }
        Log(L"switch vetoed: Intel driver restored");
        return 2;
    }
    return ok ? 0 : 1;
}

static bool ToWindowsRadio(Radio &r)
{
    if (_wcsicmp(RadioService(r).c_str(), L"WINUSB") != 0)
        return true;
    std::wstring inf, prov, ver;
    if (!PreviousDriver(inf, prov, ver)) {
        Log(L"no radio-previous.json: run radio-mode.ps1 -Mode Ldac once");
        return false;
    }
    if (!RadioReady(r))
        return false;
    MarkSwap();
    bool reboot = false;
    bool ok = InstallFromInf(r, L"C:\\Windows\\INF\\" + inf, prov.c_str(), ver.c_str(), reboot);
    Log(L"radio -> %s %s: %s", prov.c_str(), ver.c_str(), ok ? L"ok" : L"failed");
    return ok;
}

static void SetAac(bool on)
{
    const wchar_t *key = L"SYSTEM\\CurrentControlSet\\Services\\BthA2dp\\Parameters";
    DWORD cur = 1, size = sizeof(cur);
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"BluetoothAacEnable", RRF_RT_REG_DWORD, nullptr, &cur, &size);
    DWORD want = on ? 1 : 0;
    if (cur == want)
        return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"BluetoothAacEnable", 0, REG_DWORD, (const BYTE *)&want, sizeof(want));
        RegCloseKey(k);
    }
    Log(L"BluetoothAacEnable = %u", want);
    // renegotiate: restart the headphones' A2DP devnode
    HDEVINFO set = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    SP_DEVINFO_DATA dev{ sizeof(dev) };
    for (DWORD i = 0; set != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInfo(set, i, &dev); i++) {
        wchar_t inst[512];
        SetupDiGetDeviceInstanceIdW(set, &dev, inst, 512, nullptr);
        if (!StrStrIW(inst, L"{0000110B") || !StrStrIW(inst, kAddrHex.c_str()))
            continue;
        PauseAudio();
        SP_PROPCHANGE_PARAMS pc{};
        pc.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        pc.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        pc.StateChange = DICS_PROPCHANGE;
        pc.Scope = DICS_FLAG_GLOBAL;
        SetupDiSetClassInstallParamsW(set, &dev, &pc.ClassInstallHeader, sizeof(pc));
        BOOL ok = SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set, &dev);
        ResumeAudio();
        Log(L"A2DP restarted: %s", ok ? L"ok" : L"failed");
    }
    if (set != INVALID_HANDLE_VALUE)
        SetupDiDestroyDeviceInfoList(set);
}

static int RunLdacsvc()
{
    if (ProcessRunning(L"ldacsvc-bt.exe")) {
        Log(L"ldacsvc-bt already runs");
        return 0;
    }
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t logName[64];
    swprintf_s(logName, L"session-%04d%02d%02d-%02d%02d%02d.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring log = LogDir() + L"\\" + logName;
    std::wstring exe = LdacsvcPath();
    std::wstring cmd = L"\"" + exe + L"\" --sink btstack --address " + kAddr + L" --source \"loopback:" + (g_ldacOutputId.empty() ? std::wstring(L"FxSound") : g_ldacOutputId) + L"\" --firmware \"" + FirmwareDir() + L"\"";
    if (GetFileAttributesW((DataDir() + L"\\hci-dump.on").c_str()) != INVALID_FILE_ATTRIBUTES)   // debugging aid
        cmd += L" --hci-dump \"" + LogDir() + L"\\" + std::wstring(logName).substr(0, wcslen(logName) - 4) + L".pklg\"";
    SECURITY_ATTRIBUTES sa{ sizeof(sa), nullptr, TRUE };
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    STARTUPINFOW si{ sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = out;
    PROCESS_INFORMATION pi{};
    Log(L"ldacsvc-bt -> %s", log.c_str());
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        Log(L"cannot start ldacsvc-bt (0x%08X)", GetLastError());
        CloseHandle(out);
        return 1;
    }
    // ldacsvc-bt lives as long as this process: ending the task (schtasks /end) ends it too
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) {
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(out);
    WaitForSingleObject(pi.hProcess, INFINITE);   // until another codec is chosen
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    Log(L"ldacsvc-bt ended (%u)", code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 0;
}

// ---------------------------------------------------------------- the LDAC output's name
//
// LDAC plays through the FxSound driver's virtual output (the FxSound app itself is closed).
// While LDAC runs, that output is shown as the headphones: name "Fones de ouvido", device
// "QCY MeloBuds Pro · LDAC", the tray app's icon. The original values are kept in
// %ProgramData%\LdacA2dp\ldac-output.txt and put back with AAC/SBC.

struct __declspec(uuid("f8679f50-850a-41cf-9c72-430f290290c8")) IPolicyConfig : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL fxStore, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL fxStore, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
static const CLSID kPolicyConfigClient = { 0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 } };
// the endpoint's own name ("Alto-falantes"), its device's name ("FxSound Audio Enhancer"), its icon
static const PROPERTYKEY kEpName = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 2 };
static const PROPERTYKEY kEpDevice = { { 0xb3f8fa53, 0x0004, 0x438e, { 0x90, 0x03, 0x51, 0xa4, 0x6e, 0x13, 0x9b, 0xfc } }, 6 };
static const PROPERTYKEY kEpIcon = { { 0x259abffc, 0x50a7, 0x47ce, { 0xaf, 0x08, 0x68, 0xc9, 0xa7, 0xd7, 0x33, 0x66 } }, 12 };

static std::wstring GetStr(IPolicyConfig *pc, const std::wstring &id, const PROPERTYKEY &k)
{
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring s;
    if (SUCCEEDED(pc->GetPropertyValue(id.c_str(), FALSE, k, &v)) && v.vt == VT_LPWSTR)
        s = v.pwszVal;
    PropVariantClear(&v);
    return s;
}

static bool SetStr(IPolicyConfig *pc, const std::wstring &id, const PROPERTYKEY &k, const std::wstring &s)
{
    PROPVARIANT v;
    if (FAILED(InitPropVariantFromString(s.c_str(), &v)))
        return false;
    HRESULT hr = pc->SetPropertyValue(id.c_str(), FALSE, k, &v);
    PropVariantClear(&v);
    return SUCCEEDED(hr);
}

static void NameLdacOutput(bool ldac)
{
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = nullptr;
    IPolicyConfig *pc = nullptr;
    std::wstring saved = DataDir() + L"\\ldac-output.txt";
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
        SUCCEEDED(CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig), (void **)&pc))) {
        if (ldac) {
            // the FxSound render endpoint, found by its device name
            IMMDeviceCollection *all = nullptr;
            UINT n = 0;
            std::wstring id;
            if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all)))
                all->GetCount(&n);
            for (UINT i = 0; i < n && id.empty(); i++) {
                IMMDevice *d = nullptr;
                LPWSTR did = nullptr;
                if (SUCCEEDED(all->Item(i, &d)) && SUCCEEDED(d->GetId(&did))) {
                    if (StrStrIW(GetStr(pc, did, kEpDevice).c_str(), L"FxSound"))
                        id = did;
                    CoTaskMemFree(did);
                }
                if (d)
                    d->Release();
            }
            if (all)
                all->Release();
            if (id.empty()) {   // already renamed (a session ended without AAC): its id is in the file
                if (FILE *f = _wfopen(saved.c_str(), L"rb, ccs=UTF-8")) {
                    wchar_t l[512] = {};
                    if (fgetws(l, 512, f))
                        l[wcscspn(l, L"\r\n")] = 0, id = l;
                    fclose(f);
                }
            }
            g_ldacOutputId = id;
            if (!id.empty() && GetFileAttributesW(saved.c_str()) == INVALID_FILE_ATTRIBUTES) {
                // id, name, device, icon: one per line
                std::wstring body = id + L"\n" + GetStr(pc, id, kEpName) + L"\n" + GetStr(pc, id, kEpDevice) + L"\n" +
                                    GetStr(pc, id, kEpIcon) + L"\n";
                if (FILE *f = _wfopen(saved.c_str(), L"wb, ccs=UTF-8")) {
                    fputws(body.c_str(), f);
                    fclose(f);
                }
                bool ok = SetStr(pc, id, kEpName, L"Fones de ouvido") && SetStr(pc, id, kEpDevice, L"QCY MeloBuds Pro · LDAC");
                SetStr(pc, id, kEpIcon, TrayExe() + L",-1");
                Log(L"LDAC output shown as the headphones: %s", ok ? L"ok" : L"failed");
            }
        } else if (FILE *f = _wfopen(saved.c_str(), L"rb, ccs=UTF-8")) {
            wchar_t line[4][512] = {};
            for (auto &l : line) {
                if (!fgetws(l, 512, f))
                    break;
                l[wcscspn(l, L"\r\n")] = 0;
            }
            fclose(f);
            std::wstring id = line[0];
            if (!id.empty()) {
                SetStr(pc, id, kEpName, line[1]);
                SetStr(pc, id, kEpDevice, line[2]);
                if (line[3][0])
                    SetStr(pc, id, kEpIcon, line[3]);
                Log(L"LDAC output name restored (%s)", line[2]);
            }
            DeleteFileW(saved.c_str());
        }
    }
    if (pc)
        pc->Release();
    if (en)
        en->Release();
    if (SUCCEEDED(co))
        CoUninitialize();
}
static std::wstring LogDir()
{
    std::wstring d = g_installed ? DataDir() + L"\\logs" : g_root + L"\\build";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

int wmain(int argc, wchar_t **argv)
{
    std::wstring what = argc > 1 ? argv[1] : L"";
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    PathRemoveFileSpecW(self);   // ...\build\tray, or the install folder
    g_exeDir = self;
    g_installed = GetFileAttributesW((g_exeDir + L"\\ldacsvc-bt.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
    PathRemoveFileSpecW(self);   // ...\build
    PathRemoveFileSpecW(self);   // ...\melobuds-ldac
    g_root = self;
    CreateDirectoryW(DataDir().c_str(), nullptr);
    g_log = _wfsopen((DataDir() + L"\\codec-mode.log").c_str(), L"a, ccs=UTF-8", _SH_DENYNO);   // readable while it runs

    if (what != L"ldac" && what != L"aac" && what != L"sbc") {
        fwprintf(stderr, L"usage: qcycodec ldac|aac|sbc\n");
        return 2;
    }
    Log(L"%s: start", what.c_str());
    uint64_t addr = FindHeadphones();
    kAddr = HeadphonesAddrText(addr);
    kAddrHex = HeadphonesAddrText(addr).substr(0, 0);
    for (wchar_t c : kAddr)
        if (c != L':')
            kAddrHex += c;
    if (!addr && what == L"ldac") {
        Log(L"no QCY earbuds paired in Windows: pair them first");
        return 1;
    }
    Radio r;
    if (!FindRadio(r)) {
        Log(L"Intel radio not found");
        return 1;
    }
    if (what == L"ldac") {
        int rc = ToLdacRadio(r);
        if (rc == 2) {
            // usually Windows services still reading the headphones right after they reconnected
            Log(L"trying again in 8 s");
            Sleep(8000);
            rc = ToLdacRadio(r);
        }
        if (rc != 0)
            return 1;
        NameLdacOutput(true);
    return RunLdacsvc();
    }
    NameLdacOutput(false);
    int n = KillProcess(L"ldacsvc-bt.exe");
    if (n)
        Log(L"ldacsvc-bt stopped");
    if (!ToWindowsRadio(r))
        return 1;
    SetAac(what == L"aac");
    Log(L"%s: done", what.c_str());
    return 0;
}
