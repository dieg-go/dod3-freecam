#include "overlay.h"
#include "input.h"
#include "log.h"
#include <d3d11.h>
#include <dxgi.h>
#include <MinHook.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <imgui_impl_dx11.h>
#include <atomic>
#include <mutex>

// Defined in imgui_impl_win32.cpp (guarded behind #if 0 in the header by default).
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace dod3 {

namespace {

using FnPresent = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using FnResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

constexpr size_t kVtablePresent = 8;
constexpr size_t kVtableResizeBuffers = 13;

FnPresent g_orig_present = nullptr;
FnResizeBuffers g_orig_resize_buffers = nullptr;
void* g_present_target = nullptr;
void* g_resize_target = nullptr;

std::recursive_mutex g_mu;
thread_local bool tl_in_present_lock = false;
std::atomic<bool> g_visible{ false };
std::atomic<bool> g_imgui_ready{ false };
std::atomic<bool> g_shutting_down{ false };
std::atomic<bool> g_want_capture_mouse{ false };
std::atomic<bool> g_want_text_input{ false };
std::atomic<OverlayDrawCallback> g_draw_cb{ nullptr };
std::atomic<OverlayPollCallback> g_poll_cb{ nullptr };

IDXGISwapChain* g_swap_chain = nullptr;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
HWND g_hwnd = nullptr;
UINT g_bb_width = 0;
UINT g_bb_height = 0;
bool g_wndproc_mouse_btn_seen = false;
bool g_polled_mouse_down[3] = { false, false, false };

void release_rtv_locked()
{
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

bool create_rtv_locked(IDXGISwapChain* swap_chain)
{
    if (!swap_chain || !g_device) return false;
    release_rtv_locked();

    ID3D11Texture2D* back_buffer = nullptr;
    HRESULT hr = swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back_buffer));
    if (FAILED(hr) || !back_buffer) {
        log_printf("[overlay] GetBuffer(0) failed: 0x%08lX", (unsigned long)hr);
        return false;
    }

    D3D11_TEXTURE2D_DESC bb_desc{};
    back_buffer->GetDesc(&bb_desc);
    g_bb_width = bb_desc.Width;
    g_bb_height = bb_desc.Height;

    hr = g_device->CreateRenderTargetView(back_buffer, nullptr, &g_rtv);
    back_buffer->Release();
    if (FAILED(hr) || !g_rtv) {
        log_printf("[overlay] CreateRenderTargetView failed: 0x%08lX", (unsigned long)hr);
        return false;
    }
    return true;
}

void apply_default_style()
{
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.ScrollbarRounding = 4.0f;
    style.WindowBorderSize = 1.0f;
    style.WindowPadding = ImVec2(10.0f, 10.0f);
    style.FramePadding = ImVec2(6.0f, 4.0f);
    style.ItemSpacing = ImVec2(8.0f, 6.0f);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.08f, 0.08f, 0.10f, 0.88f);
}

void teardown_imgui_locked()
{
    g_imgui_ready.store(false, std::memory_order_release);
    release_rtv_locked();
    if (ImGui::GetCurrentContext()) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (g_context) {
        g_context->Release();
        g_context = nullptr;
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
    }
    g_swap_chain = nullptr;
    g_hwnd = nullptr;
    g_bb_width = 0;
    g_bb_height = 0;
    g_wndproc_mouse_btn_seen = false;
    g_polled_mouse_down[0] = g_polled_mouse_down[1] = g_polled_mouse_down[2] = false;
}

