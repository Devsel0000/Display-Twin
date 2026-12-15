#include "app/HostController.h"
#include "app/HostConfig.h"
#include "app/Resource.h"
#include "network/NetworkInfo.h"

#include "imgui.h"
#include "qrcodegen.hpp"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <windows.h>

#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "d3d11.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

// imgui_impl_win32.h intentionally omits this declaration (wrapped in #if 0)
// to avoid dragging <windows.h> into the header; it asks callers to copy it
// in directly.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

// ----- D3D11 device/swapchain bound to the main window -----
// Separate from ScreenCapture's D3D11 device (that one exists only while
// streaming, on the worker thread, bound to the desktop duplication
// adapter). This one exists for the lifetime of the GUI window and is what
// Dear ImGui renders into.
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
IDXGISwapChain* g_swapChain = nullptr;
ID3D11RenderTargetView* g_renderTargetView = nullptr;

void CreateRenderTarget() {
    ID3D11Texture2D* backBuffer = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (backBuffer) {
        g_device->CreateRenderTargetView(backBuffer, nullptr, &g_renderTargetView);
        backBuffer->Release();
    }
}

void CleanupRenderTarget() {
    if (g_renderTargetView) { g_renderTargetView->Release(); g_renderTargetView = nullptr; }
}

bool CreateDeviceD3D(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL obtained;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain, &g_device, &obtained, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            levels, 2, D3D11_SDK_VERSION, &sd, &g_swapChain, &g_device, &obtained, &g_context);
    }
    if (FAILED(hr)) return false;
    CreateRenderTarget();
    return true;
}

