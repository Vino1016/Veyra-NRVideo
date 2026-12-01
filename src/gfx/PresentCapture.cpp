#include "veyra/gfx/PresentCapture.h"
#include "veyra/Log.h"

#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>
#include <thread>
#include <vector>

namespace veyra::gfx {
using Microsoft::WRL::ComPtr;
namespace {
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
// Frames per capture and optional region: VEYRA_AMD_PRESENT_CAPTURE_FRAMES (default 12,
// max 240) and VEYRA_AMD_PRESENT_CAPTURE_REGION=x,y,w,h (default: whole back buffer).
// Readbacks are preallocated at install so the present path never allocates.

struct Slot {
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total = 0;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format{};
    int64_t qpc = 0;
    UINT sync = 0, flags = 0;
    uintptr_t chain = 0;
    UINT presentId = 0;                 // GetLastPresentCount after this present
    DXGI_FRAME_STATISTICS stats{};      // latest displayed present at that moment
    bool statsOk = false;
};
// Frame statistics sampled on every present after a capture, to tell which
// captured presents actually reached a vblank (sync-0 presents can be replaced).
struct StatSample { UINT presentId; UINT displayedId; UINT refresh; int64_t syncQpc; int64_t qpc; };

struct State {
    std::mutex mutex;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    uint64_t fenceValue = 0;
    PresentFn present = nullptr;
    Present1Fn present1 = nullptr;
    bool installed = false;
    std::vector<Slot> slots;
    unsigned next = 0;
    bool armed = false;
    std::atomic<bool> writing{false};
    bool keyDown = false;
    std::filesystem::path dir;
    std::vector<StatSample> trail;      // filled for kTrail presents from arming
    unsigned frames = 12;
    bool region = false;
    D3D12_BOX box{};
};
constexpr size_t kTrail = 48;
State& state() { static State s; return s; }
thread_local bool inHook = false;

std::filesystem::path captureDirectory()
{
    wchar_t profile[MAX_PATH]{};
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    SYSTEMTIME t{}; GetLocalTime(&t);
    return std::filesystem::path(profile) / L"Pictures" / L"Veyra" /
        std::format(L"present-{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}

unsigned bytesPerPixel(DXGI_FORMAT f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u; // else R8G8B8A8 / B8G8R8A8 / R10G10B10A2
}

void writeAll(State* s, unsigned count, uint64_t lastValue, std::filesystem::path dir)
{
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (s->fence->GetCompletedValue() < lastValue) {
        s->fence->SetEventOnCompletion(lastValue, ev);
        WaitForSingleObject(ev, 5000);
    }
    CloseHandle(ev);
    std::error_code ec; std::filesystem::create_directories(dir, ec);
    LARGE_INTEGER freq{}; QueryPerformanceFrequency(&freq);
    unsigned written = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto& slot = s->slots[i];
        uint8_t* data = nullptr; D3D12_RANGE range{0, size_t(slot.total)};
        if (FAILED(slot.readback->Map(0, &range, reinterpret_cast<void**>(&data)))) continue;
        const unsigned bpp = bytesPerPixel(slot.format);
        const auto base = (dir / std::format(L"{:02}", i)).wstring();
        HANDLE f = CreateFileW((base + L".raw").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD n = 0;
            for (uint32_t y = 0; y < slot.height; ++y)
                WriteFile(f, data + slot.footprint.Offset + size_t(y) * slot.footprint.Footprint.RowPitch, slot.width * bpp, &n, nullptr);
            CloseHandle(f);
            const double ms = double(slot.qpc - s->slots[0].qpc) * 1000.0 / double(freq.QuadPart);
            const auto header = std::format("{} {} {} {} {:.3f} {} {} {:x} {} {} {}\n", slot.width, slot.height, unsigned(slot.format), bpp, ms, slot.sync, slot.flags, slot.chain,
                slot.presentId, slot.statsOk ? slot.stats.PresentCount : 0u, slot.statsOk ? slot.stats.SyncRefreshCount : 0u);
            HANDLE h = CreateFileW((base + L".txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { WriteFile(h, header.data(), DWORD(header.size()), &n, nullptr); CloseHandle(h); }
            ++written;
        }
        D3D12_RANGE none{0, 0}; slot.readback->Unmap(0, &none);
    }
    log::info("present-capture", std::format("written={} of {} to {}", written, count, dir.string()));
    s->writing.store(false);
}

void capture(IDXGISwapChain* chain, UINT sync, UINT flags, int presentedIndex)
{
    auto& s = state();
    const bool down = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
    std::lock_guard lock(s.mutex);
    if (!s.installed) return;
    if (down && !s.keyDown && !s.armed && !s.writing.load()) {
        s.armed = true; s.next = 0; s.dir = captureDirectory(); s.trail.clear(); s.trail.reserve(kTrail);
        log::info("present-capture", "armed (F6)");
    }
    s.keyDown = down;
    if (s.trail.size() < kTrail && (s.armed || s.writing.load() || !s.trail.empty())) {
        StatSample t{}; chain->GetLastPresentCount(&t.presentId);
        DXGI_FRAME_STATISTICS st{};
        if (SUCCEEDED(chain->GetFrameStatistics(&st))) { t.displayedId = st.PresentCount; t.refresh = st.SyncRefreshCount; t.syncQpc = st.SyncQPCTime.QuadPart; }
        LARGE_INTEGER q{}; QueryPerformanceCounter(&q); t.qpc = q.QuadPart;
        s.trail.push_back(t);
        if (s.trail.size() == kTrail) {
            std::string text = "presentId displayedId syncRefresh syncQpcMs qpcMs\n";
            LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
            const int64_t q0 = s.trail.front().qpc;
            for (const auto& e : s.trail)
                text += std::format("{} {} {} {:.3f} {:.3f}\n", e.presentId, e.displayedId, e.refresh,
                    e.syncQpc ? double(e.syncQpc - q0) * 1000.0 / double(f.QuadPart) : 0.0, double(e.qpc - q0) * 1000.0 / double(f.QuadPart));
            std::error_code ec; std::filesystem::create_directories(s.dir, ec);
            HANDLE h = CreateFileW((s.dir / L"frame-stats.txt").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) { DWORD n = 0; WriteFile(h, text.data(), DWORD(text.size()), &n, nullptr); CloseHandle(h); }
        }
    }
    if (!s.armed) return;
    ComPtr<IDXGISwapChain3> sc3;
    if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
    ComPtr<ID3D12Resource> bb;
    if (presentedIndex < 0 || FAILED(sc3->GetBuffer(UINT(presentedIndex), IID_PPV_ARGS(&bb)))) return;
    ComPtr<ID3D12Device> dev;
    if (FAILED(bb->GetDevice(IID_PPV_ARGS(&dev))) || dev.Get() != s.device.Get()) return;
    // The copy must run on the queue this swapchain presents on (XeSS creates its
    // own); a D3D12 swapchain returns that queue from GetDevice.
    ComPtr<ID3D12CommandQueue> presentQueue;
    if (FAILED(chain->GetDevice(IID_PPV_ARGS(&presentQueue))) || !presentQueue) presentQueue = s.queue;
    if (presentQueue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        log::warn("present-capture", "present queue is not a direct queue; capture cancelled");
        s.armed = false; return;
    }
    auto& slot = s.slots[s.next];
    auto d = bb->GetDesc();
    D3D12_BOX box{0, 0, 0, UINT(d.Width), d.Height, 1};
    if (s.region) {
        box = s.box;
        box.right = std::min<UINT>(box.right, UINT(d.Width)); box.bottom = std::min<UINT>(box.bottom, d.Height);
        if (box.left >= box.right || box.top >= box.bottom) { s.armed = false; return; }
        d.Width = box.right - box.left; d.Height = box.bottom - box.top;
    }
    UINT rows = 0; UINT64 rowBytes = 0, total = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    s.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    if (!slot.readback || slot.total < total) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = total; rd.Height = 1;
        rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        slot.readback.Reset();
        if (FAILED(s.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback)))) {
            log::warn("present-capture", "readback allocation failed; capture cancelled");
            s.armed = false; return;
        }
    }
    slot.footprint = fp; slot.total = total; slot.width = uint32_t(d.Width); slot.height = d.Height; slot.format = d.Format;
    if (FAILED(slot.alloc->Reset()) || FAILED(slot.list->Reset(slot.alloc.Get(), nullptr))) { s.armed = false; return; }
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    // Copied right after the native Present, on the presenting queue: the buffer
    // holds exactly what was presented until it is rendered again.
    b.Transition = {bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
    slot.list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = bb.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = slot.readback.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    slot.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    slot.list->ResourceBarrier(1, &b);
    if (FAILED(slot.list->Close())) { s.armed = false; return; }
    ID3D12CommandList* lists[] = {slot.list.Get()};
    presentQueue->ExecuteCommandLists(1, lists);
    presentQueue->Signal(s.fence.Get(), ++s.fenceValue);
    if (s.next == 0) log::info("present-capture", std::format("present queue {} the Veyra queue", presentQueue.Get() == s.queue.Get() ? "is" : "differs from"));
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    slot.qpc = now.QuadPart; slot.sync = sync; slot.flags = flags; slot.chain = reinterpret_cast<uintptr_t>(chain);
    slot.presentId = 0; chain->GetLastPresentCount(&slot.presentId);
    slot.statsOk = SUCCEEDED(chain->GetFrameStatistics(&slot.stats));
    if (++s.next == s.frames) {
        s.armed = false; s.writing.store(true);
        std::thread(writeAll, &s, s.frames, s.fenceValue, s.dir).detach();
    }
}

HRESULT STDMETHODCALLTYPE presentHook(IDXGISwapChain* chain, UINT sync, UINT flags)
{
    auto& s = state();
    const bool outer = !inHook;
    if (outer) inHook = true;
    int index = -1;
    if (ComPtr<IDXGISwapChain3> sc3; outer && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc3)))) index = int(sc3->GetCurrentBackBufferIndex());
    const HRESULT hr = s.present(chain, sync, flags);
    if (outer) { if (SUCCEEDED(hr)) capture(chain, sync, flags, index); inHook = false; }
    return hr;
}

