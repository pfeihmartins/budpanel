// MediaSink over BTstack (melobuds fork, user-mode route, ldacsvc-bt only).
//
// The Intel radio is lent to user space with usermode/radio-mode.ps1 -Mode Ldac
// (inbox WinUSB); BTstack (port windows-winusb-intel: firmware upload when the
// radio is still in its bootloader) runs the HCI/L2CAP/AVDTP stack here, with
// one LDAC vendor stream endpoint. No kernel driver of ours is involved, so
// Secure Boot stays on.
//
// One BTstack instance per process, on its own thread with its own run loop.
// The session thread talks to it through btstack_run_loop_execute_on_main_thread
// (Post) and waits on a condition variable; everything BTstack-side happens on
// the BTstack thread. Media packets come from the session already complete
// (RTP header + LDAC payload header + frames) and go out with
// a2dp_source_stream_send_media_packet, one per CAN_SEND_MEDIA_PACKET_NOW.
//
// Pairing: the headphones are bonded to Windows, and the radio keeps its address,
// so the Windows link key is reused when this process can read it (it lives in
// HKLM\SYSTEM\CurrentControlSet\Services\BTHPORT\Parameters\Keys, readable only
// by LocalSystem, i.e. when ldacsvc-bt runs as the service). Otherwise BTstack
// pairs anew (SSP, just works) and Windows has to pair again afterwards.
#include "svc.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

extern "C" {
#include "btstack.h"
#include "btstack_chipset_intel_firmware.h"
#include "btstack_run_loop_windows.h"
#include "btstack_tlv_windows.h"
#include "ble/le_device_db_tlv.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci_dump_windows_fs.h"
#include "hci_transport_usb.h"
}

namespace {

using namespace std::chrono_literals;

constexpr size_t kMaxQueue = 32;  // same depth as the driver's in-flight limit

// LDAC vendor information element: what we can send (any rate up to 96 kHz,
// every channel mode); the configuration is chosen per connection.
uint8_t g_ldacCaps[LDAC_INFO_LEN] = { 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00,
                                      LDAC_FREQ_44100 | LDAC_FREQ_48000 | LDAC_FREQ_88200 | LDAC_FREQ_96000,
                                      LDAC_CM_MONO | LDAC_CM_DUAL | LDAC_CM_STEREO };
uint8_t g_ldacConfig[LDAC_INFO_LEN] = { 0x2D, 0x01, 0x00, 0x00, 0xAA, 0x00, LDAC_FREQ_96000, LDAC_CM_STEREO };

struct Host {
    // ---- shared with the session thread, under m ----
    std::mutex m;
    std::condition_variable cv;
    bool threadStarted = false;
    bool booted = false;
    std::string bootError;
    uint64_t generation = 0;     // bumped by every Connect: stale events are ignored
    bool connecting = false;
    bool streamOpen = false;
    bool started = false;
    bool released = false;
    std::string failure;         // non-empty: the current connection failed / ended
    LinkInfo link;
    std::deque<std::vector<uint8_t>> queue;
    bool canSendRequested = false;
    unsigned long long completed = 0;
    std::deque<std::function<void()>> commands;
    a2dp_prefs prefs{};

    // ---- BTstack thread only ----
    const hci_transport_t *transport = nullptr;
    btstack_packet_callback_registration_t hciReg{}, smReg{};
    btstack_context_callback_registration_t cmdReg{};
    std::atomic<bool> cmdPending{ false };
    btstack_tlv_windows_t tlvContext{};
    const btstack_tlv_t *tlv = nullptr;
    char tlvPath[MAX_PATH] = {};
    bd_addr_t local{};
    bd_addr_t remote{};
    uint16_t cid = 0;
    uint8_t localSeid = 0;
    bool configSent = false;
    bool sawLdac = false;
    uint8_t sdpA2dp[150] = {};
};

Host g;
std::string g_firmwareDir;  // the Intel loader keeps the pointer

std::string AddrText(const bd_addr_t a)
{
    return bd_addr_to_str(a);
}

void Fail(const std::string &why)
{
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (g.failure.empty())
            g.failure = why;
        g.connecting = false;
    }
    g.cv.notify_all();
    printf("btstack: %s\n", why.c_str());
}

// ---- session thread -> BTstack thread ------------------------------------------

void RunCommands(void *)
{
    g.cmdPending = false;
    for (;;) {
        std::function<void()> f;
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (g.commands.empty())
                break;
            f = std::move(g.commands.front());
            g.commands.pop_front();
        }
        f();
    }
}

void Post(std::function<void()> f)
{
    {
        std::lock_guard<std::mutex> lk(g.m);
        g.commands.push_back(std::move(f));
    }
    if (!g.cmdPending.exchange(true)) {
        g.cmdReg.callback = &RunCommands;
        g.cmdReg.context = nullptr;
        btstack_run_loop_execute_on_main_thread(&g.cmdReg);
    }
}

// ---- Windows link key ---------------------------------------------------------------

std::string HexNoSep(const bd_addr_t a)
{
    char s[13];
    snprintf(s, sizeof(s), "%02x%02x%02x%02x%02x%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    return s;
}

// Copies the key Windows keeps for this pair of addresses into BTstack's store,
// unless BTstack already has one. Needs LocalSystem; quietly does nothing otherwise.
void ImportWindowsLinkKey()
{
    link_key_t have;
    link_key_type_t haveType;
    if (gap_get_link_key_for_bd_addr(g.remote, have, &haveType)) {
        printf("btstack: using the stored link key for %s\n", AddrText(g.remote).c_str());
        return;
    }
    std::string key = "SYSTEM\\CurrentControlSet\\Services\\BTHPORT\\Parameters\\Keys\\" + HexNoSep(g.local);
    uint8_t value[16];
    DWORD size = sizeof(value), type = 0;
    LSTATUS st = RegGetValueA(HKEY_LOCAL_MACHINE, key.c_str(), HexNoSep(g.remote).c_str(), RRF_RT_REG_BINARY, &type,
                              value, &size);
    if (st != ERROR_SUCCESS || size != sizeof(value)) {
        printf("btstack: no Windows link key readable for %s (error %ld): BTstack will pair anew\n",
               AddrText(g.remote).c_str(), (long)st);
        return;
    }
    link_key_t lk;
    memcpy(lk, value, sizeof(lk));
    gap_store_link_key_for_bd_addr(g.remote, lk, UNAUTHENTICATED_COMBINATION_KEY_GENERATED_FROM_P192);
    SecureZeroMemory(value, sizeof(value));
    SecureZeroMemory(lk, sizeof(lk));
    printf("btstack: reusing the Windows pairing for %s\n", AddrText(g.remote).c_str());
}

// ---- BTstack event handlers (BTstack thread) ---------------------------------------

void RequestSend()
{
    a2dp_source_stream_endpoint_request_can_send_now(g.cid, g.localSeid);
}

void SendOne()
{
    std::vector<uint8_t> p;
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (g.queue.empty() || !g.started) {
            g.canSendRequested = false;
            return;
        }
        p = std::move(g.queue.front());
        g.queue.pop_front();
    }
    uint8_t st = a2dp_source_stream_send_media_packet(g.cid, g.localSeid, p.data(), (uint16_t)p.size());
    bool more;
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (st != ERROR_CODE_SUCCESS)
            g.queue.push_front(std::move(p));  // never drop an encoded packet: retry on the next slot
        else
            g.completed++;
        more = !g.queue.empty();
        g.canSendRequested = more;
    }
    if (more)
        RequestSend();
}