void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) return true;

    switch (msg) {
    case WM_SIZE:
        if (g_device && wParam != SIZE_MINIMIZED) {
            CleanupRenderTarget();
            g_swapChain->ResizeBuffers(0, LOWORD(lParam), HIWORD(lParam), DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
        }
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;  // Disable ALT opening the (nonexistent) window menu.
        break;
    case WM_GETMINMAXINFO: {
        // Below this the connection card and controls no longer fit, and
        // the log - the one area meant to flex - would be squeezed out.
        MINMAXINFO* info = reinterpret_cast<MINMAXINFO*>(lParam);
        info->ptMinTrackSize.x = 480;
        info->ptMinTrackSize.y = 600;
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ----- Theme -----
// One blue family for both themes, built on #E3F2FD / #90CAF9 / #2196F3 /
// #0D47A1. Neutrals (page, card, borders, muted text) are tints and shades
// of those four, so light and dark read as the same product.
struct Theme {
    ImVec4 pageBg, cardBg, cardBorder, frameBg, frameBgHover;
    ImVec4 text, textMuted, accent, accentText;
    ImVec4 bannerBg, bannerBorder, bannerLabel, bannerValue;
    // Status and log colours differ per theme: the bright tones that read
    // on the dark ground drop to ~2:1 on the light one.
    ImVec4 statusWait, statusLive;
    ImVec4 logError, logWarn, logNet, logPen, logSession;
};

ImVec4 Rgb(int r, int g, int b, float a = 1.0f) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

Theme MakeTheme(bool dark) {
    if (dark) {
        Theme t;
        t.pageBg = Rgb(8, 17, 29);           // #0D47A1 taken almost to black
        t.cardBg = Rgb(14, 27, 44);
        t.cardBorder = Rgb(38, 64, 98);
        t.frameBg = Rgb(11, 22, 36);
        t.frameBgHover = Rgb(19, 36, 58);
        t.text = Rgb(240, 248, 255);         // high contrast clear white-blue
        t.textMuted = Rgb(176, 202, 228);    // clearly visible readable muted text
        t.accent = Rgb(144, 202, 249);       // #90CAF9 - the light blue carries on a dark ground
        t.accentText = Rgb(13, 71, 161);     // #0D47A1 on #90CAF9, ~5.5:1
        t.bannerBg = Rgb(13, 71, 161);       // #0D47A1
        t.bannerBorder = Rgb(25, 98, 196);
        t.bannerLabel = Rgb(144, 202, 249);  // #90CAF9
        t.bannerValue = Rgb(227, 242, 253);  // #E3F2FD
        t.statusWait = Rgb(209, 158, 56);
        t.statusLive = Rgb(77, 184, 107);
        t.logError = Rgb(250, 102, 102);
        t.logWarn = Rgb(250, 191, 64);
        t.logNet = Rgb(115, 191, 250);
        t.logPen = Rgb(128, 217, 140);
        t.logSession = Rgb(102, 217, 230);
        return t;
    }
    Theme t;
    t.pageBg = Rgb(244, 249, 254);           // #E3F2FD lifted toward white
    t.cardBg = Rgb(255, 255, 255);
    t.cardBorder = Rgb(214, 233, 251);
    t.frameBg = Rgb(244, 249, 254);
    t.frameBgHover = Rgb(227, 242, 253);     // #E3F2FD
    t.text = Rgb(11, 31, 58);                // #0D47A1 taken toward black
    // Light values checked against WCAG: every text colour >= 4.5:1 on its ground.
    t.textMuted = Rgb(70, 96, 126);          // 5.9:1 on the page
    t.accent = Rgb(21, 101, 192);            // #1565C0 - white labels 5.7:1 (#2196F3 was 3.1:1)
    t.accentText = Rgb(255, 255, 255);
    // The address plate is the same solid #0D47A1 block in both themes.
    t.bannerBg = Rgb(13, 71, 161);           // #0D47A1
    t.bannerBorder = Rgb(13, 71, 161);
    t.bannerLabel = Rgb(144, 202, 249);      // #90CAF9
    t.bannerValue = Rgb(227, 242, 253);      // #E3F2FD
    t.statusWait = Rgb(154, 103, 0);
    t.statusLive = Rgb(26, 127, 55);
    t.logError = Rgb(192, 40, 40);
    t.logWarn = Rgb(154, 103, 0);
    t.logNet = Rgb(21, 101, 192);
    t.logPen = Rgb(26, 127, 55);
    t.logSession = Rgb(0, 118, 128);
    return t;
}

ImVec4 Scale(ImVec4 c, float f) {
    return ImVec4(c.x * f, c.y * f, c.z * f, c.w);
}

// Applies the theme to Dear ImGui's style and the DWM title bar, so the
// native window chrome doesn't clash with a dark client area.
void ApplyTheme(const Theme& t, HWND hwnd, bool dark) {
    ImGuiStyle& style = ImGui::GetStyle();
    ImVec4* c = style.Colors;

    c[ImGuiCol_WindowBg] = t.pageBg;
    c[ImGuiCol_ChildBg] = t.cardBg;
    c[ImGuiCol_Border] = t.cardBorder;
    c[ImGuiCol_Text] = t.text;
    c[ImGuiCol_TextDisabled] = t.textMuted;
    c[ImGuiCol_FrameBg] = t.frameBg;
    c[ImGuiCol_FrameBgHovered] = t.frameBgHover;
    c[ImGuiCol_FrameBgActive] = t.frameBgHover;
    c[ImGuiCol_Button] = t.accent;
    c[ImGuiCol_ButtonHovered] = Scale(t.accent, 1.08f);
    c[ImGuiCol_ButtonActive] = Scale(t.accent, 0.92f);
    c[ImGuiCol_Header] = t.accent;
    c[ImGuiCol_HeaderHovered] = Scale(t.accent, 1.08f);
    c[ImGuiCol_HeaderActive] = Scale(t.accent, 0.92f);
    c[ImGuiCol_CheckMark] = t.accent;
    c[ImGuiCol_SliderGrab] = t.accent;
    c[ImGuiCol_SliderGrabActive] = Scale(t.accent, 0.92f);
    c[ImGuiCol_Separator] = t.cardBorder;
    c[ImGuiCol_SeparatorHovered] = t.accent;
    c[ImGuiCol_ScrollbarBg] = t.pageBg;
    // Tooltips and the QR modal: left at ImGui's near-black default, the
    // light theme drew dark text on it (the Auto tooltip vanished).
    c[ImGuiCol_PopupBg] = t.cardBg;
    c[ImGuiCol_TitleBg] = t.frameBgHover;
    c[ImGuiCol_TitleBgActive] = t.frameBgHover;
    c[ImGuiCol_TitleBgCollapsed] = t.frameBgHover;

    style.WindowPadding = ImVec2(12, 8);
    style.FramePadding = ImVec2(7, 3);
    style.ItemSpacing = ImVec2(8, 5);
    style.ItemInnerSpacing = ImVec2(5, 4);
    style.ChildRounding = 8.0f;
    style.FrameRounding = 6.0f;
    style.GrabRounding = 6.0f;
    style.ChildBorderSize = 1.0f;
    style.WindowRounding = 0.0f;  // Fills the whole client area - no floating-window corners.
    style.ScrollbarSize = 12.0f;
    style.PopupBorderSize = 1.0f;
    style.DisabledAlpha = 0.75f;  // Rows stay readable while streaming locks them (0.6 gave 2.2:1).

    BOOL darkAttr = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkAttr, sizeof(darkAttr));
}

// ----- App state -----

struct AppState {
    HostController controller;
    bool isRunning = false;
    bool darkMode = false;
    // Off by default so the host window can sit in a stream or recording
    // without showing anyone's addresses; the "Show IP" button flips it.
    bool showIps = false;
    Theme theme = MakeTheme(false);
    // Narrow window: the step-by-step layout. Once the user drags the
    // window wide enough, the two-pane layout (settings left, diagnostics and
    // log right). See kWideEnter / kWideExit.
    bool wideLayout = false;

    char androidIp[64] = "";
    bool autoAndroidIp = true;
    int videoPort = DISPLAY_TWIN_VIDEO_PORT;
    int inputPort = DISPLAY_TWIN_INPUT_PORT;
    int fps = kTargetFramerate;
    int bitrateKbps = kVideoBitrateKbps;

    std::string bannerLabel;   // Small caption line; empty when bannerValue is a single free-form message.
    std::string bannerValue;
    std::string tetherAdapterName;  // Shown under the address, e.g. "Ethernet 2".
    double copiedAt = -10.0;        // ImGui time of the last Copy, for the "Copied" flash.

    unsigned long tetherIfIndex = 0;
    bool tetherHasAdapter = false;
    bool tetherAutoMetric = true;

    // PC addresses shown as QR codes for the tablet to scan (see DrawQrModal).
    std::string qrUsbIp, qrWifiIp;
    int qrActiveTab = 0;  // 0: USB tethering, 1: Wi-Fi (single QR toggle to prevent wrong scan)

    struct LogEntry {
        ImGuiID id = 0;
        std::string text;
        // Wrapped height cache: recomputed when the log width or Show IP changes.
        float wrapW = -1.0f;
        bool wrapMasked = false;
        float wrapH = 0.0f;
    };
    std::mutex logMutex;
    std::vector<LogEntry> logLines;
    ImGuiID nextLogId = 1;

    // Matches the fonts used in the Display Twin host-UI mockup
    // (display-twin-host-concepts.html): Manrope for everything, JetBrains
    // Mono for anything that's actually a value (IP, ports, numbers, log).
    ImFont* sansFont = nullptr;      // Manrope - the default/body font, also used (bigger) for the title.
    ImFont* monoFont = nullptr;      // JetBrains Mono Regular - IP/port/target field values, log text.
    ImFont* monoBoldFont = nullptr;  // JetBrains Mono Bold - banner value, stat tile numbers.
};

// Replaces every dotted IPv4 address in `text` with a fixed placeholder.
std::string ShownIp(const AppState* state, const std::string& text) {
    return state->showIps ? text : MaskIps(text);
}

void CopyToBuffer(char* dst, size_t dstSize, const std::string& src) {
    const size_t n = (src.size() < dstSize - 1) ? src.size() : dstSize - 1;
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

// Points at an RCDATA blob linked into the executable. Resource memory is
// owned by the loaded image and stays mapped for the life of the process,
// which is exactly what ImGui's atlas needs (since 1.92 the TTF bytes must
// outlive the atlas), so it is handed over with FontDataOwnedByAtlas=false.
bool FindResourceBytes(int id, void** data, int* size) {
    const HRSRC found = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!found) {
        return false;
    }
    const HGLOBAL loaded = LoadResource(nullptr, found);
    if (!loaded) {
        return false;
    }
    void* bytes = LockResource(loaded);
    const DWORD len = SizeofResource(nullptr, found);
    if (!bytes || len == 0) {
        return false;
    }
    *data = bytes;
    *size = static_cast<int>(len);
    return true;
}

// Adds one of the embedded UI fonts to the atlas. Returns nullptr if the
// resource is missing so the caller can fall back to a system font.
ImFont* AddEmbeddedFont(ImGuiIO& io, int resourceId, float sizePixels) {
    void* data = nullptr;
    int size = 0;
    if (!FindResourceBytes(resourceId, &data, &size)) {
        return nullptr;
    }
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false;  // Resource memory - the atlas must not free it.
    return io.Fonts->AddFontFromMemoryTTF(data, size, sizePixels, &cfg);
}

void AppendLog(AppState* state, const std::string& line) {
    std::lock_guard<std::mutex> lock(state->logMutex);
    state->logLines.push_back(AppState::LogEntry{ state->nextLogId++, line });
    // Keep the panel from growing without bound over a long session.
    if (state->logLines.size() > 1000) {
        state->logLines.erase(state->logLines.begin(), state->logLines.begin() + (state->logLines.size() - 1000));
    }
}

// Lists the PC's active IPv4 adapters in the log and, when a USB tethering
// adapter is found, fills the Android IP field with its gateway. With USB
// tethering the tablet acts as the gateway for the RNDIS link, so the
// gateway address IS the tablet - which saves the user from reading
// ipconfig and guessing which of the two addresses is which.
void DetectNetwork(AppState* state, bool autoFill) {
    const std::vector<AdapterInfo> adapters = EnumerateIPv4Adapters();
    if (adapters.empty()) {
        AppendLog(state, "[Net] No active IPv4 adapter found.");
        return;
    }

    const AdapterInfo* best = nullptr;
    for (size_t i = 0; i < adapters.size(); ++i) {
        const AdapterInfo& adapter = adapters[i];
        std::string line = "[Net] ";
        line += adapter.likelyTethering ? "[USB tethering?] " : "[network] ";
        line += (adapter.name.empty() ? std::string("(unnamed adapter)") : adapter.name) + "  PC=" + adapter.ipv4;
        if (!adapter.gateway.empty()) {
            line += "  gateway(tablet?)=" + adapter.gateway;
        }
        line += adapter.usesAutomaticMetric
            ? "  metric=auto(" + std::to_string(adapter.currentMetric) + ")"
            : "  metric=fixed(" + std::to_string(adapter.currentMetric) + ")";
        AppendLog(state, line);
        if (!best && adapter.likelyTethering && !adapter.gateway.empty()) {
            best = &adapters[i];
        }
    }

    if (!best) {
        AppendLog(state, "[Net] No USB tethering adapter detected. Connect the cable, turn on "
                         "USB tethering on the tablet, then press Detect again.");
        state->bannerLabel.clear();
        state->bannerValue = "No USB tethering found - enable it on the tablet, then press Detect";
        state->tetherHasAdapter = false;
        return;
    }

    AppendLog(state, "[Net] Tablet address is most likely " + best->gateway +
                     " (via adapter '" + best->name + "').");
    AppendLog(state, "[Net] On the tablet, set PC IP to " + best->ipv4 + ".");
    if (autoFill) {
        CopyToBuffer(state->androidIp, sizeof(state->androidIp), best->gateway);
        AppendLog(state, "[Net] Android IP field set to " + best->gateway + ".");
    }

    // If a stream is already running (e.g. the user is pressing Detect again
    // after a tethering reconnect), follow the tablet to its new address
    // live instead of requiring a Stop/Start.
    if (state->isRunning) {
        state->controller.UpdateTabletIp(best->gateway);
    }

    state->tetherIfIndex = best->ifIndex;
    state->tetherHasAdapter = true;
    state->tetherAutoMetric = best->usesAutomaticMetric;
    state->tetherAdapterName = best->name;

    // The one value the user has to type by hand, called out big in the UI.
    state->bannerLabel = "On the tablet, enter this PC address";
    state->bannerValue = best->ipv4;
}

void FixNetworkPriority(AppState* state) {
    if (!state->tetherHasAdapter) return;
    const bool goingAuto = !state->tetherAutoMetric;
    const bool ok = goingAuto
        ? RestoreAdapterAutoMetric(state->tetherIfIndex)
        : DeprioritizeAdapterRoute(state->tetherIfIndex);
    if (ok) {
        state->tetherAutoMetric = goingAuto;
        AppendLog(state, goingAuto
            ? "[Net] Restored automatic route metric on the tethering adapter."
            : "[Net] Tethering adapter deprioritized (metric=9999) so it won't compete "
              "with your real internet connection for the default route.");
    } else {
        AppendLog(state, "[ERROR] Failed to change the adapter's route metric.");
    }
}

void ClampSettings(AppState* state) {
    if (state->videoPort < 1024) state->videoPort = 1024;
    if (state->videoPort > 65535) state->videoPort = 65535;
    if (state->inputPort < 1024) state->inputPort = 1024;
    if (state->inputPort > 65535) state->inputPort = 65535;
    if (state->fps < 1) state->fps = 1;
    if (state->fps > 240) state->fps = 240;
    if (state->bitrateKbps < 1000) state->bitrateKbps = 1000;
    if (state->bitrateKbps > 100000) state->bitrateKbps = 100000;
}

void StartHost(AppState* state) {
    if (state->isRunning) return;
    ClampSettings(state);

    HostSettings settings;
    settings.tabletIp = state->androidIp;
    settings.videoPort = state->videoPort;
    settings.inputPort = state->inputPort;
    settings.framerate = state->fps;
    settings.bitrateKbps = state->bitrateKbps;

    state->isRunning = true;
    state->controller.Start(settings, [state](const std::string& line) {
        AppendLog(state, line);  // Thread-safe - HostController invokes this on its worker thread.
    });
}

void StopHost(AppState* state) {
    if (!state->isRunning) return;
    state->controller.Stop();
    state->isRunning = false;
}

ImVec4 LogLineColor(const AppState* state, const std::string& line) {
    const Theme& t = state->theme;
    if (line.rfind("[ERROR]", 0) == 0) return t.logError;
    if (line.rfind("[WARN]", 0) == 0) return t.logWarn;
    if (line.rfind("[Stats]", 0) == 0) return t.textMuted;
    if (line.rfind("[Net]", 0) == 0) return t.logNet;
    if (line.rfind("[Pen]", 0) == 0) return t.logPen;
    if (line.rfind("[Session]", 0) == 0) return t.logSession;
    if (line.rfind("[Discovery]", 0) == 0) return t.logNet;
    if (line.rfind("[QoS]", 0) == 0) return t.logWarn;
    return t.text;
}

// Value font for the Connection card's Android IP / Ports / Target rows -
// a size bump over body text, but not as heavy/large as monoBoldFont (which
// is bold and meant for the banner/stat tiles).
constexpr float kValueFontSize = 20.0f;

// The rest of the type scale, in one place. Body text is what buttons,
// labels and step titles use; everything else is sized relative to it.
constexpr float kBodyFontSize = 18.0f;
constexpr float kTitleFontSize = 28.0f;        // "Display Twin", top-left
constexpr float kCaptionFontSize = 16.0f;      // banner caption, detection message
constexpr float kBannerValueFontSize = 44.0f;  // the PC IP to type on the tablet (shrinks to fit)
constexpr float kMetricLabelFontSize = 15.0f;  // diagnostics labels above their values
constexpr float kLogFontSize = 17.0f;          // readable mono log font
constexpr float kStartButtonHeight = 38.0f;

// Width just big enough for an EDITABLE field's current text at
// kValueFontSize plus room for the frame padding and caret, so a
// right-positioned InputText/InputInt sits flush against the row's right
// edge instead of floating in a wider fixed box. Measures in the mono font
// since that's what these fields actually render in - measuring in the
// wrong font is exactly what threw Ports/Target out of alignment with the
// Android IP row before.
float DynFieldWidth(const AppState* state, const char* text, float minWidth) {
    ImGui::PushFont(state->monoFont, kValueFontSize);
    const float w = ImGui::CalcTextSize(text).x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
    ImGui::PopFont();
    return w < minWidth ? minWidth : w;
}

// Width of a plain (non-editable) separator/unit label in a value row, e.g.
// "/" or "kbps" - measured for real instead of guessed, and also used to add
// a matching trailing inset to rows that end in plain text rather than an
// input field (an InputText/InputInt's own FramePadding otherwise makes
// input-ending rows sit slightly left of text-ending rows at the same
// nominal width).
float DynTextWidth(const AppState* state, const char* text) {
    ImGui::PushFont(state->monoFont, kValueFontSize);
    const float w = ImGui::CalcTextSize(text).x;
    ImGui::PopFont();
    return w;
}

// The narrow window shows the step-by-step layout; dragging it wider than
// kWideEnter switches to the two-pane layout, and it only switches back
// below kWideExit. The gap between the two is hysteresis: a window resting
// right on a single threshold would flip layouts every time a resize nudged
// it by a pixel.
constexpr float kWideEnter = 860.0f;
constexpr float kWideExit = 820.0f;


// Accent-filled button with the theme's on-accent text colour. ImGui draws
// button labels in ImGuiCol_Text by default, which on the dark theme's light
// accent left light-on-light labels.
bool AccentButton(const AppState* state, const char* label, const ImVec2& size = ImVec2(0, 0)) {
    ImGui::PushStyleColor(ImGuiCol_Text, state->theme.accentText);
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleColor();
    return pressed;
}

// Secondary action: a 1.5px outline, no fill, so the one filled button on
// screen (Start/Stop streaming) stays the obvious next step.
bool OutlineButton(const char* label, const ImVec2& size, ImVec4 border, ImVec4 text, ImVec4 hover) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, hover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, hover);
    ImGui::PushStyleColor(ImGuiCol_Border, border);
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.5f);
    const bool pressed = ImGui::Button(label, size);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(5);
    return pressed;
}

