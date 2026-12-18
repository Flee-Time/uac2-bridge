// usb:hs MITM that lets the audio sysmodule drive a UAC2-only USB DAC (Moondrop Dawn Pro 2) as if it were UAC1.
// Modes (mode= in sdmc:/config/uac2-bridge/config.ini; default 8): 0-2 = both mitms installed, every client declined,
// 3 = like 2 but intercepts the audio sysmodule (and hbl apps, for testing) and logs its root-session queries, forwarding everything unchanged.
// 4 = like 3, and audio's query results report UAC2 interfaces (protocol 0x20) as protocol 0x00.
// 5 = like 4, and config descriptors read by audio/hbl clients of a UAC2 DAC are rewritten into UAC1 ones (M3).
// 6 = like 5, with a feature unit (mute + volume) in the UAC1 descriptor.
// 7 = unused (was M4 report translation; audio never resubmitted, see ROUTE1.md).
// 8 = like 5 for audio only, and the usb sysmodule's copy of the DAC endpoint is set to 1 ms polling: system audio plays.
#include <stratosphere.hpp>
extern "C" {
#include "uac2.h"
}

namespace ams::uac2_bridge {
    // Layouts from libnx usbhs.c (2.0.0+).
    struct CtrlXferIn { u8 bmRequestType; u8 bRequest; u16 wValue; u16 wIndex; u16 wLength; u64 buffer; };
    static_assert(sizeof(CtrlXferIn) == 0x10);
    struct OpenEpIn { u16 maxUrbCount; u16 pad; u32 epType; u32 epNumber; u32 epDirection; u32 maxXferSize; };
    static_assert(sizeof(OpenEpIn) == 0x14);
    struct EpDescOut { u8 d[7]; };
    static_assert(sizeof(EpDescOut) == 7);
}

// usb:hs IClientEpSession. Commands not listed are forwarded raw.
#define AMS_USBHS_EP_MITM_INTERFACE_INFO(C, H) \
    AMS_SF_METHOD_INFO(C, H, 8, Result, ShareReportRing,  (sf::CopyHandle &&h, u32 size),                                                                  (std::move(h), size))

AMS_SF_DEFINE_MITM_INTERFACE(ams::uac2_bridge, IUsbHsEpMitm, AMS_USBHS_EP_MITM_INTERFACE_INFO, 0x5AC20005)

// usb:hs IClientIfSession. Our object sits at the real object's domain id, so commands not listed are forwarded raw.
#define AMS_USBHS_IF_MITM_INTERFACE_INFO(C, H) \
    AMS_SF_METHOD_INFO(C, H, 1, Result, SetInterface,      (const sf::OutMapAliasBuffer &out, u8 alt),                                             (out, alt)) \
    AMS_SF_METHOD_INFO(C, H, 5, Result, CtrlXferAsync,     (const ams::uac2_bridge::CtrlXferIn &in),                                               (in))       \
    AMS_SF_METHOD_INFO(C, H, 7, Result, GetCtrlXferReport, (const sf::OutMapAliasBuffer &out),                                                     (out))      \
    AMS_SF_METHOD_INFO(C, H, 8, Result, ResetDevice,       (),                                                                                     ())         \
    AMS_SF_METHOD_INFO(C, H, 9, Result, OpenUsbEp,         (sf::Out<sf::SharedPointer<ams::uac2_bridge::IUsbHsEpMitm>> out, sf::Out<ams::uac2_bridge::EpDescOut> out_desc, const ams::uac2_bridge::OpenEpIn &in), (out, out_desc, in))

AMS_SF_DEFINE_MITM_INTERFACE(ams::uac2_bridge, IUsbHsIfMitm, AMS_USBHS_IF_MITM_INTERFACE_INFO, 0x5AC20004)

namespace ams {

    namespace uac2_bridge {

        namespace {

            constexpr const char LogPath[] = "sdmc:/atmosphere/logs/uac2-bridge.log";
            constexpr ncm::ProgramId AudioProgramId = ncm::SystemProgramId::Audio;

            constinit int g_mode = 0;
            constinit bool g_hold_alt = true;   // config.ini hold_alt=: answer audio's alt restarts from cache

            alignas(0x40) constinit u8 g_heap_buffer[32_KB];
            lmem::HeapHandle g_heap_handle;

            void *Allocate(size_t size) { return lmem::AllocateFromExpHeap(g_heap_handle, size); }
            void Deallocate(void *p, size_t size) { AMS_UNUSED(size); lmem::FreeToExpHeap(g_heap_handle, p); }

            // Log lines go into this ring and FlushThread writes them to the SD card. ShouldMitm runs while sm
            // waits on us, and mitm commands run while audio waits, so neither may do SD (fs) IPC itself.
            constexpr size_t LineSize = 160;
            constinit char g_ring[512][LineSize];
            constinit u32 g_ring_write = 0;
            constinit os::SdkMutex g_ring_lock;

            constinit u32 g_ring_read = 0;

            // Appends every queued line to the SD card, in order, with one open per batch. Only FlushThread calls it.
            void DrainRing() {
                if (g_ring_read == g_ring_write) return;
                fs::FileHandle f;
                if (R_FAILED(fs::OpenFile(std::addressof(f), LogPath, fs::OpenMode_Write | fs::OpenMode_AllowAppend))) return;
                ON_SCOPE_EXIT { fs::CloseFile(f); };
                s64 pos = 0;
                if (R_FAILED(fs::GetFileSize(std::addressof(pos), f))) return;
                char line[LineSize];
                for (;;) {
                    bool have = false, dropped = false;
                    {
                        std::scoped_lock lk(g_ring_lock);
                        if (g_ring_write - g_ring_read > util::size(g_ring)) { g_ring_read = g_ring_write - util::size(g_ring); dropped = true; }
                        if (g_ring_read != g_ring_write) { std::memcpy(line, g_ring[g_ring_read % util::size(g_ring)], sizeof(line)); g_ring_read++; have = true; }
                    }
                    if (dropped) { static constexpr char Msg[] = "(log ring overflowed, lines dropped)\n"; if (R_SUCCEEDED(fs::WriteFile(f, pos, Msg, sizeof(Msg) - 1, fs::WriteOption::None))) pos += sizeof(Msg) - 1; }
                    if (!have) break;
                    const size_t len = ::strnlen(line, sizeof(line));
                    if (R_SUCCEEDED(fs::WriteFile(f, pos, line, len, fs::WriteOption::None))) pos += len;  // best effort
                }
                static_cast<void>(fs::FlushFile(f));
            }