namespace qcy {
void Start();
}

// ---- AVRCP: the headphones' own volume to the top --------------------------------------
//
// The headphones keep an internal volume of their own, and the stream we send is scaled
// below it: with it at half way even the loudest Windows setting is quiet. Once the stream
// is up we connect AVRCP and push that internal volume to the maximum (absolute volume if
// they support it, otherwise "volume up" presses); the Windows slider, applied to the audio
// in capture.cpp, does the rest.
namespace avrcp {

uint16_t cid = 0;
bool absolute = false, connecting = false;
int presses = 0;
uint8_t sdpCt[200], sdpTg[200];
btstack_timer_source_t timer;

void Press(btstack_timer_source_t *)
{
    if (!cid || presses <= 0)
        return;
    presses--;
    avrcp_controller_volume_up(cid);
    if (presses > 0) {
        btstack_run_loop_set_timer(&timer, 120);
        btstack_run_loop_add_timer(&timer);
    } else {
        printf("avrcp: volume up pressed 20 times\n");
    }
}

void Handler(uint8_t packetType, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;
    if (packetType != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META)
        return;
    switch (packet[2]) {
    case AVRCP_SUBEVENT_CONNECTION_ESTABLISHED:
        connecting = false;
        if (avrcp_subevent_connection_established_get_status(packet) != ERROR_CODE_SUCCESS) {
            printf("avrcp: connection failed 0x%02x\n", avrcp_subevent_connection_established_get_status(packet));
            break;
        }
        cid = avrcp_subevent_connection_established_get_avrcp_cid(packet);
        absolute = false;
        printf("avrcp: connected\n");
        avrcp_controller_get_supported_events(cid);
        break;
    case AVRCP_SUBEVENT_CONNECTION_RELEASED:
        cid = 0;
        break;
    case AVRCP_SUBEVENT_GET_CAPABILITY_EVENT_ID:
        if (avrcp_subevent_get_capability_event_id_get_event_id(packet) == AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED)
            absolute = true;
        break;
    case AVRCP_SUBEVENT_GET_CAPABILITY_EVENT_ID_DONE:
        if (absolute) {
            printf("avrcp: absolute volume supported: set to the maximum\n");
            avrcp_controller_set_absolute_volume(cid, 127);
        } else {
            printf("avrcp: no absolute volume: pressing volume up\n");
            presses = 20;
            btstack_run_loop_set_timer_handler(&timer, &Press);
            btstack_run_loop_set_timer(&timer, 50);
            btstack_run_loop_add_timer(&timer);
        }
        break;
    default:
        break;
    }
}

void Init()
{
    avrcp_init();
    avrcp_register_packet_handler(&Handler);
    avrcp_controller_init();
    avrcp_controller_register_packet_handler(&Handler);
    avrcp_target_init();
    avrcp_target_register_packet_handler(&Handler);
    memset(sdpCt, 0, sizeof sdpCt);
    avrcp_controller_create_sdp_record(sdpCt, sdp_create_service_record_handle(),
                                       AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER | AVRCP_FEATURE_MASK_CATEGORY_MONITOR_OR_AMPLIFIER,
                                       nullptr, nullptr);
    sdp_register_service(sdpCt);
    memset(sdpTg, 0, sizeof sdpTg);
    avrcp_target_create_sdp_record(sdpTg, sdp_create_service_record_handle(), AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER,
                                   nullptr, nullptr);
    sdp_register_service(sdpTg);
}

// after the A2DP stream: unless the headphones already opened AVRCP themselves
void Connect()
{
    if (cid || connecting)
        return;
    uint16_t c = 0;
    uint8_t st = avrcp_connect(g.remote, &c);
    connecting = st == ERROR_CODE_SUCCESS;
    if (!connecting && st != ERROR_CODE_COMMAND_DISALLOWED)
        printf("avrcp: cannot connect (0x%02x)\n", st);
}

}  // namespace avrcp