bool ThemedOutlineButton(const AppState* state, const char* label, const ImVec2& size = ImVec2(0, 0)) {
    const Theme& t = state->theme;
    // Light: #0D47A1 text reads better on the pale page than the #2196F3 border does.
    const ImVec4 text = state->darkMode ? t.accent : Rgb(13, 71, 161);
    return OutlineButton(label, size, t.accent, text, t.frameBgHover);
}

void ToggleTheme(AppState* state, HWND hwnd) {
    state->darkMode = !state->darkMode;
    state->theme = MakeTheme(state->darkMode);
    ApplyTheme(state->theme, hwnd, state->darkMode);
}

// Right-aligned theme toggle on the current line. rowStartX/rowWidth are the
// line's start and usable width, captured before anything was drawn on it.
void ThemeToggleAtRight(AppState* state, HWND hwnd, float rowStartX, float rowWidth) {
    const char* ipLabel = state->showIps ? "Hide IP" : "Show IP";
    const char* label = state->darkMode ? "Light" : "Dark";
    const float pad = ImGui::GetStyle().FramePadding.x * 2.0f;
    const float ipW = ImGui::CalcTextSize(ipLabel).x + pad;
    const float w = ImGui::CalcTextSize(label).x + pad;
    ImGui::SameLine(rowStartX + rowWidth - w - ImGui::GetStyle().ItemSpacing.x - ipW);
    if (ThemedOutlineButton(state, ipLabel)) state->showIps = !state->showIps;
    ImGui::SameLine();
    if (ThemedOutlineButton(state, label)) ToggleTheme(state, hwnd);
}