            void Record(const char *fmt, ...) {
                std::va_list vl;
                va_start(vl, fmt);
                char line[LineSize];
                const u64 ms = os::ConvertToTimeSpan(os::GetSystemTick()).GetMilliSeconds();
                int n = util::SNPrintf(line, sizeof(line), "%10lu ms  ", ms);
                util::VSNPrintf(line + n, sizeof(line) - n, fmt, vl);
                va_end(vl);
                std::scoped_lock lk(g_ring_lock);
                std::memcpy(g_ring[g_ring_write % util::size(g_ring)], line, sizeof(line));
                g_ring_write++;
            }

            alignas(os::ThreadStackAlignment) constinit u8 g_flush_stack[16_KB];
            os::ThreadType g_flush_thread;

            void FlushThread(void *) {
                for (;;) {
                    DrainRing();
                    os::SleepThread(TimeSpan::FromMilliSeconds(200));
                }
            }

            const char *Hbl(const sm::MitmProcessInfo &info) { return info.override_status.IsHbl() ? "  (hbl)" : ""; }

            void LogFilter(const char *what, const ::UsbHsInterfaceFilter &f) {
                Record("  %s filter: flags %03x vid %04x pid %04x bcd %04x-%04x dev %02x/%02x/%02x if %02x/%02x/%02x\n", what,
                       f.Flags, f.idVendor, f.idProduct, f.bcdDevice_Min, f.bcdDevice_Max,
                       f.bDeviceClass, f.bDeviceSubClass, f.bDeviceProtocol, f.bInterfaceClass, f.bInterfaceSubClass, f.bInterfaceProtocol);
            }

            void LogInterfaces(const sf::OutMapAliasBuffer &buf, s32 count) {
                const auto *ifs = reinterpret_cast<const ::UsbHsInterface *>(buf.GetPointer());
                const s32 fit = static_cast<s32>(buf.GetSize() / sizeof(::UsbHsInterface));
                for (s32 i = 0; i < count && i < fit && i < 8; i++) {
                    const auto &it = ifs[i];
                    Record("    [%d] id %d if %u alt %u eps %u class %02x/%02x/%02x  vid %04x pid %04x  %.40s\n", i,
                           it.inf.ID, it.inf.interface_desc.bInterfaceNumber, it.inf.interface_desc.bAlternateSetting,
                           it.inf.interface_desc.bNumEndpoints, it.inf.interface_desc.bInterfaceClass,
                           it.inf.interface_desc.bInterfaceSubClass, it.inf.interface_desc.bInterfaceProtocol,
                           it.device_desc.idVendor, it.device_desc.idProduct, it.pathstr);
                }
            }

            // M2 experiment: make UAC2 audio interfaces look like UAC1 in the interface list audio receives.
            void HideUac2(const sf::OutMapAliasBuffer &buf, s32 count) {
                auto *ifs = reinterpret_cast<::UsbHsInterface *>(buf.GetPointer());
                const s32 fit = static_cast<s32>(buf.GetSize() / sizeof(::UsbHsInterface));
                for (s32 i = 0; i < count && i < fit; i++) {
                    auto &d = ifs[i].inf.interface_desc;
                    if (d.bInterfaceClass == 1 && d.bInterfaceProtocol == 0x20) {
                        d.bInterfaceProtocol = 0x00;
                        Record("    [%d] rewrote protocol 0x20 -> 0x00\n", i);
                    }
                }
            }

            // UAC1 descriptor built from the last full UAC2 config read. Only the server thread touches it.
            // shortcut: one cache for all devices, fine for a single DAC; key it by device path for several.
            constinit u8 g_fake[512];
            constinit size_t g_fake_len = 0;
            constinit u8 g_real_hdr[9];   // the real config header g_fake was built from: a partial read must match it
            // The playback stream picked from the DAC's real descriptor; valid while g_fake_len != 0.
            constinit Uac2Alt g_alt = {};
            constinit u8 g_clock_id = 0, g_ac_iface = 0;
            // Audio's control-transfer buffer (an address in audio), borrowed for SET_CUR. Global: audio reads the
            // descriptor on one interface session and selects the alt on a later one.
            constinit u64 g_ctrl_buf = 0;

            // The usb sysmodule's pid, looked up in Main before the mitm is installed. A pm call from the server thread
            // can deadlock: sm waits on our ShouldMitm while pm, launching a process, waits on sm.
            constinit u64 g_usb_pid = 0;

            // When audio reconnects after a wake. A DAC that lost power in sleep shows up again almost at once, and if audio
            // starts on it before its own wake handling is done, it stops the stream and never restarts (the system then
            // hangs). A DAC that stays powered shows up later and never hits this, so audio's first device query after a
            // wake is held until 1.5 s after it reconnected (0.2 s hung, 0.75 s hung once, 1.5 s never did).
            constinit std::atomic<s64> g_audio_reconnect_at = 0;
            constinit u32 g_audio_connects = 0;

            // Every descriptor's bLength must chain exactly to the end, and wTotalLength must match.
            bool CheckChain(const u8 *p, size_t n) {
                if (n < 9 || p[1] != 0x02 || static_cast<size_t>(p[2] | (p[3] << 8)) != n) return false;
                size_t i = 0;
                while (i < n) { if (p[i] < 2) return false; i += p[i]; }
                return i == n;
            }