void A2dpHandler(uint8_t packetType, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;
    if (packetType != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_A2DP_META)
        return;
    uint8_t status;
    switch (hci_event_a2dp_meta_get_subevent_code(packet)) {
    case A2DP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED:
        status = a2dp_subevent_signaling_connection_established_get_status(packet);
        if (status == ERROR_CODE_ACL_CONNECTION_ALREADY_EXISTS) {
            // the headphones connected to us first (they reconnect on their own): their
            // incoming signaling channel carries on, ours is simply not needed
            printf("btstack: headphones already connected, using their connection\n");
            break;
        }
        if (status != ERROR_CODE_SUCCESS) {
            char b[96];
            snprintf(b, sizeof(b), "A2DP signaling connection failed, status 0x%02x", status);
            Fail(b);
            break;
        }
        g.cid = a2dp_subevent_signaling_connection_established_get_a2dp_cid(packet);
        printf("btstack: AVDTP signaling up (cid 0x%02x)\n", g.cid);
        break;

    case A2DP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CAPABILITY: {
        const uint8_t *info = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information(packet);
        uint16_t len = a2dp_subevent_signaling_media_codec_other_capability_get_media_codec_information_len(packet);
        uint8_t remoteSeid = a2dp_subevent_signaling_media_codec_other_capability_get_remote_seid(packet);
        a2dp_ldac peer;
        if (a2dp_ldac_parse(A2DP_CODEC_VENDOR, info, len, &peer) != 0)
            break;  // aptX, AAC as vendor... not ours
        g.sawLdac = true;
        printf("btstack: headphones offer LDAC (freq 0x%02x, modes 0x%02x), remote seid %u\n", peer.freq, peer.cm,
               remoteSeid);
        if (g.configSent)
            break;
        a2dp_prefs prefs;
        {
            std::lock_guard<std::mutex> lk(g.m);
            prefs = g.prefs;
        }
        a2dp_ldac local = { prefs.ldac_freq_mask, prefs.ldac_cm_mask };
        a2dp_config cfg;
        if (!prefs.allow_ldac || a2dp_select_ldac(&local, &peer, prefs.ldac_pref_rate, &cfg) != 0) {
            Fail("no LDAC configuration both sides allow (check the settings' rates and channel modes)");
            break;
        }
        if (a2dp_ldac_build(&cfg.ldac, g_ldacConfig, sizeof(g_ldacConfig)) != LDAC_INFO_LEN) {
            Fail("cannot build the LDAC configuration");
            break;
        }
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.link.codec = "LDAC";
            g.link.sampleRate = cfg.sample_rate;
            g.link.channels = cfg.channels;
            g.link.ldacCm = cfg.ldac.cm;
        }
        g.configSent = true;
        status = a2dp_source_set_config_other(g.cid, g.localSeid, remoteSeid, g_ldacConfig, sizeof(g_ldacConfig));
        printf("btstack: LDAC %u Hz %s requested (status 0x%02x)\n", cfg.sample_rate,
               ChannelModeName(cfg.ldac.cm).c_str(), status);
        if (status != ERROR_CODE_SUCCESS)
            Fail("set configuration refused locally");
        break;
    }

    case A2DP_SUBEVENT_SIGNALING_CAPABILITIES_COMPLETE:
        if (!g.sawLdac)
            Fail("the headphones did not offer LDAC");
        break;

    case A2DP_SUBEVENT_SIGNALING_DELAY_REPORT: {
        std::lock_guard<std::mutex> lk(g.m);
        g.link.delay100us = a2dp_subevent_signaling_delay_report_get_delay_100us(packet);
        break;
    }

    case A2DP_SUBEVENT_STREAM_ESTABLISHED: {
        status = a2dp_subevent_stream_established_get_status(packet);
        if (status == ERROR_CODE_ACL_CONNECTION_ALREADY_EXISTS)
            break;  // see SIGNALING_CONNECTION_ESTABLISHED
        if (status != ERROR_CODE_SUCCESS) {
            char b[96];
            snprintf(b, sizeof(b), "A2DP stream not established, status 0x%02x", status);
            Fail(b);
            break;
        }
        int payload = a2dp_max_media_payload_size(g.cid, g.localSeid);
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.link.mtu = payload + 12;  // the session's MTU covers the whole media packet (RTP header included)
            g.streamOpen = true;
            g.connecting = false;
            g.failure.clear();  // an earlier attempt may have failed while this one went through
        }
        g.cv.notify_all();
        printf("btstack: stream open, media packets up to %d bytes\n", payload + 12);
        qcy::Start();
        avrcp::Connect();
        break;
    }

    case A2DP_SUBEVENT_STREAM_STARTED: {
        bool send;
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.started = true;
            send = !g.queue.empty() && !g.canSendRequested;
            if (send)
                g.canSendRequested = true;
        }
        g.cv.notify_all();
        if (send)
            RequestSend();
        break;
    }

    case A2DP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW:
        SendOne();
        break;

    case A2DP_SUBEVENT_STREAM_SUSPENDED: {
        std::lock_guard<std::mutex> lk(g.m);
        g.started = false;
        g.queue.clear();
        g.canSendRequested = false;
        break;
    }

    case A2DP_SUBEVENT_STREAM_RELEASED:
    case A2DP_SUBEVENT_SIGNALING_CONNECTION_RELEASED:
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.released = true;
            g.started = g.streamOpen = false;
            g.queue.clear();
            g.canSendRequested = false;
        }
        Fail("the headphones released the stream");
        break;

    default:
        break;
    }
}

// ---- QCY earbuds over BLE (BTstack thread) -------------------------------------------
//
// While the radio is ours Windows cannot reach the earbuds' BLE side, so the tray app
// (qcytray.exe) talks to them through this process:
//  - a low duty-cycle passive scan (30 ms every 1.28 s, light next to the A2DP stream)
//    picks up QCY's advertisement: battery of each bud and the case;
//  - the tray writes %ProgramData%\LdacA2dp\qcy-request.txt (first line a sequence
//    number, then one QCY frame per line, hex); a 500 ms timer picks it up, connects over
//    LE, writes the frames on 0x1001 and gathers the replies from 0x1002, then disconnects
//    so the earbuds advertise again;
//  - battery, the replies and the last request's outcome go to status\qcy.json.
// Frames that reset, unpair, factory-reset or enter test mode (1, 2, 3, 13) are refused.
namespace qcy {

constexpr uint16_t kCompany = 0x521C, kService = 0xA001, kWrite = 0x1001, kNotify = 0x1002;
enum Phase { Idle, Connecting, Services, Characteristics, Subscribing, Writing, Lingering };

struct State {
    bool started = false, scanning = false;
    bool haveAddr = false;
    bd_addr_t addr{};
    bd_addr_type_t addrType = BD_ADDR_TYPE_LE_PUBLIC;
    int left = -1, right = -1, box = -1;
    bool leftChg = false, rightChg = false, boxChg = false;
    std::map<uint8_t, std::vector<uint8_t>> values;
    Phase phase = Idle;
    hci_con_handle_t handle = HCI_CON_HANDLE_INVALID;
    bool haveService = false, haveWrite = false, haveNotify = false, listening = false;
    gatt_client_service_t service{};
    gatt_client_characteristic_t wr{}, nt{};
    gatt_client_notification_t listener{};
    std::vector<std::vector<uint8_t>> frames;
    size_t next = 0;
    int retries = 0;
    std::string seq, doneSeq, error;
    btstack_timer_source_t poll{}, step{};
    std::function<void()> stepFn;
    bool dirty = true;
    ULONGLONG lastWrite = 0;
};
State q;

std::string Path(const char *name) { return DataRoot() + "\\" + name; }

void WriteStatus()
{
    std::string j = "{\n  \"time\": " + std::to_string((long long)time(nullptr)) + ",\n";
    j += "  \"left\": " + std::to_string(q.left) + ", \"right\": " + std::to_string(q.right) +
         ", \"box\": " + std::to_string(q.box) + ",\n";
    j += std::string("  \"leftChg\": ") + (q.leftChg ? "true" : "false") + ", \"rightChg\": " +
         (q.rightChg ? "true" : "false") + ", \"boxChg\": " + (q.boxChg ? "true" : "false") + ",\n";
    j += std::string("  \"found\": ") + (q.haveAddr ? "true" : "false") + ",\n";
    j += "  \"done\": \"" + q.doneSeq + "\", \"error\": \"" + q.error + "\",\n  \"values\": {";
    bool first = true;
    for (auto &kv : q.values) {
        char h[3];
        std::string hex;
        for (uint8_t b : kv.second) {
            snprintf(h, sizeof h, "%02x", b);
            hex += h;
        }
        j += std::string(first ? "" : ",") + " \"" + std::to_string(kv.first) + "\": \"" + hex + "\"";
        first = false;
    }
    j += " }\n}\n";
    CreateDirectoryA((DataRoot() + "\\status").c_str(), nullptr);
    std::string path = Path("status\\qcy.json"), tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f)
        return;
    fwrite(j.data(), 1, j.size(), f);
    fclose(f);
    MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    q.dirty = false;
    q.lastWrite = GetTickCount64();
}

