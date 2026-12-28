#include "pch.h"
#include "Logger.h"
#include "Config.h"
#include <iostream>

#include "spdlog/async.h"
#include "spdlog/sinks/basic_file_sink.h"
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/sinks/callback_sink.h"
#include <include/spdlog_sink/debug_sink.h>

#include "Util.h"

#include <proxies/Kernel32_Proxy.h>

#include <fstream>

static bool InitializeConsole()
{
    // Allocate a console for this app
    if (!AllocConsole())
        return false;

    FILE* pFile;

    // Redirect STDIN if the console has an input handle
    if (GetStdHandle(STD_INPUT_HANDLE) != INVALID_HANDLE_VALUE)
    {
        if (freopen_s(&pFile, "CONIN$", "r", stdin) != 0)
            return false;
    }

    // Redirect STDOUT if the console has an output handle
    if (GetStdHandle(STD_OUTPUT_HANDLE) != INVALID_HANDLE_VALUE)
    {
        if (freopen_s(&pFile, "CONOUT$", "w", stdout) != 0)
            return false;
    }

    // Redirect STDERR if the console has an error handle
    if (GetStdHandle(STD_ERROR_HANDLE) != INVALID_HANDLE_VALUE)
    {
        if (freopen_s(&pFile, "CONOUT$", "w", stderr) != 0)
            return false;
    }

    // Clear the error state for each of the C++ standard streams
    std::cin.clear();
    std::cout.clear();
    std::cerr.clear();
    std::wcin.clear();
    std::wcout.clear();
    std::wcerr.clear();

    // Make C++ standard streams point to console as well.
    std::ios::sync_with_stdio();

    WaitForEnter();

    return true;
}

void WaitForEnter()
{
    if (Config::Instance()->DebugWait.value_or_default())
    {
        std::cout << "Press ENTER to continue..." << std::endl;
        std::cin.get();
    }
}

static wchar_t logFile[MAX_PATH * 2] {};

void LogCrash(DWORD code, const void* address)
{
    // Not through Opti's hook, it allocates
    auto createFile = Kernel32Proxy::CreateFileW_() != nullptr ? Kernel32Proxy::CreateFileW_() : CreateFileW;
    auto file = createFile(logFile, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);

    if (file == INVALID_HANDLE_VALUE)
        return;

    char line[96];
    DWORD written = 0;
    const auto length = sprintf_s(line, "Crash: exception %08lX at %p\r\n", code, address);
    WriteFile(file, line, length, &written, nullptr);
    CloseHandle(file);
}

// The session that wrote this log lost the GPU or crashed: its last lines say so
static bool EndedInFault(const std::filesystem::path& path, uintmax_t size)
{
    std::string tail(std::min<uintmax_t>(size, 32 * 1024), '\0');
    std::ifstream file(path, std::ios::binary);
    file.seekg(-(std::streamoff) tail.size(), std::ios::end);
    file.read(tail.data(), tail.size());
    return tail.contains("Device removed reason: ") || tail.contains("Crash: exception ");
}

