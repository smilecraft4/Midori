#include "midori/app.hpp"
#include "midori/base.hpp"
#include "midori/log.hpp"
#include "win32_graphics.hpp"
#include "win32_platform.hpp"

#include <shellapi.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <vector>

#include <tracy/Tracy.hpp>

using namespace Midori;

namespace {

// Every argument after the executable is a file to open, such as the one double-clicked in Explorer.
// Relative paths are made absolute against the working directory.
[[nodiscard]] std::vector<std::filesystem::path> CommandLineFiles() noexcept {
    ZoneScopedN("CommandLineFiles");
    std::vector<std::filesystem::path> files;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        MIDORI_LOG_ERROR("CommandLineToArgvW failed: {}", GetLastError());
        return files;
    }
    for (int i = 1; i < argc; ++i) {
        std::error_code ec;
        std::filesystem::path file = std::filesystem::absolute(argv[i], ec);
        files.push_back(ec ? std::filesystem::path(argv[i]) : std::move(file));
    }
    LocalFree(static_cast<void*>(argv));
    return files;
}

#if defined(MIDORI_DEBUG)
constexpr bool kGraphicsDebugLayer = true;
#else
constexpr bool kGraphicsDebugLayer = false;
#endif

} // namespace

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE /*hPrevInstance*/, _In_ LPWSTR /*lpCmdLine*/,
                    _In_ int nShowCmd) {
    // A plain function, only defined when the Tracy client is compiled in.
#if defined(TRACY_ENABLE)
    tracy::SetThreadName("Main");
#endif

    if (!LogInit()) {
        return 1;
    }
    if (!PlatformInit(PlatformInitInfo{.hInstance = hInstance, .nShowCmd = nShowCmd})) {
        LogTerminate();
        return 1;
    }
    if (!GraphicsInit(GraphicsInitInfo{.debugLayer = kGraphicsDebugLayer})) {
        PlatformTerminate();
        LogTerminate();
        return 1;
    }
    const std::vector<std::filesystem::path> files = CommandLineFiles();
    if (!AppInit(AppInitInfo{.files = files})) {
        PlatformTerminate();
        GraphicsTerminate();
        LogTerminate();
        return 1;
    }

    int exitCode = 0;
    for (;;) {
        std::array<HANDLE, kWindowMax> handles{};
        std::array<Window, kWindowMax> windows{};
        const DWORD count = GraphicsFrameWaitables(handles, windows);
        const DWORD timeout = AppWaitTimeoutMs().value_or(INFINITE);
        DWORD wait = WAIT_FAILED;
        wait = MsgWaitForMultipleObjectsEx(count, handles.data(), timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_FAILED) {
            MIDORI_LOG_ERROR("MsgWaitForMultipleObjectsEx failed: {}", GetLastError());
            exitCode = 1;
            break;
        }
        if (wait < WAIT_OBJECT_0 + count) {
            GraphicsWindowFrameAcquired(windows[wait - WAIT_OBJECT_0]);
        }

        // Tracy matches FrameMarkStart/End by string pointer identity, so each pair shares one static literal.
        [[maybe_unused]] static constexpr const char* kUpdateFrame = "Update";
        [[maybe_unused]] static constexpr const char* kRenderFrame = "Render";
        const bool renderStarted = GraphicsAnyWindowReady();
        if (renderStarted) {
            FrameMarkStart(kRenderFrame);
        } else {
            FrameMarkStart(kUpdateFrame);
        }
        MSG msg{};
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE)) {
            FrameMark;
        }
        bool quit = false;
        {
            ZoneScopedN("MainMessages");
            [[maybe_unused]] std::uint32_t handled = 0; // only read by ZoneValue
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    exitCode = static_cast<int>(msg.wParam);
                    quit = true;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                ++handled;
            }
            ZoneValue(handled);
        }
        if (quit) {
            FrameMarkEnd(renderStarted ? kRenderFrame : kUpdateFrame);
            break;
        }

        const bool renderReady = GraphicsAnyWindowReady();
        const bool shouldUpdate = renderReady || wait == WAIT_TIMEOUT || !GraphicsAnyWindowPending();
        if (shouldUpdate) {
            if (const auto res = AppUpdate(); !res) {
                MIDORI_LOG_ERROR("AppUpdate failed: {}", ErrorMessage(res.error()));
            }
        }
        if (!renderStarted) {
            FrameMarkEnd(kUpdateFrame);
        }

        if (renderStarted || renderReady || GraphicsAnyWindowReady()) {
            if (!renderStarted) {
                FrameMarkStart(kRenderFrame);
            }
            AppRender();

            const auto res = GraphicsUpdate();
            FrameMarkEnd(kRenderFrame);
            if (!res) {
                MIDORI_LOG_ERROR("GraphicsUpdate failed: {}", ErrorMessage(res.error()));
                exitCode = 1;
                break;
            }
        }
    }

    AppTerminate();
    PlatformTerminate();
    GraphicsTerminate();
    LogTerminate();

    return exitCode;
}