void StartScan()
{
    if (q.scanning || q.phase != Idle || q.handle != HCI_CON_HANDLE_INVALID)
        return;
    gap_set_scan_params(0 /* passive */, 0x0800 /* 1.28 s */, 0x0030 /* 30 ms */, 0);
    gap_start_scan();
    q.scanning = true;
}

void StopScan()
{
    if (!q.scanning)
        return;
    gap_stop_scan();
    q.scanning = false;
}

void StepTimer(btstack_timer_source_t *)
{
    auto f = std::move(q.stepFn);
    q.stepFn = nullptr;
    if (f)
        f();
}

void After(uint32_t ms, std::function<void()> f)
{
    btstack_run_loop_remove_timer(&q.step);
    q.stepFn = std::move(f);
    btstack_run_loop_set_timer_handler(&q.step, &StepTimer);
    btstack_run_loop_set_timer(&q.step, ms);
    btstack_run_loop_add_timer(&q.step);
}

void Finish(const std::string &err)
{
    btstack_run_loop_remove_timer(&q.step);
    q.stepFn = nullptr;
    if (q.phase == Connecting)
        gap_connect_cancel();
    q.phase = Idle;
    q.error = err;
    q.doneSeq = q.seq;
    printf("qcy: request %s %s (%zu values)\n", q.seq.c_str(), err.empty() ? "done" : err.c_str(), q.values.size());
    fflush(stdout);
    WriteStatus();
    if (q.handle != HCI_CON_HANDLE_INVALID && err.empty() && q.haveWrite && q.listening) {
        // keep the link (and the subscription) for the next change: it then takes a fraction of
        // a second instead of a new connection. Dropped after 30 s without requests, so the
        // earbuds advertise (battery) again.
        After(30000, [] {
            if (q.phase == Idle && q.handle != HCI_CON_HANDLE_INVALID) {
                printf("qcy: idle, closing the BLE link\n");
                fflush(stdout);
                gap_disconnect(q.handle);
            }
        });
        return;
    }
    if (q.listening) {
        gatt_client_stop_listening_for_characteristic_value_updates(&q.listener);
        q.listening = false;
    }
    if (q.handle != HCI_CON_HANDLE_INVALID)
        gap_disconnect(q.handle);  // scanning resumes on the disconnection
    else
        StartScan();
}

void ParseReplies(const uint8_t *v, uint16_t n)
{
    if (n < 4 || v[0] != 0xFF)
        return;
    for (size_t i = 2; i + 1 < n;) {
        uint8_t cmd = v[i], len = v[i + 1];
        if (i + 2 + len > n)
            break;
        q.values[cmd] = std::vector<uint8_t>(v + i + 2, v + i + 2 + len);
        i += 2 + len;
    }
    q.dirty = true;
}

void GattHandler(uint8_t packetType, uint16_t channel, uint8_t *packet, uint16_t size);

void WriteNext()
{
    if (q.phase != Writing)
        return;
    if (q.next >= q.frames.size()) {
        q.phase = Lingering;
        After(450, [] { Finish(""); });  // last replies
        return;
    }
    auto &f = q.frames[q.next++];
    uint8_t st;
    if (q.wr.properties & ATT_PROPERTY_WRITE) {
        st = gatt_client_write_value_of_characteristic(&GattHandler, q.handle, q.wr.value_handle, (uint16_t)f.size(), f.data());
    } else {
        st = gatt_client_write_value_of_characteristic_without_response(q.handle, q.wr.value_handle, (uint16_t)f.size(), f.data());
        if (st == ERROR_CODE_SUCCESS) {
            q.retries = 0;
            After(60, WriteNext);
        } else if (q.retries++ < 100) {
            // the A2DP stream keeps the controller's ACL buffers busy: try the same frame again
            q.next--;
            After(20, WriteNext);
            return;
        }
    }
    if (st != ERROR_CODE_SUCCESS) {
        printf("qcy: write refused 0x%02x\n", st);
        Finish("escrita BLE recusada");
    }
}