            // Wraps the client's IClientEpSession. Every command is forwarded raw except ShareReportRing: raw-forwarding
            // it (it carries a copy handle) broke audio's endpoint, so it is forwarded by hand.
            class EpSession : public sf::MitmServiceImplBase {
                public:
                    using MitmServiceImplBase::MitmServiceImplBase;
                    ~EpSession() { Record("%016lx     ep closed\n", Pid()); }
                    static bool ShouldMitm(const sm::MitmProcessInfo &) { return false; }

                    Result ShareReportRing(sf::CopyHandle &&h, u32 size) {
                        const ::Result rc = serviceDispatchIn(m_forward_service.get(), 8, size,
                            .in_num_handles = 1,
                            .in_handles = { h.GetOsHandle() },
                        );
                        Record("%016lx     ep.ShareReportRing size 0x%x -> 0x%x\n", Pid(), size, rc);
                        R_RETURN(rc);
                    }
                private:
                    u64 Pid() const { return static_cast<u64>(m_client_info.program_id); }
            };
            static_assert(IsIUsbHsEpMitm<EpSession>);

            // Wraps the client's IClientIfSession: logs what it does with the device, forwards everything.
            class IfSession : public sf::MitmServiceImplBase {
                public:
                    using MitmServiceImplBase::MitmServiceImplBase;
                    ~IfSession() { Record("%016lx   if closed (device alt %d)\n", Pid(), m_dev_alt); }
                    static bool ShouldMitm(const sm::MitmProcessInfo &) { return false; }

                    u64 Pid() const { return static_cast<u64>(m_client_info.program_id); }

                    // Mode 8: audio drops to alt 0 and back to alt 1 whenever it restarts its stream, and the DAC mutes for
                    // a moment on each alt change (gaps when sounds start and stop). Keep the DAC on alt 1: answer those
                    // switches with the info the real call returned before, without touching the device.
                    Result SetInterface(const sf::OutMapAliasBuffer &out, u8 alt) {
                        const bool hold = g_mode == 8 && m_client_info.program_id == AudioProgramId && g_fake_len != 0 && (alt == 0 || alt == g_alt.alt);
                        const int slot = alt == 0 ? 0 : 1;
                        if (!hold) {
                            Record("%016lx   if.SetInterface(alt %u)\n", Pid(), alt);
                            R_THROW(sm::mitm::ResultShouldForwardToSession());
                        }
                        const size_t n = std::min<size_t>(out.GetSize(), sizeof(m_alt_info[0]));
                        if (g_hold_alt && m_dev_alt == g_alt.alt && m_alt_len[slot] == n) {
                            std::memcpy(out.GetPointer(), m_alt_info[slot], n);
                            Record("%016lx   if.SetInterface(alt %u) held, DAC stays on alt %u\n", Pid(), alt, g_alt.alt);
                            R_SUCCEED();
                        }
                        const ::Result rc = serviceDispatchIn(m_forward_service.get(), 1, alt,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { out.GetPointer(), out.GetSize() } },
                        );
                        Record("%016lx   if.SetInterface(alt %u) -> 0x%x (%zu bytes)\n", Pid(), alt, rc, out.GetSize());
                        R_TRY(rc);
                        std::memcpy(m_alt_info[slot], out.GetPointer(), n);
                        m_alt_len[slot] = n;
                        m_dev_alt = alt;
                        if (alt == g_alt.alt) this->SetSampleRate();
                        R_SUCCEED();
                    }

                    Result CtrlXferAsync(const CtrlXferIn &in) {
                        // GET_DESCRIPTOR(CONFIGURATION): remember where the client wants it, to patch it in the report.
                        const bool cfg = g_mode >= 5 && in.bmRequestType == 0x80 && in.bRequest == 0x06 && (in.wValue >> 8) == 0x02;
                        m_cfg_addr = cfg ? in.buffer : 0;
                        m_cfg_len  = in.wLength;
                        if (in.wLength >= 4 && m_client_info.program_id == AudioProgramId) g_ctrl_buf = in.buffer;
                        const ::Result rc = serviceDispatchIn(m_forward_service.get(), 5, in);
                        if (R_FAILED(rc)) m_cfg_addr = 0;
                        Record("%016lx   if.CtrlXfer bm %02x req %02x wValue %04x wIndex %04x wLength %u -> 0x%x\n", Pid(),
                               in.bmRequestType, in.bRequest, in.wValue, in.wIndex, in.wLength, rc);
                        R_RETURN(rc);
                    }

                    Result GetCtrlXferReport(const sf::OutMapAliasBuffer &out) {
                        const ::Result rc = serviceDispatch(m_forward_service.get(), 7,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { out.GetPointer(), out.GetSize() } },
                        );
                        if (R_SUCCEEDED(rc) && out.GetSize() >= sizeof(::UsbHsXferReport)) {
                            auto *r = reinterpret_cast<::UsbHsXferReport *>(out.GetPointer());
                            if (m_cfg_addr != 0) this->PatchConfig(r);
                            Record("%016lx   if.CtrlXferReport res 0x%x, %u of %u bytes\n", Pid(), r->res, r->transferredSize, r->requestedSize);
                        } else {
                            Record("%016lx   if.CtrlXferReport -> 0x%x\n", Pid(), rc);
                        }
                        R_RETURN(rc);
                    }

                    Result ResetDevice() {
                        Record("%016lx   if.ResetDevice\n", Pid());
                        m_dev_alt = -1;  // device is back on alt 0: the next SetInterface must reach it
                        R_THROW(sm::mitm::ResultShouldForwardToSession());
                    }

