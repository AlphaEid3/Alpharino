// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "debug/GuiStallMonitor.hpp"

#include <QCoreApplication>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    include <windows.h>
#    include <dbghelp.h>
#    include <psapi.h>
#    include <share.h>
#endif

namespace chatterino {
namespace {

constexpr int kHeartbeatMs = 5;
constexpr int kStallMs = 16;
constexpr int kMaxScopes = 8;
constexpr int kMaxFrames = 48;
constexpr int kMaxLoggedStalls = 400;

using Clock = std::chrono::steady_clock;

std::atomic<bool> gArmed{false};
std::atomic<bool> gStop{false};
std::atomic<int64_t> gLastBeatMs{0};
// Learned spacing of the GUI heartbeat. A 16ms stall is time beyond this.
std::atomic<int64_t> gTimerPeriodMs{15};
std::atomic<int> gScopeDepth{0};
std::atomic<const char *> gScopes[kMaxScopes]{};

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               Clock::now().time_since_epoch())
        .count();
}

void pushScope(const char *name)
{
    if (!gArmed.load(std::memory_order_relaxed))
    {
        return;
    }

    const int depth = gScopeDepth.load(std::memory_order_relaxed);
    if (depth < kMaxScopes)
    {
        gScopes[depth].store(name, std::memory_order_relaxed);
    }
    gScopeDepth.store(depth + 1, std::memory_order_release);
}

void popScope()
{
    if (!gArmed.load(std::memory_order_relaxed))
    {
        return;
    }

    const int depth = gScopeDepth.load(std::memory_order_relaxed);
    if (depth <= 0)
    {
        return;
    }
    gScopeDepth.store(depth - 1, std::memory_order_release);
}

#ifdef Q_OS_WIN
std::wstring gLogPath;
HANDLE gProcess = nullptr;
DWORD gGuiThreadId = 0;

void writeLine(FILE *file, const char *text)
{
    if (file == nullptr)
    {
        return;
    }
    std::fputs(text, file);
    std::fputc('\n', file);
    std::fflush(file);
}

bool captureStack(void **frames, int &count)
{
    count = 0;
    HANDLE thread = OpenThread(
        THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
        FALSE, gGuiThreadId);
    if (thread == nullptr)
    {
        return false;
    }

    if (SuspendThread(thread) == static_cast<DWORD>(-1))
    {
        CloseHandle(thread);
        return false;
    }

    struct Resume
    {
        HANDLE thread;
        ~Resume()
        {
            ResumeThread(this->thread);
            CloseHandle(this->thread);
        }
    } resume{thread};

    CONTEXT context{};
    context.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(thread, &context))
    {
        return false;
    }

    STACKFRAME64 frame{};
    frame.AddrPC.Offset = context.Rip;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Offset = context.Rbp;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Offset = context.Rsp;
    frame.AddrStack.Mode = AddrModeFlat;

    for (int i = 0; i < kMaxFrames; ++i)
    {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, gProcess, thread, &frame,
                         &context, nullptr, SymFunctionTableAccess64,
                         SymGetModuleBase64, nullptr))
        {
            break;
        }
        if (frame.AddrPC.Offset == 0)
        {
            break;
        }
        frames[count++] = reinterpret_cast<void *>(frame.AddrPC.Offset);
    }
    return count > 0;
}

std::string narrow(const wchar_t *text)
{
    if (text == nullptr || text[0] == L'\0')
    {
        return "?";
    }
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1)
    {
        return "?";
    }
    std::string out(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr,
                        nullptr);
    return out;
}