// The dot is drawn, not typed: Manrope has no U+25CF / U+25CB, and ImGui
// showed them as '?'.
void DrawStatus(AppState* state) {
    const ImVec4 color = state->isRunning ? state->theme.statusLive : state->theme.statusWait;
    const float r = 4.5f;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 c(p.x + r + 1.0f, p.y + ImGui::GetFrameHeight() * 0.5f);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (state->isRunning) {
        dl->AddCircleFilled(c, r, ImGui::GetColorU32(color));
    } else {
        dl->AddCircle(c, r - 0.75f, ImGui::GetColorU32(color), 0, 1.75f);
    }
    ImGui::Dummy(ImVec2(r * 2.0f + 2.0f, ImGui::GetFrameHeight()));
    ImGui::SameLine(0, 6.0f);
    ImGui::AlignTextToFramePadding();
    if (state->isRunning) {
        const HostStats& stats = state->controller.GetStats();
        ImGui::TextColored(color, "Streaming \xc2\xb7 %u fps", stats.fps.load());
    } else {
        ImGui::TextColored(color, "Waiting for the tablet");
    }
}

void DrawTitle(AppState* state) {
    ImGui::AlignTextToFramePadding();
    ImGui::PushFont(state->sansFont, kTitleFontSize);  // Manrope, not mono - this is a title, not a value.
    ImGui::TextUnformatted("Display Twin");
    ImGui::PopFont();
}

// Android IP / Ports / Target as flat label-value rows. Still real, editable
// ImGui widgets underneath - FrameBg is pushed transparent so they read as
// plain text until clicked, and each is right-aligned by pre-computing its
// width and moving the cursor. Works inside a card or inside a step group:
// positions are taken relative to where the rows start.
void DrawConnectionRows(AppState* state, bool separators) {
    const Theme& t = state->theme;
    ImGui::BeginDisabled(state->isRunning);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0, 0, 0, 0));

    const float rowRight = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    // A plain Text element has no FramePadding around it, but an
    // InputText/InputInt does - so a row ending in plain text (Target's
    // "kbps") needs this much extra reserved width to visually match the
    // trailing inset that rows ending in an input field get for free.
    const float trailingTextInset = ImGui::GetStyle().FramePadding.x;

    // Row: Android IP.
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(t.textMuted, "Tablet IP");
    ImGui::SameLine();
    if (state->autoAndroidIp) {
        const std::string connectedIp = state->controller.GetConnectedIp();
        std::string label;
        if (!connectedIp.empty()) {
            label = "Auto (" + ShownIp(state, connectedIp) + ")";
        } else if (state->androidIp[0] != '\0') {
            label = "Auto (" + ShownIp(state, state->androidIp) + ")";
        } else {
            label = "Auto (Waiting for connect)";
        }
        const float w = DynTextWidth(state, label.c_str()) + ImGui::GetStyle().FramePadding.x * 2.0f + 16.0f;
        ImGui::SetCursorPosX(rowRight - w);
        if (AccentButton(state, label.c_str(), ImVec2(w, 0))) {
            state->autoAndroidIp = false;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Auto mode: automatically sets destination IP when tablet connects.\nClick to switch to manual IP entry.");
        }
    } else {
        const float autoBtnW = DynTextWidth(state, "Auto") + ImGui::GetStyle().FramePadding.x * 2.0f + 12.0f;
        const float w = DynFieldWidth(state, state->androidIp, 90.0f);
        ImGui::SetCursorPosX(rowRight - (w + 4.0f + autoBtnW));
        ImGui::PushFont(state->monoFont, kValueFontSize);
        ImGui::SetNextItemWidth(w);
        ImGui::InputText("##ip", state->androidIp, sizeof(state->androidIp),
                         state->showIps ? 0 : ImGuiInputTextFlags_Password);
        ImGui::PopFont();
        ImGui::SameLine(0, 4.0f);
        if (AccentButton(state, "Auto", ImVec2(autoBtnW, 0))) {
            state->autoAndroidIp = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Switch back to Auto detection");
        }
    }
    if (separators) ImGui::Separator();

    // Row: Ports (video / input).
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(t.textMuted, "Ports");
    ImGui::SameLine();
    {
        char vbuf[16], ibuf[16];
        std::snprintf(vbuf, sizeof(vbuf), "%d", state->videoPort);
        std::snprintf(ibuf, sizeof(ibuf), "%d", state->inputPort);
        const float wv = DynFieldWidth(state, vbuf, 44.0f);
        const float wi = DynFieldWidth(state, ibuf, 44.0f);
        const float sepW = DynTextWidth(state, "/");
        ImGui::SetCursorPosX(rowRight - (wv + 4 + sepW + 4 + wi));
        ImGui::PushFont(state->monoFont, kValueFontSize);
        ImGui::SetNextItemWidth(wv);
        ImGui::InputInt("##videoport", &state->videoPort, 0);
        ImGui::SameLine(0, 4);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("/");
        ImGui::SameLine(0, 4);
        ImGui::SetNextItemWidth(wi);
        ImGui::InputInt("##inputport", &state->inputPort, 0);
        ImGui::PopFont();
    }
    if (separators) ImGui::Separator();

    // Row: Target (fps + bitrate). Ends in plain text, hence the inset.
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(t.textMuted, "Quality");
    ImGui::SameLine();
    {
        char fbuf[16], bbuf[16];
        std::snprintf(fbuf, sizeof(fbuf), "%d", state->fps);
        std::snprintf(bbuf, sizeof(bbuf), "%d", state->bitrateKbps);
        const float wf = DynFieldWidth(state, fbuf, 40.0f);
        const float wb = DynFieldWidth(state, bbuf, 56.0f);
        const float unit1W = DynTextWidth(state, "fps \xc2\xb7");
        const float unit2W = DynTextWidth(state, "kbps");
        ImGui::SetCursorPosX(rowRight - (wf + 4 + unit1W + 4 + wb + 4 + unit2W + trailingTextInset));
        ImGui::PushFont(state->monoFont, kValueFontSize);
        ImGui::SetNextItemWidth(wf);
        ImGui::InputInt("##fps", &state->fps, 0);
        ImGui::SameLine(0, 4);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("fps \xc2\xb7");  // middle dot (U+00B7), raw UTF-8 bytes only - no literal non-ASCII in this file, see the CP949-misparse incident in git history
        ImGui::SameLine(0, 4);
        ImGui::SetNextItemWidth(wb);
        ImGui::InputInt("##bitrate", &state->bitrateKbps, 0);
        ImGui::SameLine(0, 4);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("kbps");
        ImGui::PopFont();
    }

    ClampSettings(state);
    ImGui::PopStyleColor(3);
    ImGui::EndDisabled();
}

// Black-on-white QR (always light, whatever the theme - scanners need the
// contrast) with the 4-module quiet zone the spec asks for. Empty ip draws a
// placeholder instead.
void DrawQr(const std::string& ip, const char* mode, float size) {
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + size, p.y + size), IM_COL32(255, 255, 255, 255));
    if (!ip.empty()) {
        static std::string cachedUri;
        static std::unique_ptr<qrcodegen::QrCode> cachedQr;
        const std::string uri = "dtwin://" + ip + "?mode=" + mode;
        if (!cachedQr || uri != cachedUri) {
            cachedUri = uri;
            cachedQr.reset(new qrcodegen::QrCode(
                qrcodegen::QrCode::encodeText(uri.c_str(), qrcodegen::QrCode::Ecc::MEDIUM)));
        }
        const qrcodegen::QrCode& qr = *cachedQr;
        const float cell = size / (qr.getSize() + 8);
        for (int y = 0; y < qr.getSize(); ++y) {
            for (int x = 0; x < qr.getSize(); ++x) {
                if (!qr.getModule(x, y)) continue;
                const ImVec2 a(p.x + (x + 4) * cell, p.y + (y + 4) * cell);
                dl->AddRectFilled(a, ImVec2(a.x + cell, a.y + cell), IM_COL32(0, 0, 0, 255));
            }
        }
    }
    ImGui::Dummy(ImVec2(size, size));
}