                    Result OpenUsbEp(sf::Out<sf::SharedPointer<IUsbHsEpMitm>> out, sf::Out<EpDescOut> out_desc, const OpenEpIn &in) {
                        ::Service sub;
                        EpDescOut desc = {};
                        // Once per acquired interface: a new device (replug, wake) comes with a new interface session, and the
                        // patched copies survive stream restarts on the same one (logs showed "still patched" every time).
                        if (g_mode == 8 && !m_slowed && m_client_info.program_id == AudioProgramId && g_fake_len != 0 && in.epNumber == (g_alt.ep_out & 0xF)) { SlowDownUsbEndpoints(); m_slowed = true; }
                        const ::Result rc = serviceDispatchInOut(m_forward_service.get(), 9, in, desc,
                            .out_num_objects = 1,
                            .out_objects = std::addressof(sub),
                        );
                        Record("%016lx   if.OpenUsbEp(ep %u dir %u type %u, urbs %u, maxXfer %u) -> 0x%x  desc %02x %02x %02x %02x %02x %02x %02x\n", Pid(),
                               in.epNumber, in.epDirection, in.epType, in.maxUrbCount, in.maxXferSize, rc,
                               desc.d[0], desc.d[1], desc.d[2], desc.d[3], desc.d[4], desc.d[5], desc.d[6]);
                        R_TRY(rc);
                        out_desc.SetValue(desc);
                        const sf::cmif::DomainObjectId target_object_id{serviceGetObjectId(std::addressof(sub))};
                        std::shared_ptr<::Service> fwd(new ::Service(sub), [parent = m_forward_service](::Service *s) { serviceClose(s); delete s; });
                        out.SetValue(sf::CreateSharedObjectEmplaced<IUsbHsEpMitm, EpSession>(std::move(fwd), m_client_info), target_object_id);
                        R_SUCCEED();
                    }
                private:
                    // Mode 8: instead of translating, make the usb sysmodule poll the DAC's iso endpoint every 1 ms
                    // (bInterval 4) rather than every microframe (bInterval 1). Audio's 192 B packets then go out once
                    // per ms, the right data rate. The usb sysmodule keeps the device's raw endpoint descriptors (it
                    // returned them from OpenUsbEp), so patch every copy of the DAC's OUT endpoint descriptor.
                    // shortcut: assumes a high-speed DAC (bInterval counts 125 us microframes); a full-speed UAC2 DAC
                    // already polls every 1 ms at bInterval 1 and would be slowed to 8 ms. Detect the speed to support one.
                    void SlowDownUsbEndpoints() {
                        if (g_alt.ep_interval >= 4) { Record("%016lx   slow-ep: bInterval %u, not patched\n", Pid(), g_alt.ep_interval); return; }
                        const u8 Pattern[] = { 0x07, 0x05, g_alt.ep_out, g_alt.ep_attr,
                                               static_cast<u8>(g_alt.ep_maxpkt), static_cast<u8>(g_alt.ep_maxpkt >> 8), g_alt.ep_interval };
                        const u64 usb_pid = g_usb_pid;
                        if (usb_pid == 0) { Record("%016lx   slow-ep: usb pid unknown\n", Pid()); return; }
                        ::Handle dbg = INVALID_HANDLE;
                        const ::Result rc = svcDebugActiveProcess(std::addressof(dbg), usb_pid);
                        if (R_FAILED(rc)) { Record("%016lx   slow-ep: attach usb (pid %lu) -> 0x%x\n", Pid(), usb_pid, rc); return; }
                        static u8 chunk[0x10000];
                        u32 patched = 0, regions = 0, scanned = 0, matches = 0, ro_matches = 0, read_fail = 0;
                        u64 first = 0, bytes = 0;
                        for (u64 addr = 0; regions < 4096; regions++) {
                            ::MemoryInfo mi = {}; u32 pi = 0;
                            if (R_FAILED(svcQueryDebugProcessMemory(std::addressof(mi), std::addressof(pi), dbg, addr))) break;
                            if (mi.perm == Perm_Rw && mi.type != MemType_Io && mi.size <= 0x10000000) {
                                scanned++;
                                // Chunks overlap by the pattern length so a match across a chunk edge is still found.
                                for (u64 off = 0; off < mi.size; off += sizeof(chunk) - sizeof(Pattern)) {
                                    const u64 n = std::min<u64>(sizeof(chunk), mi.size - off);
                                    if (R_FAILED(svcReadDebugProcessMemory(chunk, dbg, mi.addr + off, n))) { read_fail++; break; }
                                    bytes += n;
                                    for (u64 i = 0; i + sizeof(Pattern) <= n; i++) {
                                        if (std::memcmp(chunk + i, Pattern, sizeof(Pattern)) != 0) continue;
                                        matches++;
                                        if (mi.perm != Perm_Rw) { ro_matches++; continue; }
                                        const u8 four = 4;
                                        if (R_SUCCEEDED(svcWriteDebugProcessMemory(dbg, std::addressof(four), mi.addr + off + i + 6, 1))) {
                                            if (patched++ == 0) first = mi.addr + off + i;
                                            chunk[i + 6] = 4;
                                        }
                                    }
                                    if (n < sizeof(chunk)) break;
                                }
                            }
                            const u64 next = mi.addr + mi.size;
                            if (next <= addr) break;
                            addr = next;
                        }
                        svcCloseHandle(dbg);
                        Record("%016lx   slow-ep: usb pid %lu, %u regions, %u scanned (%lu KB, %u read failures), %u matches (%u read-only), patched %u (first at %lx)\n",
                               Pid(), usb_pid, regions, scanned, bytes / 1024, read_fail, matches, ro_matches, patched, first);
                    }

                    u8 m_alt_info[2][0x200];
                    size_t m_alt_len[2] = {};
                    int m_dev_alt = -1;
                    bool m_slowed = false;

                    // UAC1 has no clock entities and audio sends no rate request, so a DAC left at 44.1 kHz would play
                    // audio's 48 kHz stream slow. Set the clock the playback stream uses to 48 kHz (UAC2 SET_CUR on
                    // CS_SAM_FREQ_CONTROL), with audio's own control buffer holding the value. A fixed clock may stall it.
                    bool SwapAudioWord(u32 *old, u32 value) {
                        ::Handle dbg = INVALID_HANDLE;
                        ::Result rc = svcDebugActiveProcess(std::addressof(dbg), static_cast<u64>(m_client_info.process_id));
                        if (R_SUCCEEDED(rc) && old != nullptr) rc = svcReadDebugProcessMemory(old, dbg, g_ctrl_buf, sizeof(*old));
                        if (R_SUCCEEDED(rc)) rc = svcWriteDebugProcessMemory(dbg, std::addressof(value), g_ctrl_buf, sizeof(value));
                        if (dbg != INVALID_HANDLE) svcCloseHandle(dbg);
                        if (R_FAILED(rc)) Record("%016lx   rate: audio buffer -> 0x%x\n", Pid(), rc);
                        return R_SUCCEEDED(rc);
                    }