HRESULT STDMETHODCALLTYPE present1Hook(IDXGISwapChain1* chain, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* params)
{
    auto& s = state();
    const bool outer = !inHook;
    if (outer) inHook = true;
    int index = -1;
    if (ComPtr<IDXGISwapChain3> sc3; outer && SUCCEEDED(chain->QueryInterface(IID_PPV_ARGS(&sc3)))) index = int(sc3->GetCurrentBackBufferIndex());
    const HRESULT hr = s.present1(chain, sync, flags, params);
    if (outer) { if (SUCCEEDED(hr)) capture(chain, sync, flags, index); inHook = false; }
    return hr;
}

bool patch(void** entry, void* hook, void** original)
{
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *original = *entry; *entry = hook;
    VirtualProtect(entry, sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(void*));
    return true;
}
} // namespace

bool presentCaptureInstall(ID3D12CommandQueue* queue, IDXGIFactory2* factory)
{
    auto& s = state();
    std::lock_guard lock(s.mutex);
    if (s.installed || !queue || !factory) return s.installed;
    ComPtr<ID3D12Device> device;
    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))) return false;
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence)))) return false;
    {
        wchar_t v[64]{};
        if (GetEnvironmentVariableW(L"VEYRA_AMD_PRESENT_CAPTURE_FRAMES", v, 64) > 0) s.frames = std::clamp(unsigned(_wtoi(v)), 1u, 240u);
        if (GetEnvironmentVariableW(L"VEYRA_AMD_PRESENT_CAPTURE_REGION", v, 64) > 0) {
            int x = 0, y = 0, w = 0, h = 0;
            if (swscanf_s(v, L"%d,%d,%d,%d", &x, &y, &w, &h) == 4 && x >= 0 && y >= 0 && w > 0 && h > 0) {
                s.region = true; s.box = {UINT(x), UINT(y), 0, UINT(x + w), UINT(y + h), 1};
            }
        }
    }
    s.slots.resize(s.frames);
    for (auto& slot : s.slots) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.alloc))) ||
            FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.alloc.Get(), nullptr, IID_PPV_ARGS(&slot.list))))
            return false;
        slot.list->Close();
        if (s.region) {   // preallocate the region readback for 4-byte SDR formats; 8-byte formats re-allocate
            const UINT64 pitch = (UINT64(s.box.right - s.box.left) * 4 + 255) & ~UINT64(255);
            const UINT64 bytes = pitch * (s.box.bottom - s.box.top);
            D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd{}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1;
            rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback)))) return false;
            slot.total = bytes;
        }
    }
    HWND window = CreateWindowExW(0, L"STATIC", L"veyra-present-capture", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return false;
    DXGI_SWAP_CHAIN_DESC1 desc{}; desc.Width = 16; desc.Height = 16; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1; desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> dummy;
    const HRESULT hr = factory->CreateSwapChainForHwnd(queue, window, &desc, nullptr, nullptr, &dummy);
    s.queue = queue; s.device = device;
    bool ok = false;
    if (SUCCEEDED(hr)) {
        void** vtable = *reinterpret_cast<void***>(dummy.Get());
        ok = patch(&vtable[8], reinterpret_cast<void*>(&presentHook), reinterpret_cast<void**>(&s.present)) &&
             patch(&vtable[22], reinterpret_cast<void*>(&present1Hook), reinterpret_cast<void**>(&s.present1));
    }
    dummy.Reset();
    DestroyWindow(window);
    if (!ok) { log::warn("present-capture", std::format("hook failed hr=0x{:08X}", unsigned(hr))); return false; }
    s.installed = true;
    log::info("present-capture", std::format("installed: F6 captures the next {} presented frames region={} {},{} {}x{}", s.frames, s.region,
        s.box.left, s.box.top, s.box.right - s.box.left, s.box.bottom - s.box.top));
    return true;
}
}