void GattHandler(uint8_t packetType, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;
    if (packetType != HCI_EVENT_PACKET)
        return;
    switch (hci_event_packet_get_type(packet)) {
    case GATT_EVENT_SERVICE_QUERY_RESULT:
        gatt_event_service_query_result_get_service(packet, &q.service);
        q.haveService = true;
        break;
    case GATT_EVENT_CHARACTERISTIC_QUERY_RESULT: {
        gatt_client_characteristic_t c;
        gatt_event_characteristic_query_result_get_characteristic(packet, &c);
        if (c.uuid16 == kWrite)
            q.wr = c, q.haveWrite = true;
        else if (c.uuid16 == kNotify)
            q.nt = c, q.haveNotify = true;
        break;
    }
    case GATT_EVENT_NOTIFICATION:
        printf("qcy: notification %u bytes\n", gatt_event_notification_get_value_length(packet));
        ParseReplies(gatt_event_notification_get_value(packet), gatt_event_notification_get_value_length(packet));
        break;
    case GATT_EVENT_QUERY_COMPLETE:
        printf("qcy: phase %d complete, att 0x%02x (service %d write %d notify %d, props 0x%02x)\n", (int)q.phase,
               gatt_event_query_complete_get_att_status(packet), q.haveService, q.haveWrite, q.haveNotify, q.wr.properties);
        fflush(stdout);
        switch (q.phase) {
        case Services:
            if (!q.haveService)
                return Finish("serviço QCY ausente");
            q.phase = Characteristics;
            if (gatt_client_discover_characteristics_for_service(&GattHandler, q.handle, &q.service) != ERROR_CODE_SUCCESS)
                Finish("busca BLE recusada");
            break;
        case Characteristics:
            if (!q.haveWrite || !q.haveNotify)
                return Finish("características QCY ausentes");
            gatt_client_listen_for_characteristic_value_updates(&q.listener, &GattHandler, q.handle, &q.nt);
            q.listening = true;
            q.phase = Subscribing;
            if (gatt_client_write_client_characteristic_configuration(&GattHandler, q.handle, &q.nt,
                    GATT_CLIENT_CHARACTERISTICS_CONFIGURATION_NOTIFICATION) != ERROR_CODE_SUCCESS)
                Finish("notificação BLE recusada");
            break;
        case Subscribing:
            q.phase = Writing;
            q.next = 0;
            q.retries = 0;
            WriteNext();
            break;
        case Writing:  // a write with response went through
            After(60, WriteNext);
            break;
        default:
            break;
        }
        break;
    default:
        break;
    }
}

// The earbuds act only on an encrypted link, with the key Windows got when it paired their
// LE side (same local address, so they expect it from us). Windows keeps it, readable by
// LocalSystem only, in BTHPORT\Parameters\Keys\<local>\<earbuds LE>: LTK, EDIV, ERand, IRK,
// in over-the-air (little-endian) order; BTstack keeps keys big-endian.
bool ImportWindowsLeKey()
{
    static bool done = false;
    if (done)
        return true;
    std::string key = "SYSTEM\\CurrentControlSet\\Services\\BTHPORT\\Parameters\\Keys\\" + HexNoSep(g.local) + "\\" +
                      HexNoSep(q.addr);
    HKEY k;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) {
        printf("qcy: no Windows LE key for %s\n", bd_addr_to_str(q.addr));
        return false;
    }
    uint8_t ltk[16] = {}, irk[16] = {};
    DWORD n = sizeof ltk, ediv = 0, keyLen = 16, authReq = 0, d = sizeof(DWORD);
    ULONGLONG erand = 0;
    DWORD q8 = sizeof erand;
    bool ok = RegGetValueA(k, nullptr, "LTK", RRF_RT_REG_BINARY, nullptr, ltk, &n) == ERROR_SUCCESS && n == 16;
    RegGetValueA(k, nullptr, "EDIV", RRF_RT_REG_DWORD, nullptr, &ediv, &d);
    d = sizeof(DWORD);
    RegGetValueA(k, nullptr, "KeyLength", RRF_RT_REG_DWORD, nullptr, &keyLen, &d);
    d = sizeof(DWORD);
    RegGetValueA(k, nullptr, "AuthReq", RRF_RT_REG_DWORD, nullptr, &authReq, &d);
    RegGetValueA(k, nullptr, "ERand", RRF_RT_REG_QWORD, nullptr, &erand, &q8);
    n = sizeof irk;
    bool haveIrk = RegGetValueA(k, nullptr, "IRK", RRF_RT_REG_BINARY, nullptr, irk, &n) == ERROR_SUCCESS && n == 16;
    RegCloseKey(k);
    if (!ok) {
        printf("qcy: Windows LE entry without LTK\n");
        return false;
    }
    sm_key_t ltkBe, irkBe;
    reverse_128(ltk, ltkBe);
    if (haveIrk)
        reverse_128(irk, irkBe);
    else
        memset(irkBe, 0, sizeof irkBe);
    uint8_t rand[8];
    big_endian_store_32(rand, 0, (uint32_t)(erand >> 32));
    big_endian_store_32(rand, 4, (uint32_t)erand);
    int idx = le_device_db_add(q.addrType, q.addr, irkBe);
    if (idx < 0) {
        printf("qcy: LE device db full\n");
        return false;
    }
    le_device_db_encryption_set(idx, (uint16_t)ediv, rand, ltkBe, keyLen ? (int)keyLen : 16, (authReq & 4) != 0, 0,
                                (authReq & 8) != 0 || (ediv == 0 && erand == 0));
    SecureZeroMemory(ltk, sizeof ltk);
    SecureZeroMemory(ltkBe, sizeof ltkBe);
    printf("qcy: reusing the Windows LE pairing (key %u bytes, %s)\n", (unsigned)keyLen,
           ediv == 0 && erand == 0 ? "secure connections" : "legacy");
    gatt_client_set_required_security_level(LEVEL_2);  // encrypt before any GATT request
    done = true;
    return true;
}

void StartJob(const std::string &seq, std::vector<std::vector<uint8_t>> frames)
{
    q.seq = seq;
    q.frames = std::move(frames);
    // read back what changed (or everything the panel shows, for a refresh)
    std::vector<uint8_t> ids;
    for (auto &f : q.frames)
        if (f.size() > 2 && f[2] != 0xFE && std::find(ids.begin(), ids.end(), f[2]) == ids.end())
            ids.push_back(f[2]);
    if (ids.empty())
        ids = { 35, 36, 9, 44, 23, 29, 22, 34 };
    for (uint8_t id : ids)
        q.frames.push_back({ 0xFF, 0x03, 0xFE, 0x01, id });
    btstack_run_loop_remove_timer(&q.step);   // the idle-close timer of the kept link
    q.stepFn = nullptr;
    if (q.handle != HCI_CON_HANDLE_INVALID && q.haveWrite && q.listening) {
        printf("qcy: request %s on the open link, %zu frames\n", seq.c_str(), q.frames.size());
        q.phase = Writing;
        q.next = 0;
        q.retries = 0;
        After(5000, [] { Finish("fones não responderam por BLE"); });
        WriteNext();
        return;
    }
    if (!q.haveAddr)
        return Finish("fones não encontrados por BLE (desligue o Bluetooth do iPhone)");
    ImportWindowsLeKey();
    StopScan();
    q.haveService = q.haveWrite = q.haveNotify = false;
    q.phase = Connecting;
    // slow LE link: the A2DP stream keeps most of the air time
    gap_set_connection_parameters(0x0060, 0x0030, 24 /* 30 ms */, 40 /* 50 ms */, 0, 400 /* 4 s */, 2, 0x30);
    if (gap_connect(q.addr, q.addrType) != ERROR_CODE_SUCCESS)
        return Finish("conexão BLE recusada");
    After(12000, [] { Finish("fones não responderam por BLE"); });
    printf("qcy: request %s, %zu frames\n", seq.c_str(), q.frames.size());
}