                    void SetSampleRate() {
                        if (g_clock_id == 0 || g_ctrl_buf == 0) { Record("%016lx   rate: no clock (%u) or buffer\n", Pid(), g_clock_id); return; }
                        // The buffer may hold audio's data by now: save its 4 bytes and put them back afterwards.
                        u32 saved = 0;
                        const u32 rate = 48000;
                        if (!this->SwapAudioWord(std::addressof(saved), rate)) return;
                        ON_SCOPE_EXIT { this->SwapAudioWord(nullptr, saved); };
                        // The completion event is the one audio holds; clearing it after our transfer keeps audio's next wait honest.
                        ::Handle ev = INVALID_HANDLE;
                        ::Result rc = serviceDispatch(m_forward_service.get(), 6, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = std::addressof(ev));
                        if (R_FAILED(rc)) { Record("%016lx   rate: event -> 0x%x\n", Pid(), rc); return; }
                        ON_SCOPE_EXIT { svcCloseHandle(ev); };
                        const CtrlXferIn in = { 0x21, 0x01, 0x0100, static_cast<u16>((g_clock_id << 8) | g_ac_iface), 4, g_ctrl_buf };
                        rc = serviceDispatchIn(m_forward_service.get(), 5, in);
                        if (R_FAILED(rc)) { Record("%016lx   rate: SET_CUR -> 0x%x\n", Pid(), rc); return; }
                        s32 idx = 0;
                        rc = svcWaitSynchronization(std::addressof(idx), std::addressof(ev), 1, 200'000'000);
                        static_cast<void>(svcClearEvent(ev));
                        ::UsbHsXferReport rep = {};
                        if (R_SUCCEEDED(rc)) rc = serviceDispatch(m_forward_service.get(), 7,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { std::addressof(rep), sizeof(rep) } },
                        );
                        Record("%016lx   rate: SET_CUR 48000 on clock %u -> 0x%x, res 0x%x\n", Pid(), g_clock_id, rc, rep.res);
                    }
                    u64 m_cfg_addr = 0;
                    u16 m_cfg_len = 0;

