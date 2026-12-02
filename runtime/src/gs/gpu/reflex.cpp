// (ours, 2026-12-01) NVIDIA Reflex low-latency mode for the window (his Video Settings page: "NVIDIA Reflex: On / On + Boost").
//
// What it does. With Reflex on, the NVIDIA driver holds the emulation thread just before a frame starts (NvAPI_D3D_Sleep) so that the frame
// reaches the graphics card the moment the card is ready for it, instead of waiting in a queue of finished frames. The input of that frame
// is read after the wait, so it is younger when its picture reaches the screen. "Boost" also asks the card to keep its clocks up. It cuts
// latency when the CARD is the slow part (his 3x/4x drawing); when the processor is the slow part there is no queue and it changes little.
// It never changes a picture: only when frames start.
//
// How. NVAPI (NVIDIA's official interface, the driver's own nvapi64.dll; the function ids and structures below are from NVIDIA's public
// nvapi.h / nvapi_interface.h, github.com/NVIDIA/nvapi, MIT licence, fetched 2026-12-01 into D:\ratchet-sources\nvapi-dl). Its Reflex calls
// need the Direct3D 12 device that draws, and wgpu does not hand that out, so catch_device_creation() wraps D3D12CreateDevice the moment
// wgpu looks it up (wgpu loads d3d12.dll itself and asks GetProcAddress, through our exe's import table) and keeps the newest device.
// Nothing else is touched: no driver setting, no driver profile (his rule: never his drivers).
//
// Off (the default) = nothing runs beyond that one look-up wrapper: no NVAPI call, no sleep, no marker. PS2_REFLEX=1 (on) or 2 (on + boost)
// turns it on at start; the game's menu row uses ps2::set_reflex. Only Windows, Direct3D 12, an NVIDIA card; elsewhere reflex_available()
// stays false and the row says so.
#include "reflex.hpp"

#include "ps2/os.hpp"
#include "ps2/video.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#endif

namespace ps2 {
namespace {
std::atomic<int> g_reflex_mode{-1};  // -1: not read yet (PS2_REFLEX), 0 off, 1 on, 2 on + boost
std::atomic<bool> g_reflex_ok{false};
}  // namespace

void set_reflex(int mode) { g_reflex_mode.store(mode < 0 ? 0 : mode > 2 ? 2 : mode, std::memory_order_relaxed); }
int reflex_mode() {
    int m = g_reflex_mode.load(std::memory_order_relaxed);
    if (m < 0) {
        const int env = std::atoi(os::env("PS2_REFLEX").c_str());
        m = env < 0 ? 0 : env > 2 ? 2 : env;
        int expected = -1;
        if (!g_reflex_mode.compare_exchange_strong(expected, m)) m = expected;
    }
    return m;
}
bool reflex_available() { return g_reflex_ok.load(std::memory_order_relaxed); }
namespace {
std::atomic<std::uint64_t> g_handed{0};  // the frame the emulation thread last handed to the window (its present markers carry it)
}
void reflex_frame_start(std::uint64_t frame) { reflex::frame_start(frame); }
void reflex_frame_handed(std::uint64_t frame) {
    g_handed.store(frame, std::memory_order_relaxed);
    reflex::marker(reflex::kSimulationEnd, frame);
}
namespace reflex {
std::uint64_t handed_frame() { return g_handed.load(std::memory_order_relaxed); }
}
}  // namespace ps2