void PrepareLogger()
{
    try
    {
        if (spdlog::default_logger() != nullptr)
            spdlog::default_logger().reset();

        if (Config::Instance()->LogToConsole.value_or_default() || Config::Instance()->LogToFile.value_or_default() ||
            Config::Instance()->LogToNGX.value_or_default() || Config::Instance()->LogToDebug.value_or_default())
        {
            if (Config::Instance()->OpenConsole.value_or_default())
                InitializeConsole();

            std::shared_ptr<spdlog::logger> shared_logger = nullptr;

            if (Config::Instance()->LogAsync.value_or_default())
            {
                // Set the queue size for asynchronous logging
                spdlog::init_thread_pool(8192, Config::Instance()->LogAsyncThreads.value_or_default());
            }

            std::vector<spdlog::sink_ptr> sinks;

            if (Config::Instance()->LogToDebug.value_or_default())
            {
                auto debug_sink = std::make_shared<spdlog::sinks::debug_sink_mt>();
                debug_sink->set_level(spdlog::level::level_enum::trace);

#ifdef LOG_ASYNC
                debug_sink->set_pattern("%H:%M:%S.%f\t%L\t%v");
#else
                debug_sink->set_pattern("[%H:%M:%S.%f] [%L] %v");
                // file_sink->set_pattern("[%H:%M:%S.%f] [thread %t] [%L] %v");
#endif // LOG_ASYNC

                sinks.push_back(debug_sink);
            }

            if (Config::Instance()->LogToConsole.value_or_default())
            {
                auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
                console_sink->set_level(spdlog::level::level_enum::info);
                console_sink->set_pattern("[%H:%M:%S.%f] [%L] %v");

                sinks.push_back(console_sink);
            }

            if (Config::Instance()->LogToFile.value_or_default())
            {
                auto logPath = std::filesystem::path(Config::Instance()->LogFileName.value_or_default());

                // if just a filename is provided, log to the executable directory
                if (!logPath.has_parent_path() && !logPath.is_absolute())
                {
                    // if LogFileName is just a filename, use it with the executable directory
                    if (logPath.has_filename())
                        logPath = Util::ExePath().parent_path() / Config::Instance()->LogFileName.value_or_default();
                    else
                        logPath = Util::ExePath().parent_path() / L"OptiScaler.log";
                }
                else
                {
                    // if LogFileName is just a directory
                    if (std::filesystem::is_directory(logPath))
                        logPath = logPath / L"OptiScaler.log";

                    // if the parent folder doesn't exist, log to the executable directory instead
                    if (!std::filesystem::is_directory(logPath.parent_path()))
                        logPath = Util::ExePath().parent_path() / L"OptiScaler.log";
                }

                // The last session's log stays as OptiScaler.previous.log: after a crash the player starts the game again,
                // and the log that says why is the one this start would empty. A short log (a launcher, a start that went
                // nowhere) does not push a session's out. The last one that ended in a lost device or a crash stays as
                // OptiScaler.crash.log too, however short, until the next one that does.
                std::error_code ec;
                const auto size = std::filesystem::file_size(logPath, ec);
                const bool fault = !ec && EndedInFault(logPath, size);
                if (!ec && (fault || size > 128 * 1024))
                {
                    auto previous = logPath, crash = logPath;
                    previous.replace_extension(L".previous" + logPath.extension().wstring());
                    crash.replace_extension(L".crash" + logPath.extension().wstring());
                    std::filesystem::rename(logPath, previous, ec);
                    if (fault && !ec)
                    {
                        std::filesystem::remove(crash, ec);
                        std::filesystem::create_hard_link(previous, crash, ec);
                    }
                }

                wcsncpy_s(logFile, logPath.c_str(), _TRUNCATE);
                auto file_sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath, true);
                file_sink->set_level(spdlog::level::level_enum::trace);
#ifdef LOG_ASYNC
                file_sink->set_pattern("%H:%M:%S.%f\t%L\t%v");
#else
                file_sink->set_pattern("[%H:%M:%S.%f] [%L] %v");
                // file_sink->set_pattern("[%H:%M:%S.%f] [thread %t] [%L] %v");
#endif // LOG_ASYNC

                sinks.push_back(file_sink);
            }

            auto callback_sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
                [](const spdlog::details::log_msg& msg)
                {
                    if (Config::Instance()->LogToNGX.value_or_default() &&
                        State::Instance().NVNGX_Logger.LoggingCallback != nullptr &&
                        State::Instance().NVNGX_Logger.MinimumLoggingLevel != NVSDK_NGX_LOGGING_LEVEL_OFF &&
                        (State::Instance().NVNGX_Logger.MinimumLoggingLevel == NVSDK_NGX_LOGGING_LEVEL_VERBOSE ||
                         msg.level >= spdlog::level::info))
                    {
                        // payload isn't null terminated
                        std::string message(msg.payload.data(), msg.payload.size());
                        State::Instance().NVNGX_Logger.LoggingCallback(message.c_str(), NVSDK_NGX_LOGGING_LEVEL_ON,
                                                                       NVSDK_NGX_Feature_SuperSampling);
                    }
                });

            callback_sink->set_level(spdlog::level::level_enum::trace);
            callback_sink->set_pattern("[%H:%M:%S.%f] [%L] %v");

            sinks.push_back(callback_sink);

            if (Config::Instance()->LogAsync.value_or_default())
            {
                shared_logger =
                    std::make_shared<spdlog::async_logger>("multi_sink_logger", sinks.begin(), sinks.end(),
                                                           spdlog::thread_pool(), spdlog::async_overflow_policy::block);
            }
            else
            {
                spdlog::logger logger("multi_sink", sinks.begin(), sinks.end());
                shared_logger = std::make_shared<spdlog::logger>(logger);
            }

            shared_logger->set_level((spdlog::level::level_enum) Config::Instance()->LogLevel.value_or_default());
            shared_logger->flush_on(spdlog::level::trace);

            spdlog::set_default_logger(shared_logger);
        }
    }
    catch (const spdlog::spdlog_ex& ex)
    {
        std::cerr << ex.what() << std::endl;

        auto logger = spdlog::stdout_color_mt("xess");
        logger->set_pattern("[%H:%M:%S.%f] [%L] %v");
        logger->set_level((spdlog::level::level_enum) 2);
        spdlog::set_default_logger(logger);
    }
}

void CloseLogger()
{
    spdlog::default_logger()->flush();
    spdlog::shutdown();
}