// Two codes, one per way the tablet can reach this PC. Scanning one in the
// tablet app sets the PC IP and connects, replacing typing it in.
void DrawQrModal(AppState* state) {
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Connect by QR", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    const float size = 240.0f;

    // Toggle button bar: show only ONE QR code at a time to prevent accidental mis-scans
    const float tabW = (size - ImGui::GetStyle().ItemSpacing.x) / 2.0f;
    const bool usbActive = (state->qrActiveTab == 0);
    const bool wifiActive = (state->qrActiveTab == 1);

    if (usbActive) {
        AccentButton(state, "USB tethering", ImVec2(tabW, 0));
    } else {
        if (ThemedOutlineButton(state, "USB tethering", ImVec2(tabW, 0))) state->qrActiveTab = 0;
    }
    ImGui::SameLine();
    if (wifiActive) {
        AccentButton(state, "Wi-Fi", ImVec2(tabW, 0));
    } else {
        if (ThemedOutlineButton(state, "Wi-Fi", ImVec2(tabW, 0))) state->qrActiveTab = 1;
    }

    const char* activeMode = (state->qrActiveTab == 0) ? "usb" : "wifi";
    const std::string& activeIp = (state->qrActiveTab == 0) ? state->qrUsbIp : state->qrWifiIp;

    ImGui::Spacing();
    DrawQr(activeIp, activeMode, size);
    ImGui::Spacing();

    ImGui::TextColored(state->theme.textMuted, "Address: %s",
        activeIp.empty() ? "not connected" : ShownIp(state, activeIp).c_str());

    ImGui::TextColored(state->theme.textMuted, "Scan from the tablet app: Scan QR");
    if (ThemedOutlineButton(state, "Close", ImVec2(size, 0))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void DrawNetworkButtons(AppState* state, bool stacked) {
    const float avail = ImGui::GetContentRegionAvail().x;
    const float w = stacked ? avail : (avail - ImGui::GetStyle().ItemSpacing.x) / 2.0f;
    if (ThemedOutlineButton(state, "Detect tethering", ImVec2(w, 0))) DetectNetwork(state, true);
    if (!stacked) ImGui::SameLine();
    ImGui::BeginDisabled(!state->tetherHasAdapter);
    if (ThemedOutlineButton(state, state->tetherAutoMetric ? "Fix network priority" : "Restore auto priority", ImVec2(w, 0))) {
        FixNetworkPriority(state);
    }
    ImGui::EndDisabled();
}

// Picks the USB and Wi-Fi addresses for the two QR tabs and opens the modal.
void OpenQrModal(AppState* state) {
    state->qrUsbIp.clear();
    state->qrWifiIp.clear();
    const std::vector<AdapterInfo> adapters = EnumerateIPv4Adapters();
    auto isPrivate = [](const std::string& ip) {
        if (ip.rfind("192.168.", 0) == 0) return true;
        if (ip.rfind("10.", 0) == 0) return true;
        if (ip.rfind("172.", 0) == 0) {
            int octet2 = 0;
            if (std::sscanf(ip.c_str(), "172.%d.", &octet2) == 1 && octet2 >= 16 && octet2 <= 31) return true;
        }
        return false;
    };

    // 1. USB tethering adapter
    for (const AdapterInfo& a : adapters) {
        if (a.likelyTethering && a.ipv4.rfind("169.254.", 0) != 0) {
            state->qrUsbIp = a.ipv4;
            break;
        }
    }

    // 2. Wi-Fi adapter (prefer explicit isWifi with private IP)
    for (const AdapterInfo& a : adapters) {
        if (a.isWifi && isPrivate(a.ipv4)) {
            state->qrWifiIp = a.ipv4;
            break;
        }
    }
    if (state->qrWifiIp.empty()) {
        for (const AdapterInfo& a : adapters) {
            if (a.isWifi && a.ipv4.rfind("169.254.", 0) != 0) {
                state->qrWifiIp = a.ipv4;
                break;
            }
        }
    }
    if (state->qrWifiIp.empty()) {
        for (const AdapterInfo& a : adapters) {
            if (!a.likelyTethering && isPrivate(a.ipv4)) {
                state->qrWifiIp = a.ipv4;
                break;
            }
        }
    }
    if (state->qrWifiIp.empty()) {
        for (const AdapterInfo& a : adapters) {
            if (!a.likelyTethering && a.ipv4.rfind("169.254.", 0) != 0) {
                state->qrWifiIp = a.ipv4;
                break;
            }
        }
    }

    // Default tab: choose Wi-Fi if Wi-Fi has IP and USB does not
    if (state->qrUsbIp.empty() && !state->qrWifiIp.empty()) {
        state->qrActiveTab = 1;
    } else if (!state->qrUsbIp.empty()) {
        state->qrActiveTab = 0;
    }

    ImGui::OpenPopup("Connect by QR");
}

// The address plate: the one value the user has to type on the tablet,
// big, on the one solid #0D47A1 block in the window. Without an address it
// still shows - with the detection sentence instead - because Show QR is
// also how Wi-Fi users connect. Masked like every other IP unless Show IP.
void DrawBanner(AppState* state) {
    const Theme& t = state->theme;
    const bool hasIp = !state->bannerLabel.empty();
    const ImVec4 chipBorder = Rgb(61, 121, 208);
    const ImVec4 chipHover = Rgb(26, 86, 176);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, t.bannerBg);
    ImGui::PushStyleColor(ImGuiCol_Border, t.bannerBorder);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18, 12));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10.0f);
    ImGui::BeginChild("##banner", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const float avail = ImGui::GetContentRegionAvail().x;

    ImGui::PushFont(state->sansFont, kCaptionFontSize);
    ImGui::TextColored(t.bannerLabel, "%s", hasIp ? state->bannerLabel.c_str() : "Connect a tablet");
    ImGui::PopFont();

    if (hasIp) {
        // As big as the plate allows, up to kBannerValueFontSize.
        const std::string shown = ShownIp(state, state->bannerValue);
        const float unitW = state->monoBoldFont->CalcTextSizeA(1.0f, FLT_MAX, 0.0f, shown.c_str()).x;
        float size = kBannerValueFontSize;
        if (unitW > 0.0f && unitW * size > avail) size = avail / unitW;
        ImGui::PushFont(state->monoBoldFont, size);
        ImGui::TextColored(t.bannerValue, "%s", shown.c_str());
        ImGui::PopFont();
    } else {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(t.bannerValue, "%s", state->bannerValue.empty()
            ? "Press Detect tethering, or Show QR for Wi-Fi."
            : ShownIp(state, state->bannerValue).c_str());
        ImGui::PopTextWrapPos();
    }

    // Footer: where the address came from, and the two ways to hand it over.
    const ImGuiStyle& style = ImGui::GetStyle();
    const bool copied = ImGui::GetTime() - state->copiedAt < 1.5;
    const char* copyLabel = copied ? "Copied" : "Copy";
    const float qrW = ImGui::CalcTextSize("Show QR").x + style.FramePadding.x * 2.0f;
    const float copyW = ImGui::CalcTextSize("Copied").x + style.FramePadding.x * 2.0f;
    const float buttonsW = qrW + (hasIp ? copyW + style.ItemSpacing.x : 0.0f);
    const float rowX = ImGui::GetCursorPosX();
    ImGui::AlignTextToFramePadding();
    if (hasIp && !state->tetherAdapterName.empty()) {
        ImGui::PushFont(state->sansFont, kCaptionFontSize);
        ImGui::TextColored(t.bannerLabel, "USB tethering on %s", state->tetherAdapterName.c_str());
        ImGui::PopFont();
        ImGui::SameLine();
    }
    ImGui::SetCursorPosX(rowX + avail - buttonsW);
    if (hasIp) {
        if (OutlineButton(copyLabel, ImVec2(copyW, 0), chipBorder, t.bannerValue, chipHover)) {
            ImGui::SetClipboardText(state->bannerValue.c_str());
            state->copiedAt = ImGui::GetTime();
        }
        ImGui::SameLine();
    }
    if (OutlineButton("Show QR", ImVec2(qrW, 0), chipBorder, t.bannerValue, chipHover)) OpenQrModal(state);
    DrawQrModal(state);

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// PC -> network -> tablet as three nodes on a line, in place of numbered
// steps. A node is filled once it is proven; the segment into it turns
// solid at the same time. Evidence: a tethering adapter (or a live session,
// which proves the path whichever way it runs - Wi-Fi users never see an
// adapter) for the network, the tablet's HELLO for the tablet.
void DrawSignalPath(AppState* state) {
    const Theme& t = state->theme;
    const HostStats& stats = state->controller.GetStats();
    const bool session = state->isRunning && stats.sessionActive.load();
    const bool linkFound = state->tetherHasAdapter || session;

    struct Node { const char* name; const char* note; bool done; };
    const Node nodes[3] = {
        {"This PC", state->isRunning ? "Streaming" : "Ready", true},
        {state->tetherHasAdapter ? "USB tethering" : "Network",
         state->tetherHasAdapter ? "Found" : (session ? "Connected" : "Not found"), linkFound},
        {"Tablet", session ? "Connected" : (state->isRunning ? "Waiting for it" : "Not seen yet"), session},
    };

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float r = 7.5f;
    const float cy = p.y + r + 3.0f;
    const ImU32 accent = ImGui::GetColorU32(t.accent);
    const ImU32 wait = ImGui::GetColorU32(t.statusWait);
    const ImU32 rule = ImGui::GetColorU32(t.cardBorder);
    const ImU32 page = ImGui::GetColorU32(t.pageBg);
    float x[3];
    for (int i = 0; i < 3; ++i) x[i] = p.x + w * (i * 2 + 1) / 6.0f;

    for (int i = 0; i < 2; ++i) {
        const float a = x[i] + r + 2.0f, b = x[i + 1] - r - 2.0f;
        if (nodes[i + 1].done) {
            dl->AddLine(ImVec2(a, cy), ImVec2(b, cy), accent, 3.0f);
        } else {
            for (float s = a; s < b; s += 12.0f) {
                dl->AddLine(ImVec2(s, cy), ImVec2(s + 7.0f < b ? s + 7.0f : b, cy), rule, 3.0f);
            }
        }
    }

    const float lineH = ImGui::GetTextLineHeight();
    for (int i = 0; i < 3; ++i) {
        const ImVec2 c(x[i], cy);
        if (nodes[i].done) {
            dl->AddCircleFilled(c, r + 2.0f, accent);
            dl->AddCircle(c, r - 1.0f, page, 0, 2.5f);
        } else {
            dl->AddCircleFilled(c, r + 2.0f, page);
            dl->AddCircle(c, r + 1.0f, wait, 0, 2.0f);
        }
        const float ty = cy + r + 8.0f;
        const ImVec2 nameSize = ImGui::CalcTextSize(nodes[i].name);
        dl->AddText(ImVec2(c.x - nameSize.x * 0.5f, ty), ImGui::GetColorU32(t.text), nodes[i].name);
        ImGui::PushFont(state->sansFont, kCaptionFontSize);
        const ImVec2 noteSize = ImGui::CalcTextSize(nodes[i].note);
        dl->AddText(ImGui::GetFont(), kCaptionFontSize, ImVec2(c.x - noteSize.x * 0.5f, ty + lineH + 2.0f),
                    ImGui::GetColorU32(nodes[i].done ? t.textMuted : t.statusWait), nodes[i].note);
        ImGui::PopFont();
    }
    ImGui::Dummy(ImVec2(w, (cy - p.y) + r + 8.0f + lineH + 2.0f + kCaptionFontSize * 1.3f + 4.0f));
}

// One button that is Start or Stop, rather than a pair where one half is
// always disabled.
void DrawStartStop(AppState* state) {
    if (AccentButton(state, state->isRunning ? "Stop streaming" : "Start streaming",
                     ImVec2(ImGui::GetContentRegionAvail().x, kStartButtonHeight))) {
        if (state->isRunning) StopHost(state); else StartHost(state);
    }
}

struct Metric {
    const char* label;
    char value[32];
};

void FillMetrics(AppState* state, Metric (&m)[16]) {
    const HostStats& stats = state->controller.GetStats();
    auto set = [](Metric& metric, const char* label) -> char* {
        metric.label = label;
        return metric.value;
    };
    std::snprintf(set(m[0], "FPS"), 32, "%u", stats.fps.load());
    std::snprintf(set(m[1], "Capture"), 32, "%.1f ms", stats.captureMs.load());
    std::snprintf(set(m[2], "Encode"), 32, "%.1f ms", stats.encodeMs.load());
    std::snprintf(set(m[3], "Send"), 32, "%.2f ms", stats.sendMs.load());
    std::snprintf(set(m[4], "Frame"), 32, "%u KB", stats.frameKB.load());
    std::snprintf(set(m[5], "Idle"), 32, "%u", stats.idleCount.load());
    std::snprintf(set(m[6], "Capped"), 32, "%u", stats.cappedCount.load());
    if (stats.hasPenData.load()) {
        std::snprintf(set(m[7], "Pen"), 32, "%u..%u", stats.penMin.load(), stats.penMax.load());
    } else {
        std::snprintf(set(m[7], "Pen"), 32, "-");
    }
    // Tablet-reported numbers stay zero until the tablet completes the
    // handshake - "no session" says so directly.
    if (stats.sessionActive.load()) {
        std::snprintf(set(m[8], "Tablet"), 32, "%u fps", stats.clientFps.load());
    } else {
        std::snprintf(set(m[8], "Tablet"), 32, "no session");
    }
    std::snprintf(set(m[9], "Loss"), 32, "%.1f %%", stats.lossPermille.load() / 10.0f);
    std::snprintf(set(m[10], "RTT"), 32, "%u ms", stats.rttMs.load());
    std::snprintf(set(m[11], "Decode"), 32, "%.1f ms", stats.clientDecodeMs.load());
    std::snprintf(set(m[12], "PLI/IDR"), 32, "%u / %u", stats.pliCount.load(), stats.idrCount.load());
    std::snprintf(set(m[13], "QoS fps"), 32, "%u", stats.qosFps.load());
    std::snprintf(set(m[14], "QoS kbps"), 32, "%u", stats.qosBitrateKbps.load());
    std::snprintf(set(m[15], "QoS steps"), 32, "%u", stats.qosDowngrades.load());
}

// Diagnostics: a collapsing header whose label carries the handful of
// numbers that say whether the stream is healthy, over a 4-column table of
// all sixteen. `id` keeps each layout's open/closed state separate, so the
// wide layout can open by default without forcing the narrow one open.
// stackedCells puts each label above its value (the wide layout's narrower
// columns); otherwise label and value share a line.
void DrawDiagnostics(AppState* state, const char* id, bool defaultOpen, bool stackedCells) {
    const Theme& t = state->theme;
    const HostStats& stats = state->controller.GetStats();
    char header[192];
    if (state->isRunning) {
        std::snprintf(header, sizeof(header),
            "Diagnostics   %u fps \xc2\xb7 encode %.1f ms \xc2\xb7 loss %.1f%% \xc2\xb7 PLI %u###%s",
            stats.fps.load(), stats.encodeMs.load(), stats.lossPermille.load() / 10.0f,
            stats.pliCount.load(), id);
    } else {
        std::snprintf(header, sizeof(header), "Diagnostics###%s", id);
    }

    // The theme's Header colour is the accent (used for selectable
    // highlights); a full accent bar here would shout. Card colours.
    ImGui::PushStyleColor(ImGuiCol_Header, t.cardBg);
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, t.frameBgHover);
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, t.frameBgHover);
    const bool open = ImGui::CollapsingHeader(header, defaultOpen ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    ImGui::PopStyleColor(3);
    if (!open) return;

    Metric m[16];
    FillMetrics(state, m);
    char tableId[48];
    std::snprintf(tableId, sizeof(tableId), "##table_%s", id);
    if (ImGui::BeginTable(tableId, 4, ImGuiTableFlags_SizingStretchSame)) {
        for (int i = 0; i < 16; ++i) {
            ImGui::TableNextColumn();
            if (stackedCells) {
                ImGui::PushFont(state->sansFont, kMetricLabelFontSize);
                ImGui::TextColored(t.textMuted, "%s", m[i].label);
                ImGui::PopFont();
            } else {
                ImGui::TextColored(t.textMuted, "%s", m[i].label);
                ImGui::SameLine();
            }
            ImGui::PushFont(state->monoFont, 0.0f);
            ImGui::TextUnformatted(m[i].value);
            ImGui::PopFont();
        }
        ImGui::EndTable();
    }
}