void logFrames(FILE *file, void **frames, int count)
{
    const int depth = gScopeDepth.load(std::memory_order_acquire);
    std::string scopes = "scope:";
    const int shown = depth < kMaxScopes ? depth : kMaxScopes;
    for (int i = 0; i < shown; ++i)
    {
        const char *name = gScopes[i].load(std::memory_order_relaxed);
        scopes.push_back(' ');
        scopes += name != nullptr ? name : "?";
    }
    writeLine(file, scopes.c_str());

    char line[1024];
    for (int i = 0; i < count; ++i)
    {
        const auto address = reinterpret_cast<DWORD64>(frames[i]);
        alignas(SYMBOL_INFOW) char symbolBuffer[sizeof(SYMBOL_INFOW) + 512]{};
        auto *symbol = reinterpret_cast<SYMBOL_INFOW *>(symbolBuffer);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
        symbol->MaxNameLen = 255;

        DWORD64 displacement = 0;
        const bool haveSymbol =
            SymFromAddrW(gProcess, address, &displacement, symbol) == TRUE;

        IMAGEHLP_LINEW64 lineInfo{};
        lineInfo.SizeOfStruct = sizeof(lineInfo);
        DWORD lineDisplacement = 0;
        const bool haveLine =
            SymGetLineFromAddrW64(gProcess, address, &lineDisplacement,
                                  &lineInfo) == TRUE;

        IMAGEHLP_MODULEW64 module{};
        module.SizeOfStruct = sizeof(module);
        std::string moduleName = "?";
        if (SymGetModuleInfoW64(gProcess, address, &module))
        {
            moduleName = narrow(module.ModuleName);
        }
        const std::string symbolName =
            haveSymbol ? narrow(symbol->Name) : std::string{};
        const std::string fileName =
            haveLine ? narrow(lineInfo.FileName) : std::string{};

        if (haveSymbol && haveLine)
        {
            std::snprintf(line, sizeof(line), "  %s!%s+0x%llx (%s:%lu)",
                          moduleName.c_str(), symbolName.c_str(),
                          static_cast<unsigned long long>(displacement),
                          fileName.c_str(), lineInfo.LineNumber);
        }
        else if (haveSymbol)
        {
            std::snprintf(line, sizeof(line), "  %s!%s+0x%llx",
                          moduleName.c_str(), symbolName.c_str(),
                          static_cast<unsigned long long>(displacement));
        }
        else
        {
            std::snprintf(line, sizeof(line), "  %s+0x%llx", moduleName.c_str(),
                          static_cast<unsigned long long>(address));
        }
        writeLine(file, line);
    }
}

int64_t fileTime100ns(const FILETIME &time)
{
    ULARGE_INTEGER value{};
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    return static_cast<int64_t>(value.QuadPart);
}

void logSample(FILE *file, int64_t &lastCpu, int64_t &lastWall)
{
    PROCESS_MEMORY_COUNTERS memory{};
    memory.cb = sizeof(memory);
    const SIZE_T workingSet =
        GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory))
            ? memory.WorkingSetSize
            : 0;

    FILETIME created{}, exited{}, kernel{}, user{};
    int64_t cpu = lastCpu;
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel,
                        &user))
    {
        cpu = fileTime100ns(kernel) + fileTime100ns(user);
    }

    const int64_t wall = nowMs();
    const int64_t wallDelta = wall - lastWall;
    double cpuPct = 0;
    if (wallDelta > 0 && cpu >= lastCpu)
    {
        // 100ns units -> percent of one core.
        cpuPct = static_cast<double>(cpu - lastCpu) / static_cast<double>(wallDelta) /
                 100.0;
    }
    lastCpu = cpu;
    lastWall = wall;

    char line[160];
    std::snprintf(line, sizeof(line),
                  "sample ws_mb=%.1f private_mb=%.1f cpu_one_core_pct=%.1f period_ms=%lld",
                  static_cast<double>(workingSet) / (1024.0 * 1024.0),
                  static_cast<double>(memory.PagefileUsage) / (1024.0 * 1024.0),
                  cpuPct,
                  static_cast<long long>(gTimerPeriodMs.load(std::memory_order_relaxed)));
    writeLine(file, line);
}