namespace ps2::reflex {

#ifdef _WIN32
namespace {

// --- NVAPI, the parts used (layouts as nvapi.h declares them; MAKE_NVAPI_VERSION(type, v) = sizeof(type) | v << 16) ---
using NvU8 = unsigned char;
using NvU32 = unsigned int;
using NvU64 = unsigned long long;
using NvBool = unsigned char;
struct NvSleepParams {  // NV_SET_SLEEP_MODE_PARAMS_V1
    NvU32 version;
    NvBool bLowLatencyMode;
    NvBool bLowLatencyBoost;
    NvU32 minimumIntervalUs;
    NvBool bUseMarkersToOptimize;
    NvBool bUseMinQueueTime;
    NvU8 rsvd[30];
};
struct NvMarkerParams {  // NV_LATENCY_MARKER_PARAMS_V1
    NvU32 version;
    NvU64 frameID;
    NvU32 markerType;  // NV_LATENCY_MARKER_TYPE
    NvU8 rsvd[56];
};
static_assert(sizeof(NvSleepParams) == 44, "NV_SET_SLEEP_MODE_PARAMS_V1 layout");
static_assert(sizeof(NvMarkerParams) == 80, "NV_LATENCY_MARKER_PARAMS_V1 layout");
constexpr NvU32 kInitialize = 0x0150e828, kSetSleepMode = 0xac1ca9e0, kSleep = 0x852cd1d2, kSetLatencyMarker = 0xd9984c05;  // nvapi_interface.h
using QueryInterface = void *(__cdecl *)(NvU32);
using InitFn = int(__cdecl *)();
using SetSleepModeFn = int(__cdecl *)(IUnknown *, NvSleepParams *);
using SleepFn = int(__cdecl *)(IUnknown *);
using MarkerFn = int(__cdecl *)(IUnknown *, NvMarkerParams *);

SetSleepModeFn g_set_sleep_mode = nullptr;
SleepFn g_sleep = nullptr;
MarkerFn g_marker = nullptr;

std::mutex g_device_lock;
IUnknown *g_device = nullptr;  // the newest Direct3D 12 device wgpu made (one reference of ours)

// --- catching the device ---
using CreateDeviceFn = HRESULT(WINAPI *)(IUnknown *, int, REFIID, void **);
CreateDeviceFn g_real_create = nullptr;
using GetProcFn = FARPROC(WINAPI *)(HMODULE, LPCSTR);
GetProcFn g_real_get_proc = nullptr;

// Is this adapter an NVIDIA card? (DXGI_ADAPTER_DESC.VendorId 0x10DE). wgpu makes a device on every adapter while it lists them (the card,
// then Windows' software renderer WARP) and keeps each one for later: on 2026-12-01 17:5x the newest device was WARP's and
// NvAPI_D3D_SetSleepMode answered -1. So only a device on an NVIDIA adapter is kept.
bool nvidia_adapter(IUnknown *adapter) {
    if (!adapter) return false;
    static const GUID kIidDxgiAdapter = {0x2411e7e1, 0x12ac, 0x4ccf, {0xbd, 0x14, 0x97, 0x98, 0xe8, 0x53, 0x4d, 0xc0}};  // IID_IDXGIAdapter
    struct AdapterDesc {  // DXGI_ADAPTER_DESC
        wchar_t Description[128];
        UINT VendorId, DeviceId, SubSysId, Revision;
        SIZE_T DedicatedVideoMemory, DedicatedSystemMemory, SharedSystemMemory;
        LUID AdapterLuid;
    };
    struct Adapter : IUnknown {  // IDXGIAdapter's table after IUnknown: SetPrivateData, SetPrivateDataInterface, GetPrivateData, GetParent, EnumOutputs, GetDesc
        virtual HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void *) = 0;
        virtual HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown *) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT *, void *) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetParent(REFIID, void **) = 0;
        virtual HRESULT STDMETHODCALLTYPE EnumOutputs(UINT, void **) = 0;
        virtual HRESULT STDMETHODCALLTYPE GetDesc(AdapterDesc *) = 0;
    };
    void *p = nullptr;
    if (FAILED(adapter->QueryInterface(kIidDxgiAdapter, &p)) || !p) return false;
    auto *a = static_cast<Adapter *>(p);
    AdapterDesc d = {};
    const bool nv = SUCCEEDED(a->GetDesc(&d)) && d.VendorId == 0x10DE;
    a->Release();
    return nv;
}

HRESULT WINAPI create_device(IUnknown *adapter, int level, REFIID riid, void **out) {
    const HRESULT hr = g_real_create(adapter, level, riid, out);
    if (SUCCEEDED(hr) && out && *out && nvidia_adapter(adapter)) {
        IUnknown *dev = static_cast<IUnknown *>(*out);
        dev->AddRef();
        std::lock_guard<std::mutex> hold(g_device_lock);
        if (g_device) g_device->Release();
        g_device = dev;
    }
    return hr;
}

FARPROC WINAPI get_proc(HMODULE module, LPCSTR name) {
    FARPROC p = g_real_get_proc(module, name);
    if (p && reinterpret_cast<std::uintptr_t>(name) > 0xFFFF && std::strcmp(name, "D3D12CreateDevice") == 0) {
        g_real_create = reinterpret_cast<CreateDeviceFn>(p);
        return reinterpret_cast<FARPROC>(&create_device);
    }
    return p;
}

bool load_nvapi() {
    HMODULE nv = LoadLibraryA("nvapi64.dll");  // the driver's own; not there = not an NVIDIA card
    if (!nv) return false;
    const auto query = reinterpret_cast<QueryInterface>(reinterpret_cast<void *>(GetProcAddress(nv, "nvapi_QueryInterface")));
    if (!query) return false;
    const auto init = reinterpret_cast<InitFn>(query(kInitialize));
    if (!init || init() != 0) return false;
    g_set_sleep_mode = reinterpret_cast<SetSleepModeFn>(query(kSetSleepMode));
    g_sleep = reinterpret_cast<SleepFn>(query(kSleep));
    g_marker = reinterpret_cast<MarkerFn>(query(kSetLatencyMarker));
    return g_set_sleep_mode && g_sleep;
}

IUnknown *device() {
    std::lock_guard<std::mutex> hold(g_device_lock);
    return g_device;
}