void OnConnected(uint8_t *packet)
{
    bd_addr_t peer;
    gap_subevent_le_connection_complete_get_peer_address(packet, peer);
    if (q.phase != Connecting || bd_addr_cmp(peer, q.addr) != 0)
        return;
    if (gap_subevent_le_connection_complete_get_status(packet) != ERROR_CODE_SUCCESS)
        return Finish("conexão BLE falhou");
    q.handle = gap_subevent_le_connection_complete_get_connection_handle(packet);
    btstack_run_loop_remove_timer(&q.step);
    After(15000, [] { Finish("fones não responderam por BLE"); });
    q.phase = Services;
    if (gatt_client_discover_primary_services_by_uuid16(&GattHandler, q.handle, kService) != ERROR_CODE_SUCCESS)
        Finish("busca BLE recusada");
}

// true when the handle was our LE link (the A2DP side must not see it as its own drop)
bool OnDisconnected(hci_con_handle_t h)
{
    if (h != q.handle || h == HCI_CON_HANDLE_INVALID)
        return false;
    q.handle = HCI_CON_HANDLE_INVALID;
    if (q.listening) {
        gatt_client_stop_listening_for_characteristic_value_updates(&q.listener);
        q.listening = false;
    }
    q.haveService = q.haveWrite = q.haveNotify = false;
    if (q.phase != Idle)
        Finish("ligação BLE caiu");
    btstack_run_loop_remove_timer(&q.step);   // a pending idle-close
    q.stepFn = nullptr;
    StartScan();
    return true;
}

void OnAdvertisement(uint8_t *packet)
{
    ad_context_t it;
    const uint8_t *data = gap_event_advertising_report_get_data(packet);
    for (ad_iterator_init(&it, gap_event_advertising_report_get_data_length(packet), data); ad_iterator_has_more(&it);
         ad_iterator_next(&it)) {
        uint8_t len = ad_iterator_get_data_len(&it);
        const uint8_t *d = ad_iterator_get_data(&it);
        if (ad_iterator_get_data_type(&it) != BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA || len < 2 + 17 ||
            little_endian_read_16(d, 0) != kCompany)
            continue;
        const uint8_t *p = d + 2;
        // Devicebind.refreshInfoFromAVData: classic MAC at 12 11 13 16 15 14
        const uint8_t mac[6] = { p[12], p[11], p[13], p[16], p[15], p[14] };
        if (memcmp(mac, g.remote, 6) != 0)
            continue;
        int l = p[5] & 127, r = p[6] & 127, b = p[7] & 127;
        if (!q.haveAddr || l != q.left || r != q.right || b != q.box)
            q.dirty = true;
        gap_event_advertising_report_get_address(packet, q.addr);
        q.addrType = (bd_addr_type_t)gap_event_advertising_report_get_address_type(packet);
        q.haveAddr = true;
        q.left = l, q.right = r, q.box = b;
        q.leftChg = (p[5] >> 7) && l > 0 && l <= 100;
        q.rightChg = (p[6] >> 7) && r > 0 && r <= 100;
        q.boxChg = p[7] >> 7;
    }
}

int Hex(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10 : -1; }

void Poll(btstack_timer_source_t *t)
{
    if (q.phase == Idle) {
        std::ifstream f(Path("qcy-request.txt"));
        std::string seq, line;
        if (f && std::getline(f, seq) && !seq.empty() && seq.back() == '\r')
            seq.pop_back();
        if (!seq.empty() && seq != q.doneSeq) {
            std::vector<std::vector<uint8_t>> frames;
            bool refused = false;
            while (std::getline(f, line)) {
                std::vector<uint8_t> v;
                for (size_t i = 0; i + 1 < line.size(); i += 2) {
                    int hi = Hex(line[i]), lo = Hex(line[i + 1]);
                    if (hi < 0 || lo < 0)
                        break;
                    v.push_back((uint8_t)(hi * 16 + lo));
                }
                if (v.size() < 4 || v.size() > 200 || v[0] != 0xFF)
                    continue;
                uint8_t cmd = v[2];
                if (cmd == 1 || cmd == 2 || cmd == 3 || cmd == 13) {
                    refused = true;
                    continue;
                }
                frames.push_back(std::move(v));
            }
            if (refused) {
                q.seq = seq;
                Finish("comando recusado (reset/pareamento/teste)");
            } else {
                StartJob(seq, std::move(frames));
            }
        }
    }
    if (q.dirty || GetTickCount64() - q.lastWrite > 5000)
        WriteStatus();
    btstack_run_loop_set_timer(t, 120);
    btstack_run_loop_add_timer(t);
}

// once the A2DP stream is up: the scan and the request timer
void Start()
{
    if (q.started)
        return;
    q.started = true;
    // a request left over from before this session is not replayed
    std::ifstream f(Path("qcy-request.txt"));
    std::getline(f, q.doneSeq);
    if (!q.doneSeq.empty() && q.doneSeq.back() == '\r')
        q.doneSeq.pop_back();
    StartScan();
    btstack_run_loop_set_timer_handler(&q.poll, &Poll);
    btstack_run_loop_set_timer(&q.poll, 120);
    btstack_run_loop_add_timer(&q.poll);
}

}  // namespace qcy