// Log: takes whatever height is left, never less than 5 lines.
// Multi-select storage for interactive log copying
static ImGuiSelectionBasicStorage s_logSelection;

void DrawLog(AppState* state) {
    // Configure stable-ID selection adapter and prune trimmed entries before displaying.
    {
        std::lock_guard<std::mutex> lock(state->logMutex);
        s_logSelection.UserData = &state->logLines;
        s_logSelection.AdapterIndexToStorageId = [](ImGuiSelectionBasicStorage* self, int idx) -> ImGuiID {
            const auto* entries = static_cast<const std::vector<AppState::LogEntry>*>(self->UserData);
            return (*entries)[idx].id;
        };
        if (s_logSelection.Size > 0 && !state->logLines.empty()) {
            const ImGuiID minId = state->logLines.front().id;
            std::vector<ImGuiID> stale;
            void* it = nullptr;
            ImGuiID id = 0;
            while (s_logSelection.GetNextSelectedItem(&it, &id)) {
                if (id < minId) stale.push_back(id);
            }
            for (ImGuiID sid : stale) s_logSelection.SetItemSelected(sid, false);
        }
    }

    // Header row above log: clear label and quick Copy button
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(state->theme.textMuted, "Log");
    ImGui::SameLine();
    const int selCount = s_logSelection.Size;
    char copyLabel[48];
    if (selCount > 0) {
        std::snprintf(copyLabel, sizeof(copyLabel), "Copy selected (%d)", selCount);
    } else {
        std::snprintf(copyLabel, sizeof(copyLabel), "Copy all");
    }
    const float copyW = ImGui::CalcTextSize(copyLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - copyW);
    if (AccentButton(state, copyLabel)) {
        std::string clipboardText;
        std::lock_guard<std::mutex> lock(state->logMutex);
        if (selCount > 0) {
            for (const auto& entry : state->logLines) {
                if (s_logSelection.Contains(entry.id)) {
                    if (!clipboardText.empty()) clipboardText += "\r\n";
                    clipboardText += ShownIp(state, entry.text);
                }
            }
        } else {
            for (const auto& entry : state->logLines) {
                if (!clipboardText.empty()) clipboardText += "\r\n";
                clipboardText += ShownIp(state, entry.text);
            }
        }
        if (!clipboardText.empty()) {
            ImGui::SetClipboardText(clipboardText.c_str());
        }
    }

    ImGui::PushFont(state->monoFont, kLogFontSize);
    const float lineH = ImGui::GetTextLineHeightWithSpacing();
    ImGui::PopFont();
    const float minH = lineH * 5.0f + ImGui::GetStyle().WindowPadding.y * 2.0f;
    const float logH = ImGui::GetContentRegionAvail().y > minH ? ImGui::GetContentRegionAvail().y : minH;
    ImGui::BeginChild("##log", ImVec2(0, logH), ImGuiChildFlags_Borders, ImGuiWindowFlags_AlwaysVerticalScrollbar);

    bool copyRequested = false;
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows) &&
        ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_C)) {
        copyRequested = true;
    }

    {
        std::lock_guard<std::mutex> lock(state->logMutex);
        const int totalItems = static_cast<int>(state->logLines.size());

        ImGuiMultiSelectIO* ms_io = ImGui::BeginMultiSelect(ImGuiMultiSelectFlags_None, s_logSelection.Size, totalItems);
        s_logSelection.ApplyRequests(ms_io);

        // Long lines (Stats) wrap instead of running off the right edge.
        // Heights differ per entry, so no ListClipper: every entry is
        // submitted (1000 at most) and only visible ones draw their text.
        const Theme& t = state->theme;
        ImGui::PushFont(state->monoFont, kLogFontSize);
        ImFont* font = ImGui::GetFont();
        const float fontSize = ImGui::GetFontSize();
        const float padX = ImGui::GetStyle().FramePadding.x;
        const float wrapW = ImGui::GetContentRegionAvail().x - padX * 2.0f;
        const bool masked = !state->showIps;
        for (int i = 0; i < totalItems; ++i) {
            AppState::LogEntry& entry = state->logLines[i];
            const std::string shown = ShownIp(state, entry.text);
            if (entry.wrapW != wrapW || entry.wrapMasked != masked) {
                entry.wrapH = font->CalcTextSizeA(fontSize, FLT_MAX, wrapW, shown.c_str()).y;
                entry.wrapW = wrapW;
                entry.wrapMasked = masked;
            }
            ImGui::SetNextItemSelectionUserData(static_cast<ImGuiSelectionUserData>(i));
            const bool itemSelected = s_logSelection.Contains(entry.id);

            // Selected lines look like the Start/Stop button: accent fill,
            // on-accent text. The line's own colour on that fill was unreadable.
            ImGui::PushID(static_cast<int>(entry.id));
            ImGui::PushStyleColor(ImGuiCol_Header, t.accent);
            // Unselected hover uses frameBg: on frameBgHover the light theme's
            // amber log line fell to 4.3:1.
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, itemSelected ? Scale(t.accent, 1.08f) : t.frameBg);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, itemSelected ? t.accent : t.frameBg);
            ImGui::Selectable("##line", itemSelected, ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, entry.wrapH));
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemVisible()) {
                const ImVec2 pos = ImGui::GetItemRectMin();
                const ImVec4 col = itemSelected ? t.accentText : LogLineColor(state, entry.text);
                ImGui::GetWindowDrawList()->AddText(font, fontSize, ImVec2(pos.x + padX, pos.y),
                                                    ImGui::GetColorU32(col), shown.c_str(), nullptr, wrapW);
            }
            ImGui::PopID();
        }
        ImGui::PopFont();

        ms_io = ImGui::EndMultiSelect();
        s_logSelection.ApplyRequests(ms_io);

        if (copyRequested) {
            std::string clipboardText;
            if (s_logSelection.Size > 0) {
                for (const auto& entry : state->logLines) {
                    if (s_logSelection.Contains(entry.id)) {
                        if (!clipboardText.empty()) clipboardText += "\r\n";
                        clipboardText += ShownIp(state, entry.text);
                    }
                }
            } else {
                for (const auto& entry : state->logLines) {
                    if (!clipboardText.empty()) clipboardText += "\r\n";
                    clipboardText += ShownIp(state, entry.text);
                }
            }
            if (!clipboardText.empty()) {
                ImGui::SetClipboardText(clipboardText.c_str());
            }
        }
    }

    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f) {
        ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
}