int g_applied = -1;  // the mode the driver was last told (emulation thread)

// PS2_REFLEX_AGE=1 (measuring, any mode): how old a frame's pad reading is when its picture leaves wgpuSurfacePresent, averaged per 600
// pictures ("[reflex-age]" lines). PresentMon's time from the present call to the screen adds the rest of input-to-screen.
const bool g_age_on = !ps2::os::env("PS2_REFLEX_AGE").empty();
std::atomic<long long> g_latched[64] = {};
long long now_qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
void note_age(std::uint64_t frame) {
    static double sum = 0, worst = 0;
    static int n = 0;
    const long long at = g_latched[frame % 64].load(std::memory_order_relaxed);
    if (!at) return;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    const double ms = static_cast<double>(now_qpc() - at) * 1000.0 / static_cast<double>(f.QuadPart);
    if (ms < 0 || ms > 1000) return;
    sum += ms;
    if (ms > worst) worst = ms;
    if (++n == 600) {
        std::fprintf(stderr, "[reflex-age] mode %d: pads read to present end, average %.2f ms, worst %.2f ms (600 pictures)\n", ps2::reflex_mode(), sum / n, worst);
        sum = worst = 0;
        n = 0;
    }
}

}  // namespace

void catch_device_creation() {
    static bool done = false;
    if (done) return;
    done = true;
    // our exe's import table: every kernel32 entry named GetProcAddress (the Rust parts have tables of their own) points at get_proc
    auto *base = reinterpret_cast<std::uint8_t *>(GetModuleHandleA(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY &dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    int patched = 0;
    for (auto *imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (_stricmp(reinterpret_cast<const char *>(base + imp->Name), "kernel32.dll") != 0 || !imp->OriginalFirstThunk) continue;
        auto *names = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->OriginalFirstThunk);
        auto *slots = reinterpret_cast<IMAGE_THUNK_DATA *>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const auto *by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME *>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char *>(by_name->Name), "GetProcAddress") != 0) continue;
            if (!g_real_get_proc) g_real_get_proc = reinterpret_cast<GetProcFn>(slots->u1.Function);
            DWORD old = 0;
            if (VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, PAGE_READWRITE, &old)) {
                slots->u1.Function = reinterpret_cast<std::uintptr_t>(&get_proc);
                VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, old, &old);
                ++patched;
            }
        }
    }
    if (!g_real_get_proc) g_real_get_proc = reinterpret_cast<GetProcFn>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetProcAddress")));
    (void)patched;
}

void device_ready() {
    const bool ok = device() && load_nvapi();
    g_reflex_ok.store(ok, std::memory_order_relaxed);
    std::fprintf(stderr, "[reflex] %s; mode at start: %s\n", ok ? "NVIDIA Reflex available (Direct3D 12 device caught, NVAPI loaded)" : "not available (needs Direct3D 12 on an NVIDIA card)",
                 reflex_mode() == 2 ? "on + boost" : reflex_mode() == 1 ? "on" : "off");
}

void frame_start(std::uint64_t frame) {
    const int mode = reflex_mode();
    if (!g_reflex_ok.load(std::memory_order_relaxed) || (mode == 0 && g_applied <= 0)) {  // off and the driver never told otherwise: nothing at all
        if (g_age_on) g_latched[frame % 64].store(now_qpc(), std::memory_order_relaxed);
        return;
    }
    IUnknown *dev = device();
    if (mode != g_applied) {
        NvSleepParams p = {};
        p.version = sizeof p | 1u << 16;
        p.bLowLatencyMode = mode >= 1;
        p.bLowLatencyBoost = mode == 2;
        p.bUseMarkersToOptimize = mode >= 1 && g_marker;
        const int r = g_set_sleep_mode(dev, &p);
        std::fprintf(stderr, "[reflex] mode %s (NvAPI_D3D_SetSleepMode %d)\n", mode == 2 ? "on + boost" : mode == 1 ? "on" : "off", r);
        g_applied = mode;
    }
    if (mode != 0) {
        g_sleep(dev);
        marker(kSimulationStart, frame);
        marker(kInputSample, frame);
    }
    if (g_age_on) g_latched[frame % 64].store(now_qpc(), std::memory_order_relaxed);
}

void marker(int type, std::uint64_t frame) {
    if (g_age_on && type == kPresentEnd) note_age(frame);
    if (!g_marker ||!g_reflex_ok.load(std::memory_order_relaxed) || reflex_mode() == 0) return;
    NvMarkerParams p = {};
    p.version = sizeof p | 1u << 16;
    p.frameID = frame;
    p.markerType = static_cast<NvU32>(type);
    g_marker(device(), &p);
}

#else
void catch_device_creation() {}
void device_ready() {}
void frame_start(std::uint64_t) {}
void marker(int, std::uint64_t) {}
#endif

}  // namespace ps2::reflex