void watchdogMain()
{
    FILE *file = _wfsopen(gLogPath.c_str(), L"a", _SH_DENYNO);
    if (file == nullptr)
    {
        return;
    }

    writeLine(file, "stall-monitor start");

    gProcess = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES |
                  SYMOPT_FAIL_CRITICAL_ERRORS);
    SymInitialize(gProcess, nullptr, TRUE);
    writeLine(file, "stall-monitor symbols-ready");

    bool inStall = false;
    int64_t peak = 0;
    int64_t lastCapture = 0;
    int logged = 0;
    int64_t lastCpu = 0;
    int64_t lastWall = nowMs();
    int64_t lastSample = lastWall;
    void *frames[kMaxFrames]{};

    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel,
                        &user))
    {
        lastCpu = fileTime100ns(kernel) + fileTime100ns(user);
    }
    logSample(file, lastCpu, lastWall);
    lastSample = lastWall;

    while (!gStop.load(std::memory_order_relaxed))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const int64_t now = nowMs();
        const int64_t beat = gLastBeatMs.load(std::memory_order_relaxed);
        const int64_t gap = beat == 0 ? 0 : now - beat;
        const int64_t period = std::max<int64_t>(
            gTimerPeriodMs.load(std::memory_order_relaxed), kHeartbeatMs);
        // Idle timer ticks are not stalls. Count only time past the tick.
        const int64_t stallAt = period + kStallMs;

        if (gap >= stallAt && gap < 30000)
        {
            if (!inStall)
            {
                inStall = true;
                peak = gap;
                lastCapture = 0;
            }
            else if (gap > peak)
            {
                peak = gap;
            }

            if (logged < kMaxLoggedStalls && now - lastCapture >= 200)
            {
                lastCapture = now;
                char line[96];
                std::snprintf(line, sizeof(line),
                              "stall-seen gap_ms=%lld extra_ms=%lld",
                              static_cast<long long>(gap),
                              static_cast<long long>(gap - period));
                writeLine(file, line);
                int count = 0;
                if (captureStack(frames, count))
                {
                    logFrames(file, frames, count);
                }
                ++logged;
            }
        }
        else if (inStall)
        {
            const int64_t duration = peak;
            char line[96];
            const auto endPeriod = std::max<int64_t>(
                gTimerPeriodMs.load(std::memory_order_relaxed), kHeartbeatMs);
            std::snprintf(line, sizeof(line),
                          "stall-end ms=%lld extra_ms=%lld",
                          static_cast<long long>(duration),
                          static_cast<long long>(std::max<int64_t>(
                              duration - endPeriod, 0)));
            writeLine(file, line);
            inStall = false;
            peak = 0;
        }

        if (now - lastSample >= 30000)
        {
            logSample(file, lastCpu, lastWall);
            lastSample = now;
        }
    }

    writeLine(file, "stall-monitor stop");
    std::fclose(file);
    SymCleanup(gProcess);
}
#endif

}  // namespace

void startGuiStallMonitor()
{
#ifdef Q_OS_WIN
    const QByteArray env = qgetenv("ALPHARINO_STALL_LOG");
    if (env.isEmpty() || env == "0")
    {
        return;
    }

    if (env == "1")
    {
        const QString path =
            QCoreApplication::applicationDirPath() + QStringLiteral("/gui-stall.log");
        gLogPath = path.toStdWString();
    }
    else
    {
        gLogPath = QString::fromLocal8Bit(env).toStdWString();
    }

    gGuiThreadId = GetCurrentThreadId();
    if (const HMODULE winmm = LoadLibraryW(L"winmm.dll"))
    {
        using TimeBeginPeriod = UINT(WINAPI *)(UINT);
        if (auto *begin = reinterpret_cast<TimeBeginPeriod>(
                GetProcAddress(winmm, "timeBeginPeriod")))
        {
            begin(1);
        }
    }
    gLastBeatMs.store(nowMs(), std::memory_order_relaxed);
    gArmed.store(true, std::memory_order_release);
    gStop.store(false, std::memory_order_relaxed);

    std::thread(watchdogMain).detach();

    auto *timer = new QTimer(QCoreApplication::instance());
    // Coarse timers stay on the ~15ms Windows quantum, so a 16ms threshold
    // reports idle waits. Precise timers need the 1ms period set above.
    timer->setTimerType(Qt::PreciseTimer);
    timer->setInterval(kHeartbeatMs);
    QObject::connect(timer, &QTimer::timeout, [] {
        static int64_t previous = 0;
        const auto now = nowMs();
        if (previous != 0)
        {
            const auto delta = now - previous;
            const auto period = gTimerPeriodMs.load(std::memory_order_relaxed);
            if (delta > 0 && delta < period + 8)
            {
                const auto updated = (period * 7 + delta) / 8;
                gTimerPeriodMs.store(std::max<int64_t>(updated, 1),
                                     std::memory_order_relaxed);
            }
        }
        previous = now;
        gLastBeatMs.store(now, std::memory_order_relaxed);
    });
    timer->start();

    QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit,
                     [] {
                         gStop.store(true, std::memory_order_relaxed);
                     });
#else
    (void)qgetenv("ALPHARINO_STALL_LOG");
#endif
}

GuiStallScope::GuiStallScope(const char *name)
{
    if (!gArmed.load(std::memory_order_relaxed))
    {
        return;
    }
    pushScope(name);
    this->pushed_ = true;
}

GuiStallScope::~GuiStallScope()
{
    if (this->pushed_)
    {
        popScope();
    }
}

}  // namespace chatterino