                    // The descriptor sits in the client's memory (the usb sysmodule writes it there), and heap memory
                    // cannot be mapped into another process, so attach as a debugger for the copy, like dmnt cheats.
                    // The client's threads are suspended while attached; closing the handle resumes them.
                    void PatchConfig(::UsbHsXferReport *r) {
                        const u64 addr = m_cfg_addr;
                        m_cfg_addr = 0;
                        if (r->res != 0 || r->transferredSize < 9) return;

                        ::Handle dbg = INVALID_HANDLE;
                        ::Result rc = svcDebugActiveProcess(std::addressof(dbg), static_cast<u64>(m_client_info.process_id));
                        if (R_FAILED(rc)) { Record("%016lx   patch: DebugActiveProcess -> 0x%x\n", Pid(), rc); return; }
                        ON_SCOPE_EXIT { svcCloseHandle(dbg); };

                        u8 real[512];
                        const u32 got = std::min<u32>(r->transferredSize, sizeof(real));
                        rc = svcReadDebugProcessMemory(real, dbg, addr, got);
                        if (R_FAILED(rc)) { Record("%016lx   patch: read -> 0x%x\n", Pid(), rc); return; }

                        const u32 total = real[2] | (real[3] << 8);
                        if (real[1] != 0x02) return;
                        if (got >= total) {
                            // Full descriptor: rebuild. A device that is not a UAC2 DAC clears the cache and is left alone.
                            g_fake_len = 0;
                            Uac2Info info;
                            if (uac2_parse_config(real, total, std::addressof(info)) != 0) { Record("%016lx   patch: not UAC2, left alone\n", Pid()); return; }
                            const Uac2Alt *alt = uac2_pick_alt(std::addressof(info));
                            if (alt == nullptr) { Record("%016lx   patch: no usable alt\n", Pid()); return; }
                            const size_t n = uac1_build_config(real, std::addressof(info), alt, g_mode == 6, g_fake, sizeof(g_fake));
                            if (!CheckChain(g_fake, n)) { Record("%016lx   patch: built descriptor is malformed (%zu bytes)\n", Pid(), n); return; }
                            // Pad to the real wTotalLength: clients take wLength from the interface info (343) and may
                            // parse that much, so the tail must be skippable descriptors, not stale UAC2 bytes.
                            size_t len = n;
                            while (len < total && total <= sizeof(g_fake)) {
                                size_t rem = total - len;
                                size_t take = rem <= 255 ? rem : (rem - 255 >= 2 ? 255 : 253);
                                if (take < 2) break;
                                std::memset(g_fake + len, 0, take);
                                g_fake[len] = static_cast<u8>(take);
                                g_fake[len + 1] = 0xFF;  // unassigned type: parsers skip it by bLength
                                len += take;
                            }
                            g_fake[2] = static_cast<u8>(len);
                            g_fake[3] = static_cast<u8>(len >> 8);
                            if (!CheckChain(g_fake, len)) { Record("%016lx   patch: padded descriptor is malformed (%zu bytes)\n", Pid(), len); return; }
                            g_fake_len = len;
                            std::memcpy(g_real_hdr, real, sizeof(g_real_hdr));
                            g_alt = *alt;
                            g_clock_id = info.clock_id;
                            g_ac_iface = info.ac_iface;
                            Record("%016lx   patch: padded to %zu bytes\n", Pid(), len);
                            Record("%016lx   patch: UAC2 ac %u as %u clock %u alt %u (%uch %u-bit ep %02x maxpkt %x int %u) -> UAC1 %zu bytes\n", Pid(),
                                   info.ac_iface, info.as_iface, info.clock_id, alt->alt, alt->channels, alt->bits, alt->ep_out, alt->ep_maxpkt, alt->ep_interval, n);
                        }
                        if (g_fake_len == 0) return;
                        // A partial read (audio reads the 9-byte header first) is only patched for the DAC the cache came from.
                        if (got < total && std::memcmp(real, g_real_hdr, std::min<size_t>(got, sizeof(g_real_hdr))) != 0) return;

                        const u32 n = std::min<u32>(m_cfg_len, g_fake_len);
                        rc = svcWriteDebugProcessMemory(dbg, g_fake, addr, n);
                        if (R_SUCCEEDED(rc)) r->transferredSize = n;
                        Record("%016lx   patch: wrote %u bytes -> 0x%x\n", Pid(), n, rc);
                    }
            };
            static_assert(IsIUsbHsIfMitm<IfSession>);

            template<char Tag>
            class UsbHsService : public sf::MitmServiceImplBase {
                public:
                    using MitmServiceImplBase::MitmServiceImplBase;

                    static bool ShouldMitm(const sm::MitmProcessInfo &info) {
                        // hbl clients too, so the forwarding path can be tested by hand (tone test app) before a boot test.
                        const bool mitm = g_mode >= 3 && (info.program_id == AudioProgramId || (g_mode < 8 && info.override_status.IsHbl()));
                        Record("connect %s  program %016lx  pid %lu%s%s\n", Tag == 'a' ? "usb:hs:a" : "usb:hs  ",
                               static_cast<u64>(info.program_id), static_cast<u64>(info.process_id), Hbl(info), mitm ? "  -> MITM" : "");
                        return mitm;
                    }

                    // Each command runs the same command on the real service and logs it; results are returned unchanged.
                    Result QueryAllInterfaces(sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out, const ::UsbHsInterfaceFilter &filter) {
                        R_RETURN(this->Query(1, "QueryAllInterfaces", out_count, out, filter));
                    }

                    Result QueryAvailableInterfaces(sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out, const ::UsbHsInterfaceFilter &filter) {
                        if (g_mode == 8 && m_client_info.program_id == AudioProgramId) {
                            const s64 since = os::GetSystemTick().ToTimeSpan().GetMilliSeconds() - g_audio_reconnect_at.exchange(0);
                            if (since < 1500) {
                                Record("wake: holding audio's device query %ld ms\n", 1500 - since);
                                os::SleepThread(TimeSpan::FromMilliSeconds(1500 - since));
                            }
                        }
                        R_RETURN(this->Query(2, "QueryAvailableInterfaces", out_count, out, filter));
                    }

                    Result QueryAcquiredInterfaces(sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out) {
                        s32 count = 0;
                        const ::Result rc = serviceDispatchOut(m_forward_service.get(), 3, count,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { out.GetPointer(), out.GetSize() } },
                        );
                        Record("%016lx QueryAcquiredInterfaces -> 0x%x, %d\n", static_cast<u64>(m_client_info.program_id), rc, count);
                        if (R_SUCCEEDED(rc)) LogInterfaces(out, count);
                        out_count.SetValue(count);
                        R_RETURN(rc);
                    }

                    // Acquires the real interface, then hands the client our IfSession at the same domain object id.
                    Result AcquireUsbIf(sf::Out<sf::SharedPointer<IUsbHsIfMitm>> out, const sf::OutMapAliasBuffer &b0, const sf::OutMapAliasBuffer &b1, s32 id) {
                        ::Service sub;
                        const ::Result rc = serviceDispatchIn(m_forward_service.get(), 7, id,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out, SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { b0.GetPointer(), b0.GetSize() }, { b1.GetPointer(), b1.GetSize() } },
                            .out_num_objects = 1,
                            .out_objects = std::addressof(sub),
                        );
                        Record("%016lx AcquireUsbIf(id %d) -> 0x%x  (buffers 0x%zx, 0x%zx)\n", static_cast<u64>(m_client_info.program_id), id, rc, b0.GetSize(), b1.GetSize());
                        R_TRY(rc);

                        // The interface info returned here also carries bInterfaceProtocol; keep it consistent with the queries.
                        if (g_mode >= 4 && m_client_info.program_id == AudioProgramId) {
                            for (const auto *b : { std::addressof(b0), std::addressof(b1) }) {
                                if (b->GetSize() != sizeof(::UsbHsInterfaceInfo)) continue;
                                auto &d = reinterpret_cast<::UsbHsInterfaceInfo *>(b->GetPointer())->interface_desc;
                                if (d.bInterfaceClass == 1 && d.bInterfaceProtocol == 0x20) { d.bInterfaceProtocol = 0x00; Record("    acquire info: rewrote protocol 0x20 -> 0x00\n"); }
                            }
                        }

                        const sf::cmif::DomainObjectId target_object_id{serviceGetObjectId(std::addressof(sub))};
                        // Closing our object (client closes it, or its session dies) closes the real one too.
                        std::shared_ptr<::Service> fwd(new ::Service(sub), [parent = m_forward_service](::Service *s) { serviceClose(s); delete s; });
                        out.SetValue(sf::CreateSharedObjectEmplaced<IUsbHsIfMitm, IfSession>(std::move(fwd), m_client_info), target_object_id);
                        R_SUCCEED();
                    }

                    Result CreateInterfaceAvailableEvent(sf::OutCopyHandle out, u8 index, const ::UsbHsInterfaceFilter &filter) {
                        const struct { u8 index; u8 pad; ::UsbHsInterfaceFilter filter; } in = { index, 0, filter };
                        ::Handle h = INVALID_HANDLE;
                        const ::Result rc = serviceDispatchIn(m_forward_service.get(), 4, in,
                            .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
                            .out_handles = std::addressof(h),
                        );
                        Record("%016lx CreateInterfaceAvailableEvent(index %u) -> 0x%x\n", static_cast<u64>(m_client_info.program_id), index, rc);
                        LogFilter("event", filter);
                        if (R_SUCCEEDED(rc)) out.SetValue(h, true);
                        R_RETURN(rc);
                    }
                private:
                    Result Query(u32 cmd, const char *name, sf::Out<s32> &out_count, const sf::OutMapAliasBuffer &out, const ::UsbHsInterfaceFilter &filter) {
                        s32 count = 0;
                        const ::Result rc = serviceDispatchInOut(m_forward_service.get(), cmd, filter, count,
                            .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                            .buffers = { { out.GetPointer(), out.GetSize() } },
                        );
                        Record("%016lx %s -> 0x%x, %d\n", static_cast<u64>(m_client_info.program_id), name, rc, count);
                        LogFilter("query", filter);
                        if (R_SUCCEEDED(rc)) {
                            LogInterfaces(out, count);
                            if (g_mode >= 4 && m_client_info.program_id == AudioProgramId) HideUac2(out, count);
                        }
                        out_count.SetValue(count);
                        R_RETURN(rc);
                    }
            };

        }

    }

}