void HciHandler(uint8_t packetType, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;
    if (packetType != HCI_EVENT_PACKET)
        return;
    bd_addr_t a;
    switch (hci_event_packet_get_type(packet)) {
    case GAP_EVENT_ADVERTISING_REPORT:
        qcy::OnAdvertisement(packet);
        break;
    case HCI_EVENT_META_GAP:
        if (hci_event_gap_meta_get_subevent_code(packet) == GAP_SUBEVENT_LE_CONNECTION_COMPLETE)
            qcy::OnConnected(packet);
        break;
    case HCI_EVENT_ENCRYPTION_CHANGE:
        if (hci_event_encryption_change_get_connection_handle(packet) == qcy::q.handle)
            printf("qcy: encryption 0x%02x, enabled %u\n", hci_event_encryption_change_get_status(packet),
                   hci_event_encryption_change_get_encryption_enabled(packet));
        break;
    case SM_EVENT_PAIRING_COMPLETE:
        printf("qcy: pairing complete 0x%02x reason 0x%02x\n", sm_event_pairing_complete_get_status(packet),
               sm_event_pairing_complete_get_reason(packet));
        break;
    case SM_EVENT_JUST_WORKS_REQUEST:
        if (sm_event_just_works_request_get_handle(packet) == qcy::q.handle)
            sm_just_works_confirm(qcy::q.handle);
        break;
    case BTSTACK_EVENT_STATE:
        if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING) {
            gap_local_bd_addr(g.local);
            snprintf(g.tlvPath, sizeof(g.tlvPath), "%s\\btstack_%s.tlv", g_btstackOptions.keyStoreDir.c_str(),
                     bd_addr_to_str_with_delimiter(g.local, '-'));
            g.tlv = btstack_tlv_windows_init_instance(&g.tlvContext, g.tlvPath);
            btstack_tlv_set_instance(g.tlv, &g.tlvContext);
            hci_set_link_key_db(btstack_link_key_db_tlv_get_instance(g.tlv, &g.tlvContext));
            le_device_db_tlv_configure(g.tlv, &g.tlvContext);
            printf("btstack: radio up, address %s\n", AddrText(g.local).c_str());
            {
                std::lock_guard<std::mutex> lk(g.m);
                g.booted = true;
            }
            g.cv.notify_all();
        }
        break;
    case HCI_EVENT_USER_CONFIRMATION_REQUEST:
        // just works (no input/output): only for the headphones we are connecting to
        hci_event_user_confirmation_request_get_bd_addr(packet, a);
        if (bd_addr_cmp(a, g.remote) == 0)
            gap_ssp_confirmation_response(a);
        else
            gap_ssp_confirmation_negative(a);
        break;
    case HCI_EVENT_AUTHENTICATION_COMPLETE:
        printf("btstack: authentication 0x%02x\n", hci_event_authentication_complete_get_status(packet));
        break;
    case HCI_EVENT_DISCONNECTION_COMPLETE: {
        if (qcy::OnDisconnected(hci_event_disconnection_complete_get_connection_handle(packet)))
            break;
        bool ours;
        {
            std::lock_guard<std::mutex> lk(g.m);
            ours = g.connecting || g.streamOpen;
        }
        if (ours) {
            char b[96];
            snprintf(b, sizeof(b), "Bluetooth link dropped, reason 0x%02x",
                     hci_event_disconnection_complete_get_reason(packet));
            Fail(b);
        }
        break;
    }
    default:
        break;
    }
}

