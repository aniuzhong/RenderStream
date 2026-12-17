#include <cstdio>

#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <winsock2.h>
#include <Windows.h>
#include <shellapi.h>
#include <wrl/wrappers/corewrappers.h>

#include <asio.hpp>
#include <spdlog/spdlog.h>

#include "resource.h"
#include "http_server.h"
#include "lan_announcer.h"
#include "logger.h"
#include "pipe_server.h"
#include "process_manager.h"
#include "renderstream.hpp"
#include "utils/system.h"

#define WM_TRAYICON (WM_APP + 1)

namespace {
constexpr wchar_t kMutexName[] = L"rs-agent";
constexpr wchar_t kWindowClass[] = L"rs-agent-window";
constexpr int kPort = rs::kDefaultNodePort;

HMENU g_tray_menu = nullptr;
NOTIFYICONDATAW g_nid = {};

// Shared between tray thread and worker thread
std::atomic<bool> g_quit_requested{false};

std::optional<Microsoft::WRL::Wrappers::Mutex> g_instance_mutex;

bool IsAlreadyRunning() {
    HANDLE handle = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!handle) return false;

    const bool exists = (GetLastError() == ERROR_ALREADY_EXISTS);
    Microsoft::WRL::Wrappers::Mutex mutex(handle);
    if (exists) return true;  // Local wrapper closes the duplicate handle.

    // We own the mutex - keep it alive for our lifetime.
    g_instance_mutex.emplace(std::move(mutex));
    return false;
}

std::wstring ExePath() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return buf;
}

void InitTrayMenu(HWND hwnd) {
    g_tray_menu = CreatePopupMenu();
    AppendMenuW(g_tray_menu, MF_STRING | MF_GRAYED, 1, L"idle");
    AppendMenuW(g_tray_menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(g_tray_menu, MF_STRING, 2, L"Exit");

    g_nid.cbSize = sizeof(NOTIFYICONDATAW);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP_ICON));
    wcscpy_s(g_nid.szTip, L"rs-agent: idle");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void UpdateTrayStatus(const wchar_t* status) {
    ModifyMenuW(g_tray_menu, 1, MF_BYCOMMAND | MF_STRING | MF_GRAYED, 1, status);
    const std::wstring tip = std::format(L"rs-agent: {}", std::wstring_view{status});
    wcscpy_s(g_nid.szTip, tip.c_str());
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_TRAYICON:
        if (lParam == WM_RBUTTONUP) {
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            TrackPopupMenu(g_tray_menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wParam) == 2) { // Exit
            g_quit_requested = true;
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            DestroyMenu(g_tray_menu);
            PostQuitMessage(0);
        }
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        DestroyMenu(g_tray_menu);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunMessageLoop() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.lpszClassName = kWindowClass;
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowW(kWindowClass, L"", 0,
                               0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
    InitTrayMenu(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_quit_requested = true;
        return TRUE;
    }
    return FALSE;
}

void RunServer() {
    spdlog::info("RenderStream Agent starting");

    asio::io_context io;

    ProcessManager pm(io);
    PipeServer ps(io);
    rs::LanAnnouncer announcer(io);
    HttpServer http(io, pm, ps, kPort);

    ps.Start();
    pm.StartPolling(std::chrono::seconds(2));

    announcer.Start(kPort, rs::utils::HostnameUtf8(), R"(["unreal"])");

    asio::post(io, [&] { http.Open(); });

    spdlog::info("agent ready on port {}", kPort);

    // Poll for quit request
    asio::steady_timer quit_timer(io);
    std::function<void(const std::error_code&)> poll_quit;
    poll_quit = [&](const std::error_code& ec) {
        if (ec) return;
        if (g_quit_requested) {
            spdlog::info("shutting down...");
            http.Close();
            announcer.Stop();
            pm.StopPolling();
            ps.Stop();
            io.stop();
            return;
        }

        // Update tray icon to reflect current session state
        auto pids = pm.List();
        if (pids.empty()) {
            UpdateTrayStatus(L"idle");
        } else if (ps.LastConnectTime() > 0) {
            UpdateTrayStatus(L"running");
        } else {
            UpdateTrayStatus(L"launching");
        }

        quit_timer.expires_after(std::chrono::milliseconds(500));
        quit_timer.async_wait(poll_quit);
    };
    quit_timer.expires_after(std::chrono::milliseconds(100));
    quit_timer.async_wait(poll_quit);

    io.run();
    spdlog::info("agent stopped");
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc > 1) {
        wprintf(L"usage: rs-agent.exe\n");
        return 1;
    }

    if (IsAlreadyRunning()) {
        MessageBoxW(nullptr, L"rs-agent is already running.", L"rs-agent", MB_OK);
        return 1;
    }

    // Init logger (rotating file sink in %LOCALAPPDATA%/rs-agent/logs)
    rs::server::InitLogger();

    // Register console control handler for graceful shutdown
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    std::thread server_thread(RunServer);
    RunMessageLoop();

    // Tray message loop exited - request server stop
    g_quit_requested = true;
    server_thread.join();

    return 0;
}