// usb:hs IClientRootSession (2.0.0+ ids, see libnx usbhs.c). Commands not listed are forwarded raw by the framework.
#define AMS_USBHS_MITM_INTERFACE_INFO(C, H) \
    AMS_SF_METHOD_INFO(C, H, 1, Result, QueryAllInterfaces,            (sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out, const ::UsbHsInterfaceFilter &filter), (out_count, out, filter)) \
    AMS_SF_METHOD_INFO(C, H, 2, Result, QueryAvailableInterfaces,      (sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out, const ::UsbHsInterfaceFilter &filter), (out_count, out, filter)) \
    AMS_SF_METHOD_INFO(C, H, 3, Result, QueryAcquiredInterfaces,       (sf::Out<s32> out_count, const sf::OutMapAliasBuffer &out),                                       (out_count, out))         \
    AMS_SF_METHOD_INFO(C, H, 4, Result, CreateInterfaceAvailableEvent, (sf::OutCopyHandle out, u8 index, const ::UsbHsInterfaceFilter &filter),                          (out, index, filter)) \
    AMS_SF_METHOD_INFO(C, H, 7, Result, AcquireUsbIf, (sf::Out<sf::SharedPointer<ams::uac2_bridge::IUsbHsIfMitm>> out, const sf::OutMapAliasBuffer &b0, const sf::OutMapAliasBuffer &b1, s32 id), (out, b0, b1, id))

AMS_SF_DEFINE_MITM_INTERFACE(ams::uac2_bridge, IUsbHsMitmInterface, AMS_USBHS_MITM_INTERFACE_INFO, 0x5AC20002)

namespace ams {

    namespace uac2_bridge {

        namespace {

            enum PortIndex { PortIndex_Hs, PortIndex_HsA, PortIndex_Count };

            using HsService  = UsbHsService<'h'>;
            using HsAService = UsbHsService<'a'>;
            static_assert(IsIUsbHsMitmInterface<HsService>);

            // Audio converts its session to a CMIF domain; the defaults (0 domains, no pointer buffer) would break it.
            struct ServerOptions {
                static constexpr size_t PointerBufferSize   = 0x1000;
                static constexpr size_t MaxDomains          = 8;
                static constexpr size_t MaxDomainObjects    = 0x400;
                static constexpr bool CanDeferInvokeRequest = false;
                static constexpr bool CanManageMitmServers  = true;
            };

            class ServerManager final : public sf::hipc::ServerManager<PortIndex_Count, ServerOptions, 16> {
                private:
                    virtual Result OnNeedsToAccept(int port_index, Server *server) override;
            };

            ServerManager g_server_manager;

            Result ServerManager::OnNeedsToAccept(int port_index, Server *server) {
                std::shared_ptr<::Service> fsrv;
                sm::MitmProcessInfo info;
                server->AcknowledgeMitmSession(std::addressof(fsrv), std::addressof(info));
                Record("accepted mitm session for program %016lx\n", static_cast<u64>(info.program_id));
                if (info.program_id == AudioProgramId && g_audio_connects++ > 0) g_audio_reconnect_at = os::GetSystemTick().ToTimeSpan().GetMilliSeconds();
                switch (port_index) {
                    case PortIndex_Hs:  R_RETURN(this->AcceptMitmImpl(server, sf::CreateSharedObjectEmplaced<IUsbHsMitmInterface, HsService>(decltype(fsrv)(fsrv), info), fsrv));
                    case PortIndex_HsA: R_RETURN(this->AcceptMitmImpl(server, sf::CreateSharedObjectEmplaced<IUsbHsMitmInterface, HsAService>(decltype(fsrv)(fsrv), info), fsrv));
                    AMS_UNREACHABLE_DEFAULT_CASE();
                }
            }

        }

    }

    namespace init {

        void InitializeSystemModule() {
            uac2_bridge::g_heap_handle = lmem::CreateExpHeap(uac2_bridge::g_heap_buffer, sizeof(uac2_bridge::g_heap_buffer), lmem::CreateOption_ThreadSafe);
            R_ABORT_UNLESS(sm::Initialize());
            fs::InitializeForSystem();
            fs::SetAllocator(uac2_bridge::Allocate, uac2_bridge::Deallocate);
            fs::SetEnabledAutoAbort(false);
            R_ABORT_UNLESS(fs::MountSdCard("sdmc"));
            ams::CheckApiVersion();
        }

        void FinalizeSystemModule() { /* ... */ }

        void Startup() {
            // libstratosphere's malloc returns nullptr until this runs; RegisterMitmServer allocates right after
            // sm installs the mitm, so a missing heap aborts us with the mitm live and hangs sm (froze the OS).
            alignas(os::MemoryPageSize) constinit static u8 s_malloc_buffer[256_KB];
            init::InitializeAllocator(s_malloc_buffer, sizeof(s_malloc_buffer));
        }

    }