// ---- Narrow layout: one column, address first ----

void RenderNarrow(AppState* state, HWND hwnd) {
    const float rowStartX = ImGui::GetCursorPosX();
    const float rowWidth = ImGui::GetContentRegionAvail().x;
    DrawTitle(state);
    ImGui::SameLine();
    DrawStatus(state);
    ThemeToggleAtRight(state, hwnd, rowStartX, rowWidth);

    DrawBanner(state);
    ImGui::Dummy(ImVec2(0, 4));
    DrawSignalPath(state);
    DrawNetworkButtons(state, false);
    ImGui::Dummy(ImVec2(0, 2));
    ImGui::Separator();
    DrawConnectionRows(state, true);
    ImGui::Dummy(ImVec2(0, 2));
    DrawStartStop(state);

    DrawDiagnostics(state, "diag_narrow", false, true);
    DrawLog(state);
}

// ---- Wide layout: settings left, diagnostics and log right ----

void RenderWide(AppState* state, HWND hwnd) {
    const float leftW = 330.0f;
    const float gap = 12.0f;
    const float h = ImGui::GetContentRegionAvail().y;
    const ImGuiWindowFlags columnFlags = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    // Layout-only containers: no border, no fill (and therefore no padding),
    // so the cards inside them sit exactly where they would in one column.
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##left", ImVec2(leftW, h), ImGuiChildFlags_None, columnFlags);
    ImGui::PopStyleColor();
    {
        const float rowStartX = ImGui::GetCursorPosX();
        const float rowWidth = ImGui::GetContentRegionAvail().x;
        DrawTitle(state);
        // The title stands alone; the toggles share the status line, where
        // there is room for both in a 330px column.
        DrawStatus(state);
        ThemeToggleAtRight(state, hwnd, rowStartX, rowWidth);

        DrawBanner(state);
        ImGui::Dummy(ImVec2(0, 4));
        DrawSignalPath(state);

        // Stacked: side by side, "Fix network priority" doesn't fit a half
        // of this column.
        DrawNetworkButtons(state, true);
        ImGui::Separator();
        DrawConnectionRows(state, true);

        // Start/Stop pinned to the bottom of the column.
        const float spare = ImGui::GetContentRegionAvail().y - kStartButtonHeight - ImGui::GetStyle().ItemSpacing.y;
        if (spare > 0.0f) ImGui::Dummy(ImVec2(0, spare));
        DrawStartStop(state);
    }
    ImGui::EndChild();

    ImGui::SameLine(0, gap);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##right", ImVec2(0, h), ImGuiChildFlags_None, columnFlags);
    ImGui::PopStyleColor();
    {
        // There is room for the full table here, so it starts open.
        DrawDiagnostics(state, "diag_wide", true, true);
        DrawLog(state);
    }
    ImGui::EndChild();
}

