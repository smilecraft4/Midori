#include "midori/app.hpp"
#include "midori/base.hpp"
#include "midori/log.hpp"
#include "win32_graphics.hpp"
#include "win32_platform.hpp"

#include <shellapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <tracy/Tracy.hpp>

using namespace Midori;

namespace {

struct CommandLineOptions {
    std::vector<std::filesystem::path> files;
    std::filesystem::path benchmarkOut;
    bool benchmark{};
    bool benchmarkExit{};
    bool waitTracy{};
};

// Parses benchmark flags (--benchmark, --benchmark-exit, --benchmark-out <path>, --benchmark-wait-tracy).
// Every other argument is a file to open, such as one double-clicked in Explorer.
[[nodiscard]] CommandLineOptions ParseCommandLine() noexcept {
    ZoneScopedN("ParseCommandLine");
    CommandLineOptions options;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        MIDORI_LOG_ERROR("CommandLineToArgvW failed: {}", GetLastError());
        return options;
    }
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--benchmark") {
            options.benchmark = true;
        } else if (arg == L"--benchmark-exit") {
            options.benchmarkExit = true;
        } else if (arg == L"--benchmark-wait-tracy") {
            options.waitTracy = true;
        } else if (arg == L"--benchmark-out" && i + 1 < argc) {
            std::error_code ec;
            std::filesystem::path out = std::filesystem::absolute(argv[++i], ec);
            options.benchmarkOut = ec ? std::filesystem::path(argv[i]) : std::move(out);
        } else {
            std::error_code ec;
            std::filesystem::path file = std::filesystem::absolute(argv[i], ec);
            options.files.push_back(ec ? std::filesystem::path(argv[i]) : std::move(file));
        }
    }
    LocalFree(static_cast<void*>(argv));
    return options;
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
    const CommandLineOptions options = ParseCommandLine();
#if defined(TRACY_ENABLE)
    if (options.waitTracy) {
        constexpr auto kTracyWaitLimit = std::chrono::seconds(15);
        const auto start = std::chrono::steady_clock::now();
        while (!TracyIsConnected && std::chrono::steady_clock::now() - start < kTracyWaitLimit) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (TracyIsConnected) {
            MIDORI_LOG_INFO("tracy: profiler connected");
        } else {
            MIDORI_LOG_WARN("tracy: timed out waiting for profiler connection");
        }
    }
#endif
    if (!AppInit(AppInitInfo{
            .files = options.files,
            .benchmarkOut = options.benchmarkOut,
            .benchmark = options.benchmark,
            .benchmarkExit = options.benchmarkExit,
        })) {
        PlatformTerminate();
        GraphicsTerminate();
        LogTerminate();
        return 1;
    }

    int exitCode = 0;
    using Clock = std::chrono::steady_clock;
    Clock::time_point lastRenderTime{};
    for (;;) {
        std::array<HANDLE, kWindowMax> handles{};
        std::array<Window, kWindowMax> windows{};
        const DWORD count = GraphicsFrameWaitables(handles, windows);
        DWORD timeout = AppWaitTimeoutMs().value_or(INFINITE);
        if (gAppState.maxFps > 0 && GraphicsAnyWindowReady() && lastRenderTime != Clock::time_point{}) {
            const double minInterval = 1.0 / static_cast<double>(gAppState.maxFps);
            const double elapsed = std::chrono::duration<double>(Clock::now() - lastRenderTime).count();
            const double remaining = minInterval - elapsed;
            if (remaining > 0.0) {
                const auto waitMs = static_cast<DWORD>(std::max(1.0, std::ceil(remaining * 1000.0)));
                timeout = std::min(timeout, waitMs);
            } else {
                timeout = 0;
            }
        }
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
        MSG msg{};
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
            break;
        }

        const bool renderReady = GraphicsAnyWindowReady();
        const Clock::time_point now = Clock::now();
        const bool fpsAllowed = gAppState.maxFps == 0 || lastRenderTime == Clock::time_point{}
                             || std::chrono::duration<double>(now - lastRenderTime).count()
                                    >= (1.0 / static_cast<double>(gAppState.maxFps));
        const bool shouldUpdate = (renderReady && fpsAllowed) || wait == WAIT_TIMEOUT || !GraphicsAnyWindowPending();
        if (shouldUpdate) {
            FrameMarkStart(kUpdateFrame);
            if (const auto res = AppUpdate(); !res) {
                MIDORI_LOG_ERROR("AppUpdate failed: {}", ErrorMessage(res.error()));
            }
            FrameMarkEnd(kUpdateFrame);
        }

        if (fpsAllowed && (renderReady || GraphicsAnyWindowReady())) {
            lastRenderTime = now;
            FrameMarkStart(kRenderFrame);
            AppRender();

            const auto res = GraphicsUpdate();
            FrameMarkEnd(kRenderFrame);
            FrameMark;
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
