#include "midori/base.hpp"
#include "midori/log.hpp"
#include "midori/platform.hpp"

#include <memory>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/msvc_sink.h>
#include <tracy/Tracy.hpp>

namespace Midori {

Result<void> LogInit() noexcept {
    ZoneScopedN("LogInit");
    std::vector<spdlog::sink_ptr> sinks;
    sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());

    std::filesystem::path logPath = "log.txt";
    if (const auto folder = PlatformExecutableFolder()) {
        logPath = *folder / "log.txt";
    }
    sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true));

    auto logger = std::make_shared<spdlog::logger>("midori", sinks.begin(), sinks.end());
    // Default to info and up; trace/debug remain compiled in (Debug) and can be opted into at runtime.
    logger->set_level(spdlog::level::info);
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(std::move(logger));
    return {};
}

void LogTerminate() noexcept {
    ZoneScopedN("LogTerminate");
    spdlog::shutdown();
}

} // namespace Midori