void RenderUI(AppState* state, HWND hwnd) {
    // The worker stops itself when setup fails (no capture, no encoder);
    // join it and show "Waiting" instead of a stream that isn't running.
    if (state->isRunning && !state->controller.IsRunning()) StopHost(state);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    // Only the log should ever scroll - everything else is sized to fit
    // outright, so the outer window never needs to (accidental mouse-wheel
    // scroll over it is also disabled).
    ImGui::Begin("##main", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    const float width = viewport->WorkSize.x;
    if (!state->wideLayout && width >= kWideEnter) {
        state->wideLayout = true;
    } else if (state->wideLayout && width < kWideExit) {
        state->wideLayout = false;
    }

    if (state->wideLayout) {
        RenderWide(state, hwnd);
    } else {
        RenderNarrow(state, hwnd);
    }

    ImGui::End();
}

}  // namespace

DWORD RunHiddenNetsh(const std::wstring& args) {
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring cmdLine = std::wstring(sysDir) + L"\\netsh.exe " + args;
    std::vector<wchar_t> buf(cmdLine.begin(), cmdLine.end());
    buf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return 1;
    }
    WaitForSingleObject(pi.hProcess, 5000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exitCode;
}

void EnsureFirewallRules() {
    wchar_t exePath[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
        if (RunHiddenNetsh(L"advfirewall firewall show rule name=\"DisplayTwin Host\"") != 0) {
            RunHiddenNetsh(L"advfirewall firewall add rule name=\"DisplayTwin Host\" dir=in action=allow program=\"" +
                           std::wstring(exePath) + L"\" enable=yes profile=any");
        }
        if (RunHiddenNetsh(L"advfirewall firewall show rule name=\"DisplayTwin Ports UDP\"") != 0) {
            RunHiddenNetsh(L"advfirewall firewall add rule name=\"DisplayTwin Ports UDP\" dir=in action=allow protocol=UDP localport=5000,5001,5002,9999 enable=yes profile=any");
        }
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    EnsureFirewallRules();

    // Must run before any GetSystemMetrics()/window call. Without this, an
    // unaware process gets a DPI-virtualized (scaled-down) screen size from
    // GetSystemMetrics(SM_CXSCREEN/SM_CYSCREEN), while DXGI Desktop
    // Duplication still captures at full physical resolution. VirtualPen
    // uses GetSystemMetrics to scale normalized pen coordinates to screen
    // pixels, so that mismatch compresses every injected point into the
    // top-left fraction of the real screen (e.g. only the top ~65% of the
    // screen is reachable at 150% scaling). Dear ImGui's own DPI helper is
    // NOT used - it would fight this.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    const wchar_t* className = L"DisplayTwinHostWindow";
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = className;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // Large icon for Alt-Tab/the taskbar, small one for the title bar. Asking
    // for each at its own metric keeps Windows from stretching one to both.
    wc.hIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0));
    wc.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, className, L"Display Twin PC Host",
        WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 580, 760,
        nullptr, nullptr, instance, nullptr);
    if (!hwnd) {
        MessageBoxW(nullptr, L"Failed to create window", L"Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    if (!CreateDeviceD3D(hwnd)) {
        MessageBoxW(nullptr, L"Failed to initialize Direct3D for the UI", L"Error", MB_OK | MB_ICONERROR);
        DestroyWindow(hwnd);
        UnregisterClassW(className, instance);
        return 1;
    }

    ShowWindow(hwnd, showCommand);
    UpdateWindow(hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;  // No layout to persist - this is a single fixed panel.

    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    AppState state;

    // The default ImGui bitmap font (~13px) reads as a debug overlay, not an
    // app. Load the same fonts as the host-UI mockup - Manrope for general
    // text, JetBrains Mono for anything that's actually a value - at a
    // moderate base size; call sites PushFont(font, size) to size them per
    // use (this ImGui version rasterizes on demand, so that's cheap).
    // Whichever font is added FIRST becomes the atlas default used
    // everywhere with no PushFont needed, so add the sans body font first.
    // These come out of the exe's own resources, so the host stays a single
    // portable file; the system-font paths below are only a safety net.
    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig mergeCfg;
    mergeCfg.MergeMode = true;
    mergeCfg.PixelSnapH = true;
    const bool hasMalgun = GetFileAttributesW(L"C:\\Windows\\Fonts\\malgun.ttf") != INVALID_FILE_ATTRIBUTES;

    state.sansFont = AddEmbeddedFont(io, IDR_FONT_SANS, kBodyFontSize);
    if (!state.sansFont) {
        if (hasMalgun) {
            state.sansFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\malgun.ttf", kBodyFontSize, nullptr, io.Fonts->GetGlyphRangesKorean());
        }
        if (!state.sansFont) {
            state.sansFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", kBodyFontSize);
        }
        if (!state.sansFont) {
            state.sansFont = io.Fonts->AddFontDefault();  // Guaranteed fallback if nothing above is found.
        }
    } else if (hasMalgun) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\malgun.ttf", kBodyFontSize, &mergeCfg, io.Fonts->GetGlyphRangesKorean());
    }

    state.monoFont = AddEmbeddedFont(io, IDR_FONT_MONO, kBodyFontSize);
    if (!state.monoFont) {
        state.monoFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consola.ttf", kBodyFontSize);
    }
    if (state.monoFont && hasMalgun) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\malgun.ttf", kBodyFontSize, &mergeCfg, io.Fonts->GetGlyphRangesKorean());
    }
    if (!state.monoFont) {
        state.monoFont = state.sansFont;
    }

    state.monoBoldFont = AddEmbeddedFont(io, IDR_FONT_MONO_BOLD, kBodyFontSize);
    if (!state.monoBoldFont) {
        state.monoBoldFont = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consolab.ttf", kBodyFontSize);
    }
    if (state.monoBoldFont && hasMalgun) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\malgun.ttf", kBodyFontSize, &mergeCfg, io.Fonts->GetGlyphRangesKorean());
    }
    if (!state.monoBoldFont) {
        state.monoBoldFont = state.monoFont;
    }

    ApplyTheme(state.theme, hwnd, state.darkMode);

    // Show the adapter list right away, and pre-fill the tablet address if a
    // USB tethering link is already up. Does nothing to the IP box otherwise.
    DetectNetwork(&state, true);

    bool running = true;
    while (running) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) running = false;
        }
        if (!running) break;

        if (IsIconic(hwnd)) {
            Sleep(16);
            continue;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        RenderUI(&state, hwnd);

        ImGui::Render();
        const float* clear = &state.theme.pageBg.x;
        g_context->OMSetRenderTargets(1, &g_renderTargetView, nullptr);
        g_context->ClearRenderTargetView(g_renderTargetView, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        g_swapChain->Present(1, 0);  // vsync on - paces the loop, keeps CPU idle between frames.
    }

    if (state.isRunning) {
        state.controller.Stop();
    }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();

    CleanupDeviceD3D();
    DestroyWindow(hwnd);
    UnregisterClassW(className, instance);
    return 0;
}