void AppInit()
{
    hci_set_master_slave_policy(0);  // keep the headphones as peripheral
    gap_set_security_level(LEVEL_2);  // authenticate before AVDTP (Sony-style sinks drop unauthenticated links)
    gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    gap_set_local_name("melobuds-ldac 00:00:00:00:00:00");
    gap_set_class_of_device(0x2C010C);  // computer, laptop; audio + rendering service classes
    gap_discoverable_control(0);
    gap_connectable_control(1);

    l2cap_init();
    sm_init();
    a2dp_source_init();
    a2dp_source_register_packet_handler(&A2dpHandler);

    // LDAC only: BTstack configures the first registered endpoint on its own,
    // so an SBC endpoint here would be chosen before LDAC is even looked at.
    avdtp_stream_endpoint_t *ep = a2dp_source_create_stream_endpoint(
        AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP, g_ldacCaps, sizeof(g_ldacCaps), g_ldacConfig, sizeof(g_ldacConfig));
    if (!ep) {
        std::lock_guard<std::mutex> lk(g.m);
        g.bootError = "cannot create the LDAC stream endpoint";
        return;
    }
    g.localSeid = avdtp_local_seid(ep);
    avdtp_source_register_delay_reporting_category(g.localSeid);

    sdp_init();
    memset(g.sdpA2dp, 0, sizeof(g.sdpA2dp));
    a2dp_source_create_sdp_record(g.sdpA2dp, sdp_create_service_record_handle(), AVDTP_SOURCE_FEATURE_MASK_PLAYER,
                                  nullptr, nullptr);
    sdp_register_service(g.sdpA2dp);
    avrcp::Init();

    g.hciReg.callback = &HciHandler;
    hci_add_event_handler(&g.hciReg);

    // QCY earbuds' BLE side (qcy:: above): GATT client, just-works pairing if they ask
    gatt_client_init();
    // An ATT server with an empty database: the earbuds open with their own MTU exchange
    // request and stay silent (no notifications) until it is answered.
    static const uint8_t kEmptyAttDb[] = { 0x01 /* version */, 0x00, 0x00 /* end */ };
    att_server_init(kEmptyAttDb, nullptr, nullptr);
    sm_set_io_capabilities(IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
    sm_set_authentication_requirements(0);
    g.smReg.callback = &HciHandler;
    sm_add_event_handler(&g.smReg);
}

void FirmwareDone(int result)
{
    if (result != 0) {
        {
            std::lock_guard<std::mutex> lk(g.m);
            g.bootError = "Intel firmware upload failed (" + std::to_string(result) +
                          "): is the radio in LDAC mode (radio-mode.ps1 -Mode Ldac) and the firmware in " +
                          g_firmwareDir + "?";
        }
        g.cv.notify_all();
        return;
    }
    hci_init(g.transport, nullptr);
    AppInit();
    hci_power_control(HCI_POWER_ON);
}

void ThreadMain()
{
    // 1 ms timer resolution: the default 15.6 ms tick holds the run loop to
    // ~62 packets/s, about 330 kbit/s of LDAC (win-ldac-a2dp FINDINGS 1).
    timeBeginPeriod(1);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    btstack_memory_init();
    btstack_run_loop_init(btstack_run_loop_windows_get_instance());
    if (!g_btstackOptions.hciDump.empty()) {
        hci_dump_windows_fs_open(g_btstackOptions.hciDump.c_str(), HCI_DUMP_PACKETLOGGER);
        hci_dump_init(hci_dump_windows_fs_get_instance());
        printf("btstack: HCI log in %s\n", g_btstackOptions.hciDump.c_str());
    }
    btstack_chipset_intel_set_firmware_path(g_firmwareDir.c_str());
    g.transport = hci_transport_usb_instance();
    btstack_chipset_intel_download_firmware(g.transport, &FirmwareDone);
    btstack_run_loop_execute();
}

std::string ExeDir()
{
    char p[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string s(p, n);
    return s.substr(0, s.find_last_of("\\/"));
}

bool Boot(std::string &err)
{
    std::unique_lock<std::mutex> lk(g.m);
    if (!g.threadStarted) {
        g.threadStarted = true;
        g_firmwareDir = g_btstackOptions.firmwareDir.empty() ? ExeDir() + "\\firmware" : g_btstackOptions.firmwareDir;
        if (g_btstackOptions.keyStoreDir.empty())
            g_btstackOptions.keyStoreDir = DataRoot() + "\\btstack";
        CreateDirectoryA(DataRoot().c_str(), nullptr);
        CreateDirectoryA(g_btstackOptions.keyStoreDir.c_str(), nullptr);
        std::thread(ThreadMain).detach();
    }
    if (!g.cv.wait_for(lk, 30s, [] { return g.booted || !g.bootError.empty(); }))
        return err = "the radio did not come up in 30 s: run usermode\\radio-mode.ps1 -Mode Ldac first", false;
    if (!g.bootError.empty())
        return err = g.bootError, false;
    return true;
}

class BtstackSink : public MediaSink {
public:
    explicit BtstackSink(uint64_t address) : address_(address) {}

    bool Open(const a2dp_prefs &prefs, LinkInfo &link, std::string &err) override
    {
        if (address_ == 0)
            return err = "--sink btstack needs --address", false;
        if (!Boot(err))
            return false;
        // The headphones may still be in their case or reconnecting elsewhere: page
        // timeouts and dropped links are retried until the deadline; a refusal of
        // LDAC itself is final.
        auto deadline = std::chrono::steady_clock::now() + 60s;
        for (int attempt = 1;; attempt++) {
            {
                std::lock_guard<std::mutex> lk(g.m);
                if (attempt > 1 && g.streamOpen) {  // their connection made it after all
                    link = g.link;
                    return true;
                }
                g.prefs = prefs;
                g.generation++;
                g.connecting = true;
                g.streamOpen = g.started = g.released = false;
                g.failure.clear();
                g.queue.clear();
                g.canSendRequested = false;
                g.link = LinkInfo{};
            }
            uint64_t a = address_;
            Post([a, attempt] {
                for (int i = 0; i < 6; i++)
                    g.remote[i] = (uint8_t)(a >> (8 * (5 - i)));
                g.configSent = g.sawLdac = false;
                if (attempt == 1)
                    ImportWindowsLinkKey();
                printf("btstack: connecting to %s (attempt %d)\n", AddrText(g.remote).c_str(), attempt);
                uint8_t st = a2dp_source_establish_stream(g.remote, &g.cid);
                if (st == ERROR_CODE_COMMAND_DISALLOWED) {
                    // a connection to them is already up or opening (theirs): wait for it
                    printf("btstack: a connection is already in progress, waiting for it\n");
                } else if (st != ERROR_CODE_SUCCESS) {
                    char b[64];
                    snprintf(b, sizeof(b), "cannot start connecting, status 0x%02x", st);
                    Fail(b);
                }
            });
            std::unique_lock<std::mutex> lk(g.m);
            if (!g.cv.wait_until(lk, deadline, [] { return g.streamOpen || !g.failure.empty(); }))
                return err = "no stream after 60 s (are the headphones out of the case and in range?)", false;
            if (g.streamOpen) {
                link = g.link;
                return true;
            }
            bool retryable = g.failure.rfind("A2DP signaling connection failed", 0) == 0 ||
                             g.failure.rfind("Bluetooth link dropped", 0) == 0 ||
                             g.failure.rfind("cannot start connecting", 0) == 0;
            if (!retryable || std::chrono::steady_clock::now() + 3s >= deadline)
                return err = g.failure, false;
            // our call failed, but the headphones may be calling us at the same time: give
            // their connection the chance to finish before starting over (which would drop it)
            g.failure.clear();
            if (g.cv.wait_for(lk, 3s, [] { return g.streamOpen || !g.failure.empty(); }) && g.streamOpen) {
                link = g.link;
                return true;
            }
            lk.unlock();
            std::this_thread::sleep_for(1s);
        }
    }

    bool Start(std::string &err) override
    {
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (g.started)
                return true;
        }
        Post([] { a2dp_source_start_stream(g.cid, g.localSeid); });
        std::unique_lock<std::mutex> lk(g.m);
        if (!g.cv.wait_for(lk, 10s, [] { return g.started || !g.failure.empty(); }))
            return err = "the headphones did not start the stream", false;
        if (!g.failure.empty())
            return err = g.failure, false;
        return true;
    }

    void Suspend() override
    {
        Post([] { a2dp_source_pause_stream(g.cid, g.localSeid); });
        std::lock_guard<std::mutex> lk(g.m);
        g.queue.clear();
    }

    bool Send(const uint8_t *packet, size_t len) override
    {
        bool request = false;
        {
            std::lock_guard<std::mutex> lk(g.m);
            if (!g.started || g.queue.size() >= kMaxQueue)
                return false;
            g.queue.emplace_back(packet, packet + len);
            if (!g.canSendRequested)
                request = g.canSendRequested = true;
        }
        if (request)
            Post([] { RequestSend(); });
        return true;
    }

    void Pump() override {}

    unsigned QueueDepth() const override
    {
        std::lock_guard<std::mutex> lk(g.m);
        return (unsigned)g.queue.size();
    }

    unsigned long long Completed() const override
    {
        std::lock_guard<std::mutex> lk(g.m);
        return g.completed;
    }

    uint16_t Delay100us() override
    {
        std::lock_guard<std::mutex> lk(g.m);
        return g.link.delay100us;
    }

    std::string Describe() const override { return "BTstack (Intel radio over WinUSB) " + FormatAddress(address_); }

    bool Alive(std::string &why) override
    {
        std::lock_guard<std::mutex> lk(g.m);
        if (g.failure.empty())
            return true;
        why = g.failure;
        return false;
    }

    void Disconnect() override
    {
        Post([] {
            if (g.cid)
                a2dp_source_disconnect(g.cid);
        });
        std::unique_lock<std::mutex> lk(g.m);
        g.cv.wait_for(lk, 5s, [] { return g.released; });
    }

private:
    uint64_t address_;
};

std::unique_ptr<MediaSink> Make(uint64_t address)
{
    return std::make_unique<BtstackSink>(address);
}

// Registers the factory with the session (session.cpp) at start-up.
struct Register {
    Register() { g_makeBtstackSink = &Make; }
} g_register;

}  // namespace