bool init_imgui_locked(IDXGISwapChain* swap_chain)
{
    if (!swap_chain) return false;

    ID3D11Device* device = nullptr;
    HRESULT hr = swap_chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device));
    if (FAILED(hr) || !device) {
        log_printf("[overlay] SwapChain::GetDevice failed: 0x%08lX", (unsigned long)hr);
        return false;
    }

    ID3D11DeviceContext* context = nullptr;
    device->GetImmediateContext(&context);
    if (!context) {
        device->Release();
        log_printf("[overlay] Device::GetImmediateContext failed");
        return false;
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    hr = swap_chain->GetDesc(&desc);
    if (FAILED(hr) || !desc.OutputWindow) {
        context->Release();
        device->Release();
        log_printf("[overlay] SwapChain::GetDesc failed: 0x%08lX", (unsigned long)hr);
        return false;
    }

    g_swap_chain = swap_chain;
    g_device = device;
    g_context = context;
    g_hwnd = desc.OutputWindow;

    if (!create_rtv_locked(swap_chain)) {
        teardown_imgui_locked();
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    apply_default_style();

    if (!ImGui_ImplWin32_Init(g_hwnd)) {
        log_printf("[overlay] ImGui_ImplWin32_Init failed");
        teardown_imgui_locked();
        return false;
    }
    if (!ImGui_ImplDX11_Init(g_device, g_context)) {
        log_printf("[overlay] ImGui_ImplDX11_Init failed");
        teardown_imgui_locked();
        return false;
    }

    g_imgui_ready.store(true, std::memory_order_release);
    log_printf("[overlay] ImGui DX11 initialized (device=%p, hwnd=%p, %ux%u)",
               g_device, g_hwnd, desc.BufferDesc.Width, desc.BufferDesc.Height);
    return true;
}

HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain* swap_chain, UINT sync_interval, UINT flags)
{
    if (!g_shutting_down.load(std::memory_order_acquire)) {
        if (const OverlayPollCallback poll_cb = g_poll_cb.load(std::memory_order_acquire)) {
            poll_cb();
        }
    }

    if (!g_shutting_down.load(std::memory_order_acquire) && !g_visible.load(std::memory_order_acquire)) {
        if (g_polled_mouse_down[0] || g_polled_mouse_down[1] || g_polled_mouse_down[2]) {
            std::lock_guard<std::recursive_mutex> lk(g_mu);
            if (g_imgui_ready.load(std::memory_order_relaxed) && ImGui::GetCurrentContext()) {
                ImGuiIO& io = ImGui::GetIO();
                for (int i = 0; i < 3; i++) {
                    if (g_polled_mouse_down[i]) {
                        g_polled_mouse_down[i] = false;
                        io.AddMouseButtonEvent(i, false);
                    }
                }
            }
        }
    }

    if (!g_shutting_down.load(std::memory_order_acquire) && g_visible.load(std::memory_order_acquire)) {
        input_poll_window();
        std::lock_guard<std::recursive_mutex> lk(g_mu);
        struct PresentScope {
            PresentScope() { tl_in_present_lock = true; }
            ~PresentScope() { tl_in_present_lock = false; }
        } present_scope;
        if (!g_shutting_down.load(std::memory_order_acquire)) {
            if (g_swap_chain != swap_chain) {
                if (g_swap_chain) {
                    log_printf("[overlay] SwapChain changed (%p -> %p), reinitializing ImGui",
                               g_swap_chain, swap_chain);
                    teardown_imgui_locked();
                }
                init_imgui_locked(swap_chain);
            } else if (!g_rtv) {
                create_rtv_locked(swap_chain);
            }

            if (g_imgui_ready.load(std::memory_order_relaxed) && g_rtv && g_context) {
                ImGuiIO& io = ImGui::GetIO();
                io.MouseDrawCursor = true;

                ImGui_ImplDX11_NewFrame();
                input_set_thread_bypass(true);
                ImGui_ImplWin32_NewFrame();
                input_set_thread_bypass(false);

                // Keep DisplaySize matched to the DX11 backbuffer and scale cursor coordinates
                // from the Win32 client rect so clicks hit the exact rendered pixels under DPI scaling.
                if (g_bb_width > 0 && g_bb_height > 0) {
                    io.DisplaySize = ImVec2((float)g_bb_width, (float)g_bb_height);
                }

                const bool focused = input_is_focused();
                if (focused && g_hwnd) {
                    POINT pt{};
                    RECT rc{};
                    if (GetCursorPos(&pt) && ScreenToClient(g_hwnd, &pt) && GetClientRect(g_hwnd, &rc)) {
                        const int cw = rc.right - rc.left;
                        const int ch = rc.bottom - rc.top;
                        float mx = (float)pt.x;
                        float my = (float)pt.y;
                        if (cw > 0 && ch > 0 && g_bb_width > 0 && g_bb_height > 0) {
                            mx *= (float)g_bb_width / (float)cw;
                            my *= (float)g_bb_height / (float)ch;
                        }
                        io.AddMousePosEvent(mx, my);
                    }
                }

                // Fallback mouse button polling when DirectInput/RawInput suppresses WM_LBUTTONDOWN.
                if (!g_wndproc_mouse_btn_seen) {
                    constexpr int kMouseVks[3] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON };
                    for (int i = 0; i < 3; i++) {
                        const bool down = focused && input_key_down(kMouseVks[i]);
                        if (down != g_polled_mouse_down[i]) {
                            g_polled_mouse_down[i] = down;
                            io.AddMouseButtonEvent(i, down);
                        }
                    }
                }

                ImGui::NewFrame();

                if (const OverlayDrawCallback cb = g_draw_cb.load(std::memory_order_acquire)) {
                    cb();
                }

                g_want_capture_mouse.store(io.WantCaptureMouse, std::memory_order_relaxed);
                g_want_text_input.store(io.WantTextInput, std::memory_order_relaxed);

                ImGui::Render();

                ID3D11RenderTargetView* prev_rtv = nullptr;
                ID3D11DepthStencilView* prev_dsv = nullptr;
                g_context->OMGetRenderTargets(1, &prev_rtv, &prev_dsv);

                g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

                g_context->OMSetRenderTargets(1, &prev_rtv, prev_dsv);
                if (prev_rtv) prev_rtv->Release();
                if (prev_dsv) prev_dsv->Release();
            }
        }
    }

    return g_orig_present(swap_chain, sync_interval, flags);
}

HRESULT STDMETHODCALLTYPE hook_resize_buffers(IDXGISwapChain* swap_chain, UINT buffer_count, UINT width, UINT height,
                                              DXGI_FORMAT new_format, UINT swap_chain_flags)
{
    {
        std::lock_guard<std::recursive_mutex> lk(g_mu);
        if (swap_chain == g_swap_chain) {
            release_rtv_locked();
        }
    }
    return g_orig_resize_buffers(swap_chain, buffer_count, width, height, new_format, swap_chain_flags);
}