    void Main() {
        os::SetThreadNamePointer(os::GetCurrentThread(), "uac2_bridge.Main");

        // Keep the previous boot's log: a freeze is only diagnosed after the reboot that follows it.
        static_cast<void>(fs::CreateDirectory("sdmc:/atmosphere/logs"));  // fails harmlessly if it exists
        static_cast<void>(fs::DeleteFile("sdmc:/atmosphere/logs/uac2-bridge.prev.log"));
        static_cast<void>(fs::RenameFile(uac2_bridge::LogPath, "sdmc:/atmosphere/logs/uac2-bridge.prev.log"));
        static_cast<void>(fs::CreateFile(uac2_bridge::LogPath, 0));

        // Settings: sdmc:/config/uac2-bridge/config.ini, read once here. Written with the defaults if missing.
        int mode = 8;
        {
            static constexpr char IniDir[]  = "sdmc:/config/uac2-bridge";
            static constexpr char IniPath[] = "sdmc:/config/uac2-bridge/config.ini";
            static constexpr char DefaultIni[] =
                "; uac2-bridge settings. Read once at boot: reboot after editing.\n"
                "; Lines starting with ; or # are comments.\n"
                ";\n"
                "; mode: what the module does. Default: 8.\n"
                ";   8 = normal use: UAC2 DACs play system and game audio (default)\n"
                ";   Modes 0-7 are for debugging and give no USB audio from a UAC2 DAC:\n"
                ";   0, 1, 2 = pass every client through unchanged (only logs which programs connect)\n"
                ";   3 = intercept the audio sysmodule (and homebrew apps) and log its USB calls, change nothing\n"
                ";   4 = like 3, and report UAC2 interfaces to audio as UAC1 (protocol 0x20 -> 0x00)\n"
                ";   5 = like 4, and rewrite the DAC's config descriptor into a UAC1 one\n"
                ";   6 = like 5, with a mute/volume feature unit in the UAC1 descriptor\n"
                ";   7 = reserved, behaves like 5\n"
                "[uac2-bridge]\n"
                "mode=8\n"
                ";\n"
                "; hold_alt: 1 = keep the DAC on its playback alt setting when audio restarts its stream, answering\n"
                ";   audio from cache (avoids a mute and re-lock in the DAC). 0 = pass every alt switch to the DAC.\n"
                ";   Default: 1.\n"
                "hold_alt=1\n";
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), IniPath, fs::OpenMode_Read))) {
                static_cast<void>(fs::CreateDirectory("sdmc:/config"));
                static_cast<void>(fs::CreateDirectory(IniDir));
                if (R_SUCCEEDED(fs::CreateFile(IniPath, sizeof(DefaultIni) - 1)) && R_SUCCEEDED(fs::OpenFile(std::addressof(f), IniPath, fs::OpenMode_Write))) {
                    static_cast<void>(fs::WriteFile(f, 0, DefaultIni, sizeof(DefaultIni) - 1, fs::WriteOption::Flush));
                    fs::CloseFile(f);
                }
            } else {
                static char buf[4096];
                size_t got = 0;
                if (R_FAILED(fs::ReadFile(std::addressof(got), f, 0, buf, sizeof(buf) - 1))) got = 0;
                fs::CloseFile(f);
                buf[got] = 0;
                // Each line: skip spaces; ignore comments and [sections]; "mode" [spaces] "=" [spaces] digit.
                for (char *line = buf; line != nullptr && *line; ) {
                    char *next = std::strchr(line, '\n');
                    if (next != nullptr) *next++ = 0;
                    while (*line == ' ' || *line == '\t') line++;
                    // Returns the digit after "key =", or -1.
                    const auto digit = [line](const char *key) -> int {
                        const size_t k = std::strlen(key);
                        if (std::strncmp(line, key, k) != 0) return -1;
                        const char *v = line + k;
                        while (*v == ' ' || *v == '\t') v++;
                        if (*v++ != '=') return -1;
                        while (*v == ' ' || *v == '\t') v++;
                        return (*v >= '0' && *v <= '9') ? *v - '0' : -1;
                    };
                    if (const int d = digit("mode"); d >= 0 && d <= 8) mode = d;
                    if (const int d = digit("hold_alt"); d == 0 || d == 1) uac2_bridge::g_hold_alt = d == 1;
                    line = next;
                }
            }
        }
        uac2_bridge::g_mode = mode;
        uac2_bridge::Record("uac2_bridge started, mode %d, hold_alt %d\n", mode, uac2_bridge::g_hold_alt);

        R_ABORT_UNLESS(os::CreateThread(std::addressof(uac2_bridge::g_flush_thread), uac2_bridge::FlushThread, nullptr,
                                        uac2_bridge::g_flush_stack, sizeof(uac2_bridge::g_flush_stack), os::LowestThreadPriority));
        os::StartThread(std::addressof(uac2_bridge::g_flush_thread));

        if (mode == 8) {
            // usb launches before audio; give it up to 5 s if we started first.
            ::Result rc = pmdmntInitialize();
            for (int i = 0; R_SUCCEEDED(rc) && i < 50; i++) {
                if (R_SUCCEEDED(pmdmntGetProcessId(std::addressof(uac2_bridge::g_usb_pid), 0x0100000000000006))) break;
                os::SleepThread(TimeSpan::FromMilliSeconds(100));
            }
            if (R_SUCCEEDED(rc)) pmdmntExit();
            uac2_bridge::Record("usb sysmodule pid %lu (pm:dmnt 0x%x)\n", uac2_bridge::g_usb_pid, rc);
        }

        // In every mode: mitm.lst declares both names at boot, so a name we don't install leaves its clients
        // (hid, audio) waiting forever. Modes below 3 install both and pass every client through.
        R_ABORT_UNLESS((uac2_bridge::g_server_manager.RegisterMitmServer<uac2_bridge::HsService>(uac2_bridge::PortIndex_Hs, sm::ServiceName::Encode("usb:hs"))));
        R_ABORT_UNLESS((uac2_bridge::g_server_manager.RegisterMitmServer<uac2_bridge::HsAService>(uac2_bridge::PortIndex_HsA, sm::ServiceName::Encode("usb:hs:a"))));
        uac2_bridge::Record("mitm installed (usb:hs, usb:hs:a)\n");

        uac2_bridge::g_server_manager.LoopProcess();
    }

}