bool resolve_dxgi_vtable(void** out_present, void** out_resize)
{
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Dod3OverlayDummyWindowClass";
    RegisterClassExW(&wc);

    HWND dummy_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16,
                                      nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummy_hwnd) {
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1;
    sd.BufferDesc.Width = 16;
    sd.BufferDesc.Height = 16;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummy_hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* sc = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1 };

    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2,
                                               D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2,
                                           D3D11_SDK_VERSION, &sd, &sc, &dev, &fl, &ctx);
    }

    bool ok = false;
    if (SUCCEEDED(hr) && sc) {
        void** vtable = *reinterpret_cast<void***>(sc);
        *out_present = vtable[kVtablePresent];
        *out_resize = vtable[kVtableResizeBuffers];
        ok = (*out_present != nullptr && *out_resize != nullptr);
    } else {
        log_printf("[overlay] D3D11CreateDeviceAndSwapChain dummy failed: 0x%08lX", (unsigned long)hr);
    }

    if (sc) sc->Release();
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(dummy_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

}  // namespace

bool overlay_init()
{
    void* present_addr = nullptr;
    void* resize_addr = nullptr;
    if (!resolve_dxgi_vtable(&present_addr, &resize_addr)) {
        log_printf("[overlay] Failed to resolve IDXGISwapChain vtable");
        return false;
    }

    if (MH_CreateHook(present_addr, reinterpret_cast<void*>(&hook_present),
                      reinterpret_cast<void**>(&g_orig_present)) != MH_OK ||
        MH_EnableHook(present_addr) != MH_OK) {
        log_printf("[overlay] Failed to hook IDXGISwapChain::Present (%p)", present_addr);
        return false;
    }
    g_present_target = present_addr;

    if (MH_CreateHook(resize_addr, reinterpret_cast<void*>(&hook_resize_buffers),
                      reinterpret_cast<void**>(&g_orig_resize_buffers)) != MH_OK ||
        MH_EnableHook(resize_addr) != MH_OK) {
        log_printf("[overlay] Failed to hook IDXGISwapChain::ResizeBuffers (%p)", resize_addr);
        MH_DisableHook(g_present_target);
        g_present_target = nullptr;
        return false;
    }
    g_resize_target = resize_addr;

    log_printf("[overlay] Hooked IDXGISwapChain::Present=%p, ResizeBuffers=%p", present_addr, resize_addr);
    return true;
}

void overlay_shutdown()
{
    g_shutting_down.store(true, std::memory_order_release);
    g_visible.store(false, std::memory_order_release);

    if (g_present_target) {
        MH_DisableHook(g_present_target);
        g_present_target = nullptr;
    }
    if (g_resize_target) {
        MH_DisableHook(g_resize_target);
        g_resize_target = nullptr;
    }

    std::lock_guard<std::recursive_mutex> lk(g_mu);
    teardown_imgui_locked();
}

void overlay_set_draw_callback(OverlayDrawCallback cb)
{
    g_draw_cb.store(cb, std::memory_order_release);
}

void overlay_set_poll_callback(OverlayPollCallback cb)
{
    g_poll_cb.store(cb, std::memory_order_release);
}

void overlay_set_visible(bool visible)
{
    const bool prev = g_visible.exchange(visible, std::memory_order_acq_rel);
    if (!visible) {
        g_want_capture_mouse.store(false, std::memory_order_relaxed);
        g_want_text_input.store(false, std::memory_order_relaxed);
    }
    if (prev != visible) {
        input_on_overlay_visibility_changed(visible);
        log_printf("[overlay] %s", visible ? "visible" : "hidden");
    }
}

bool overlay_is_visible()
{
    return g_visible.load(std::memory_order_acquire);
}

bool overlay_wants_input()
{
    return g_visible.load(std::memory_order_acquire);
}

bool overlay_wants_mouse()
{
    return g_visible.load(std::memory_order_acquire) && g_want_capture_mouse.load(std::memory_order_relaxed);
}

bool overlay_wants_text_input()
{
    return g_visible.load(std::memory_order_acquire) && g_want_text_input.load(std::memory_order_relaxed);
}

bool overlay_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!g_visible.load(std::memory_order_acquire)) return false;
    if (tl_in_present_lock) return false;

    std::lock_guard<std::recursive_mutex> lk(g_mu);
    if (!g_imgui_ready.load(std::memory_order_acquire) || !ImGui::GetCurrentContext()) {
        return false;
    }

    input_set_thread_bypass(true);
    const LRESULT handled = ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
    input_set_thread_bypass(false);

    if (handled) return true;

    // While the overlay is open, swallow mouse/keyboard messages so clicks and typing
    // don't bleed through to the game underneath.
    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
        g_wndproc_mouse_btn_seen = true;
        return true;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEMOVE:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    case WM_CHAR:
    case WM_INPUT:
        return true;
    default:
        return false;
    }
}

}  // namespace dod3
