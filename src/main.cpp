#include "DiagLog.hpp"
#include "RendererEngine.hpp"
#include "ShmWriter.hpp"

#include "Fs/CBinaryStream.h"
#include "Utils/Logging.h"

#include <nlohmann/json.hpp>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb/stb_image_write.h>

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <io.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

namespace
{

struct IpcState {
    std::mutex              cmdMutex;
    std::condition_variable cmdCv;
    std::deque<json>        cmdQueue;
    bool                    stdinClosed { false };
    std::atomic<bool>       pipeBroken { false };
    std::atomic<bool>       stopRequested { false };
    HANDLE                  hPipeIn { INVALID_HANDLE_VALUE };
    HANDLE                  hStopEvent { nullptr };
};

std::mutex                g_stdoutMutex;
HANDLE                    g_pipeOut = INVALID_HANDLE_VALUE;
std::weak_ptr<IpcState>   g_activeIpcState;

std::wstring Utf8ToWideLocal(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

HANDLE OpenNamedPipeWithRetry(const std::string& pipePathUtf8, DWORD access, DWORD flags = 0) {
    std::wstring wide = Utf8ToWideLocal(pipePathUtf8);
    for (int attempt = 0; attempt < 40; ++attempt) {
        HANDLE h = CreateFileW(wide.c_str(), access, 0, nullptr, OPEN_EXISTING, flags, nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_BUSY || err == ERROR_FILE_NOT_FOUND) {
            Sleep(25);
            continue;
        }
        return INVALID_HANDLE_VALUE;
    }
    return INVALID_HANDLE_VALUE;
}

void EmitJson(const json& obj) {
    std::string line = obj.dump(-1, ' ', false, json::error_handler_t::replace);
    line.push_back('\n');
    bool brokenPipe = false;
    {
        std::lock_guard<std::mutex> lock(g_stdoutMutex);
        if (g_pipeOut != INVALID_HANDLE_VALUE) {
            const char* ptr = line.data();
            std::size_t rem = line.size();
            while (rem > 0) {
                DWORD written = 0;
                DWORD chunk   = static_cast<DWORD>(std::min<std::size_t>(rem, 65536));
                if (! WriteFile(g_pipeOut, ptr, chunk, &written, nullptr) || written == 0) {
                    DWORD err = GetLastError();
                    if (err == ERROR_BROKEN_PIPE || err == ERROR_NO_DATA) {
                        brokenPipe = true;
                    }
                    break;
                }
                ptr += written;
                rem -= written;
            }
        } else {
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fflush(stdout);
        }
    }
    if (brokenPipe) {
        if (auto st = g_activeIpcState.lock()) {
            st->pipeBroken.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(st->cmdMutex);
                st->stdinClosed = true;
            }
            st->cmdCv.notify_one();
        }
    }
}

void EmitReady(uint32_t width, uint32_t height, const std::string& backend,
               const std::string& gpuName = {}) {
    json obj = {
        { "event", "ready" },
        { "width", width },
        { "height", height },
        { "backend", backend.empty() ? "vulkan-x64" : backend },
    };
    if (! gpuName.empty()) {
        obj["gpu"] = gpuName;
    }
    EmitJson(obj);
}

lcdfusion_wpe::GpuPreference ParseGpuFromJson(const json& msg) {
    lcdfusion_wpe::GpuPreference pref {};
    if (! msg.contains("gpu")) return pref;
    const auto& g = msg["gpu"];
    if (g.is_string()) {
        return lcdfusion_wpe::ParseGpuPreferenceString(g.get<std::string>());
    }
    if (! g.is_object()) return pref;
    if (g.contains("uuid") && g["uuid"].is_string()) {
        pref.uuidHex = g["uuid"].get<std::string>();
    }
    if (g.contains("name") && g["name"].is_string()) {
        pref.name = g["name"].get<std::string>();
    }
    if (g.contains("vendorId") && g["vendorId"].is_number()) {
        pref.vendorId = g["vendorId"].get<uint32_t>();
    }
    if (g.contains("deviceId") && g["deviceId"].is_number()) {
        pref.deviceId = g["deviceId"].get<uint32_t>();
    }
    if (g.contains("ordinal") && g["ordinal"].is_number_integer()) {
        pref.ordinal = g["ordinal"].get<int32_t>();
    }
    bool hasLuidFlag = g.value("hasLuid", false);
    if ((hasLuidFlag || g.contains("luidLow")) && g.contains("luidHigh") && g.contains("luidLow") &&
        g["luidHigh"].is_number_integer() && g["luidLow"].is_number()) {
        pref.hasLuid  = true;
        pref.luidHigh = g["luidHigh"].get<int32_t>();
        pref.luidLow  = g["luidLow"].get<uint32_t>();
    }
    return pref;
}

int RunListGpusMode() {
    auto gpus = lcdfusion_wpe::EnumerateVulkanGpus();
    json arr  = json::array();
    for (const auto& g : gpus) {
        arr.push_back({
            { "name", g.name },
            { "type", g.type },
            { "vendorId", g.vendorId },
            { "deviceId", g.deviceId },
            { "ordinal", g.ordinal },
            { "luidValid", g.luidValid },
            { "luidHigh", g.luidHigh },
            { "luidLow", g.luidLow },
            { "uuid", g.uuidHex },
            { "vramMb", g.vramBytes / (1024ULL * 1024ULL) },
            { "compatible", g.vulkanCompatible },
        });
    }
    std::string out = arr.dump(2) + "\n";
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
    return 0;
}

void EmitStatus(const std::string& state) {
    EmitJson({
        { "event", "status" },
        { "state", state },
    });
}

void EmitError(const std::string& code, const std::string& message) {
    EmitJson({
        { "event", "error" },
        { "code", code },
        { "message", message },
    });
}

uint32_t ClampDim(int value, uint32_t fallback) {
    if (value <= 0) return fallback;
    return static_cast<uint32_t>(std::clamp(value, 64, 2048));
}

uint32_t ClampFps(int value, uint32_t fallback) {
    if (value <= 0) return fallback;
    return static_cast<uint32_t>(std::clamp(value, 1, 60));
}

int RunDumpMode(int argc, char** argv) {
    lcdfusion_wpe::LoadRequest req {};
    req.width  = 480;
    req.height = 480;
    req.fps    = 30;
    std::string dumpPath = "dump.png";
    std::string sensorsJson;
    int         frames   = 10;
    bool        testAudio = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto        nextVal = [&]() -> std::string {
            if (i + 1 < argc) return argv[++i];
            return {};
        };
        if (arg == "--dir")
            req.dir = nextVal();
        else if (arg == "--assets")
            req.assets = nextVal();
        else if (arg == "--props")
            req.initialPropsJson = nextVal();
        else if (arg == "--sensors")
            sensorsJson = nextVal();
        else if (arg == "--fit")
            req.fitMode = nextVal();
        else if (arg == "--gpu")
            req.gpu = lcdfusion_wpe::ParseGpuPreferenceString(nextVal());
        else if (arg == "--test-audio")
            testAudio = true;
        else if (arg == "--width")
            req.width = ClampDim(std::atoi(nextVal().c_str()), 480);
        else if (arg == "--height")
            req.height = ClampDim(std::atoi(nextVal().c_str()), 480);
        else if (arg == "--logical-width")
            req.logicalWidth = ClampDim(std::atoi(nextVal().c_str()), 0);
        else if (arg == "--logical-height")
            req.logicalHeight = ClampDim(std::atoi(nextVal().c_str()), 0);
        else if (arg == "--frames")
            frames = std::clamp(std::atoi(nextVal().c_str()), 1, 600);
        else if (arg == "--dump")
            dumpPath = nextVal();
    }

    if (req.dir.empty()) {
        std::fprintf(stderr,
                     "Usage:\n"
                     "  wpe-renderer --ipc | --ipc-pipe <base>\n"
                     "  wpe-renderer --dir <wallpaper_dir> [--assets <wpe_assets_dir>] "
                     "[--width 480] [--height 480] [--frames 10] [--props <json>] [--test-audio] [--dump out.png]\n");
        return 2;
    }

    lcdfusion_wpe::RendererEngine engine;
    std::vector<uint8_t>          lastBgra;
    uint32_t                      lastW = 0, lastH = 0;

    engine.SetFrameConsumer([&](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
        lastW = w;
        lastH = h;
        lastBgra.resize(static_cast<std::size_t>(w) * h * 4u);
        for (uint32_t y = 0; y < h; ++y) {
            std::memcpy(lastBgra.data() + static_cast<std::size_t>(y) * w * 4u,
                        bgra + static_cast<std::size_t>(y) * stride,
                        static_cast<std::size_t>(w) * 4u);
        }
    });

    std::string err, code;
    if (! engine.Load(req, err, code)) {
        std::fprintf(stderr, "Load failed [%s]: %s\n", code.c_str(), err.c_str());
        return 1;
    }
    if (! sensorsJson.empty()) {
        engine.SetSensors(sensorsJson);
    }
    if (testAudio) {
        engine.SetAudioCapturePaused(true);
        engine.InjectTestAudioTone(220.0f, 1.0f);
    }

    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < frames; ++f) {
        if (testAudio) {
            engine.InjectTestAudioTone(220.0f, 1.0f);
        }
        if (! engine.RenderFrame(1.0 / 30.0)) {
            std::fprintf(stderr, "RenderFrame failed at frame %d\n", f);
            return 1;
        }
        if (engine.IsWeb()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    if (lastBgra.empty() || lastW == 0 || lastH == 0) {
        std::fprintf(stderr, "No frame pixels captured!\n");
        return 1;
    }

    // Convert BGRA -> RGBA for PNG dump
    std::vector<uint8_t> rgba(lastBgra.size());
    for (std::size_t i = 0; i < lastBgra.size(); i += 4) {
        rgba[i + 0] = lastBgra[i + 2];
        rgba[i + 1] = lastBgra[i + 1];
        rgba[i + 2] = lastBgra[i + 0];
        rgba[i + 3] = lastBgra[i + 3];
    }

    int ok = stbi_write_png(dumpPath.c_str(),
                            static_cast<int>(lastW),
                            static_cast<int>(lastH),
                            4,
                            rgba.data(),
                            static_cast<int>(lastW * 4u));
    if (! ok) {
        std::fprintf(stderr, "Failed to write PNG: %s\n", dumpPath.c_str());
        return 1;
    }

    std::fprintf(stderr,
                 "Rendered %d frames (%ux%u) in %.1f ms (%.1f ms/frame) -> %s\n",
                 frames,
                 lastW,
                 lastH,
                 ms,
                 ms / frames,
                 dumpPath.c_str());
    engine.Shutdown();
    return 0;
}

void DisableProcessPowerThrottling() {
    struct PowerThrottlingState {
        ULONG Version;
        ULONG ControlMask;
        ULONG StateMask;
    };
    constexpr int   kProcessPowerThrottling                      = 4;
    constexpr ULONG kProcessPowerThrottlingCurrentVersion        = 1;
    constexpr ULONG kProcessPowerThrottlingExecutionSpeed        = 0x1;
    constexpr ULONG kProcessPowerThrottlingIgnoreTimerResolution = 0x4;

    using SetProcessInfoFn = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    HMODULE hKernel32      = GetModuleHandleW(L"kernel32.dll");
    if (! hKernel32) return;
    auto fnSet = reinterpret_cast<SetProcessInfoFn>(GetProcAddress(hKernel32, "SetProcessInformation"));
    if (! fnSet) return;

    HANDLE hSelf = GetCurrentProcess();
    // Apply each flag separately: Windows 10 does not know IGNORE_TIMER_RESOLUTION (0x4)
    // and would reject a combined mask with ERROR_INVALID_PARAMETER.
    PowerThrottlingState execState {
        kProcessPowerThrottlingCurrentVersion,
        kProcessPowerThrottlingExecutionSpeed,
        0
    };
    fnSet(hSelf, kProcessPowerThrottling, &execState, sizeof(execState));

    PowerThrottlingState timerState {
        kProcessPowerThrottlingCurrentVersion,
        kProcessPowerThrottlingIgnoreTimerResolution,
        0
    };
    fnSet(hSelf, kProcessPowerThrottling, &timerState, sizeof(timerState));
}

int RunIpcMode(const std::string& pipeBaseName) {
    lcdfusion_wpe::DiagInit();
    DIAG_INFO("Main", "RunIpcMode start: pipeBase=\"%s\" %s",
              pipeBaseName.c_str(),
              lcdfusion_wpe::DiagDescribeProcessContext().c_str());

    auto ipcState = std::make_shared<IpcState>();
    {
        std::lock_guard<std::mutex> lock(g_stdoutMutex);
        g_activeIpcState = ipcState;
    }

    if (! pipeBaseName.empty()) {
        auto        t0      = std::chrono::steady_clock::now();
        std::string inPath  = "\\\\.\\pipe\\" + pipeBaseName + "_in";
        std::string outPath = "\\\\.\\pipe\\" + pipeBaseName + "_out";
        ipcState->hPipeIn   = OpenNamedPipeWithRetry(
            inPath, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, FILE_FLAG_OVERLAPPED);
        if (ipcState->hPipeIn == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            DIAG_ERROR("Main", "Failed to open IPC input pipe: %s (err=%lu)", inPath.c_str(), err);
            std::fprintf(stderr, "Failed to open IPC input pipe: %s (err=%lu)\n", inPath.c_str(), err);
            return 3;
        }
        ipcState->hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_pipeOut = OpenNamedPipeWithRetry(outPath, FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE);
        if (g_pipeOut == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            DIAG_ERROR("Main", "Failed to open IPC output pipe: %s (err=%lu)", outPath.c_str(), err);
            std::fprintf(stderr, "Failed to open IPC output pipe: %s (err=%lu)\n", outPath.c_str(), err);
            CloseHandle(ipcState->hPipeIn);
            ipcState->hPipeIn = INVALID_HANDLE_VALUE;
            if (ipcState->hStopEvent) {
                CloseHandle(ipcState->hStopEvent);
                ipcState->hStopEvent = nullptr;
            }
            return 3;
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        DIAG_INFO("Main", "IPC pipes connected in %lld ms", static_cast<long long>(ms));
    }

    lcdfusion_wpe::DiagSetIpcSink([](const char* level, const std::string& message) {
        EmitJson({
            { "event", "log" },
            { "level", level ? level : "INFO" },
            { "message", message },
        });
    });

    auto processLine = [](const std::shared_ptr<IpcState>& st, std::string line) {
        // Strip CR if present
        if (! line.empty() && line.back() == '\r') line.pop_back();
        // Strip UTF-8 BOM if accidentally sent on first line
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        if (line.empty()) return;

        try {
            auto obj = json::parse(line);
            if (obj.is_object()) {
                {
                    std::lock_guard<std::mutex> lock(st->cmdMutex);
                    st->cmdQueue.push_back(std::move(obj));
                }
                st->cmdCv.notify_one();
            }
        } catch (const std::exception& ex) {
            EmitError("BAD_JSON", ex.what());
        }
    };

    constexpr std::size_t kMaxIpcLineBytes = 4u * 1024u * 1024u; // 4 MB cap
    std::thread readerThread([ipcState, processLine]() {
        if (ipcState->hPipeIn != INVALID_HANDLE_VALUE) {
            std::string acc;
            bool        discardUntilNl = false;
            char        buf[4096];
            HANDLE      hReadEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            while (! ipcState->stopRequested.load(std::memory_order_acquire)) {
                OVERLAPPED ov {};
                ov.hEvent = hReadEvent;
                if (hReadEvent) ResetEvent(hReadEvent);

                DWORD bytesRead = 0;
                BOOL  ok        = ReadFile(ipcState->hPipeIn, buf, sizeof(buf), &bytesRead, &ov);
                if (! ok) {
                    DWORD err = GetLastError();
                    if (err == ERROR_IO_PENDING) {
                        HANDLE waits[2] = { hReadEvent, ipcState->hStopEvent };
                        DWORD  count    = ipcState->hStopEvent ? 2u : 1u;
                        DWORD  wr       = WaitForMultipleObjects(count, waits, FALSE, INFINITE);
                        if (wr != WAIT_OBJECT_0) {
                            CancelIoEx(ipcState->hPipeIn, &ov);
                            DWORD dummy = 0;
                            GetOverlappedResult(ipcState->hPipeIn, &ov, &dummy, TRUE);
                            break;
                        }
                        if (! GetOverlappedResult(ipcState->hPipeIn, &ov, &bytesRead, FALSE) ||
                            bytesRead == 0) {
                            break;
                        }
                    } else {
                        break;
                    }
                } else if (bytesRead == 0) {
                    break;
                }

                if (discardUntilNl) {
                    const char* nlPtr = static_cast<const char*>(std::memchr(buf, '\n', bytesRead));
                    if (! nlPtr) continue;
                    discardUntilNl = false;
                    std::size_t remOff = static_cast<std::size_t>(nlPtr - buf) + 1;
                    if (remOff < bytesRead) {
                        acc.append(buf + remOff, bytesRead - remOff);
                    }
                } else {
                    acc.append(buf, bytesRead);
                }

                std::size_t nl = 0;
                while ((nl = acc.find('\n')) != std::string::npos) {
                    if (nl <= kMaxIpcLineBytes) {
                        processLine(ipcState, acc.substr(0, nl));
                    } else {
                        EmitError("LINE_TOO_LONG", "IPC command exceeded 4 MB limit");
                    }
                    acc.erase(0, nl + 1);
                }
                if (acc.size() > kMaxIpcLineBytes) {
                    acc.clear();
                    discardUntilNl = true;
                    EmitError("LINE_TOO_LONG", "IPC command exceeded 4 MB limit");
                }
            }
            if (hReadEvent) CloseHandle(hReadEvent);
            if (! discardUntilNl && ! acc.empty() && acc.size() <= kMaxIpcLineBytes &&
                ! ipcState->stopRequested.load(std::memory_order_acquire)) {
                processLine(ipcState, std::move(acc));
            }
        } else {
            std::string line;
            while (std::getline(std::cin, line)) {
                if (line.size() > kMaxIpcLineBytes) {
                    EmitError("LINE_TOO_LONG", "IPC command exceeded 4 MB limit");
                    continue;
                }
                processLine(ipcState, std::move(line));
            }
        }
        {
            std::lock_guard<std::mutex> lock(ipcState->cmdMutex);
            ipcState->stdinClosed = true;
        }
        ipcState->cmdCv.notify_one();
    });

    // Opt out of Windows 11 EcoQoS and Timer Resolution Throttling so offscreen rendering
    // keeps steady frame pacing even when the host window is occluded or in the background.
    DisableProcessPowerThrottling();

    // Request 1 ms timer granularity in IPC mode (via dynamic winmm lookup, zero extra import DLLs)
    // so frame pacing and audio capture wake within ~1 ms instead of Windows' default 15.6 ms tick.
    using TimePeriodFn = UINT(WINAPI*)(UINT);
    HMODULE      hWinmm    = LoadLibraryW(L"winmm.dll");
    TimePeriodFn fnEndPer  = nullptr;
    bool         timerHigh = false;
    if (hWinmm) {
        auto fnBegin = reinterpret_cast<TimePeriodFn>(GetProcAddress(hWinmm, "timeBeginPeriod"));
        fnEndPer     = reinterpret_cast<TimePeriodFn>(GetProcAddress(hWinmm, "timeEndPeriod"));
        if (fnBegin && fnBegin(1) == 0) {
            timerHigh = true;
        }
    }

    lcdfusion_wpe::RendererEngine engine;
    lcdfusion_wpe::ShmWriter      shm;

    engine.SetShmWriter(&shm);
    engine.SetFrameConsumer([&](const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride) {
        shm.PublishFrame(bgra, w, h, stride);
    });

    bool     quit      = false;
    bool     paused    = false;
    uint32_t targetFps = 30;
    auto     lastFrame = std::chrono::steady_clock::now();
    auto     nextFrame = lastFrame;

    while (! quit) {
        // Drain all queued commands first
        std::deque<json> pending;
        {
            std::unique_lock<std::mutex> lock(ipcState->cmdMutex);
            if (ipcState->cmdQueue.empty() && ! ipcState->stdinClosed) {
                if (! engine.IsLoaded() || paused) {
                    ipcState->cmdCv.wait(lock, [&]() {
                        return ! ipcState->cmdQueue.empty() || ipcState->stdinClosed;
                    });
                } else {
                    auto now = std::chrono::steady_clock::now();
                    if (now < nextFrame) {
                        ipcState->cmdCv.wait_until(lock, nextFrame, [&]() {
                            return ! ipcState->cmdQueue.empty() || ipcState->stdinClosed;
                        });
                    }
                }
            }
            pending.swap(ipcState->cmdQueue);
            if (ipcState->pipeBroken.load(std::memory_order_acquire) ||
                (pending.empty() && ipcState->stdinClosed)) {
                quit = true;
            }
        }

        for (std::size_t idx = 0; idx < pending.size(); ++idx) {
            const auto& msg = pending[idx];
            std::string cmd = msg.value("cmd", "");
            if (cmd == "quit") {
                quit = true;
                break;
            } else if (cmd == "resize") {
                // Coalesce superseded resize commands in the same batch so we don't try to open
                // already-disposed intermediate SHMs or perform wasted Vulkan swapchain rebuilds.
                bool superseded = false;
                for (std::size_t j = idx + 1; j < pending.size(); ++j) {
                    std::string nextCmd = pending[j].value("cmd", "");
                    if (nextCmd == "resize" || nextCmd == "load" || nextCmd == "quit") {
                        superseded = true;
                        break;
                    }
                }
                if (superseded) continue;
            } else if (cmd == "sensors") {
                // Coalesce superseded sensors commands in the same batch; only the latest matters.
                bool superseded = false;
                for (std::size_t j = idx + 1; j < pending.size(); ++j) {
                    std::string nextCmd = pending[j].value("cmd", "");
                    if (nextCmd == "sensors" || nextCmd == "quit") {
                        superseded = true;
                        break;
                    }
                }
                if (superseded) continue;
            }

            if (cmd == "load") {
                lcdfusion_wpe::LoadRequest req {};
                req.dir     = msg.value("dir", "");
                req.assets  = msg.value("assets", "");
                req.shmName = msg.value("shm", "");
                req.width         = ClampDim(msg.value("width", 480), 480);
                req.height        = ClampDim(msg.value("height", 480), 480);
                req.logicalWidth  = ClampDim(msg.value("logicalWidth", 0), req.width);
                req.logicalHeight = ClampDim(msg.value("logicalHeight", 0), req.height);
                req.fps           = ClampFps(msg.value("fps", 30), 30);
                req.fitMode       = msg.value("fit", "fill");
                req.gpu           = ParseGpuFromJson(msg);
                if (msg.contains("props") && msg["props"].is_object()) {
                    req.initialPropsJson = msg["props"].dump();
                }
                targetFps   = req.fps;

                DIAG_INFO("Main", "CMD load: dir=\"%s\" size=%ux%u logical=%ux%u fps=%u fit=%s shm=\"%s\" gpuName=\"%s\" hasLuid=%d",
                          req.dir.c_str(), req.width, req.height, req.logicalWidth, req.logicalHeight, req.fps, req.fitMode.c_str(),
                          req.shmName.c_str(), req.gpu.name.c_str(), req.gpu.hasLuid ? 1 : 0);

                std::string err, code;
                if (! shm.Open(req.shmName, req.width, req.height, err)) {
                    DIAG_ERROR("Main", "shm.Open failed: %s", err.c_str());
                    EmitError("SHM_OPEN_FAILED", err);
                    continue;
                }

                if (! engine.Load(req, err, code)) {
                    DIAG_ERROR("Main", "engine.Load failed [%s]: %s", code.c_str(), err.c_str());
                    shm.SetState(lcdfusion_wpe::kShmStateError);
                    EmitError(code.empty() ? "LOAD_FAILED" : code, err);
                    continue;
                }

                paused = false;
                engine.SetPaused(false);
                shm.SetState(lcdfusion_wpe::kShmStateRunning);
                lastFrame = std::chrono::steady_clock::now();
                nextFrame = lastFrame;

                // Render initial frame immediately so host has valid pixels right after ready
                engine.RenderFrame(1.0 / static_cast<double>(targetFps));
                DIAG_INFO("Main", "CMD load ready: backend=\"%s\" gpu=\"%s\"",
                          engine.BackendName().c_str(), engine.ActiveGpuName().c_str());
                EmitReady(req.width, req.height, engine.BackendName(), engine.ActiveGpuName());
            } else if (cmd == "resize") {
                uint32_t    newW    = ClampDim(msg.value("width", static_cast<int>(engine.Width())), 480);
                uint32_t    newH    = ClampDim(msg.value("height", static_cast<int>(engine.Height())), 480);
                uint32_t    newLogW = ClampDim(msg.value("logicalWidth", 0), newW);
                uint32_t    newLogH = ClampDim(msg.value("logicalHeight", 0), newH);
                uint32_t    newFps  = ClampFps(msg.value("fps", static_cast<int>(targetFps)), targetFps);
                std::string newShm  = msg.value("shm", "");
                std::string newFit  = msg.value("fit", "");
                targetFps           = newFps;

                DIAG_INFO("Main", "CMD resize: %ux%u logical=%ux%u fps=%u fit=%s shm=\"%s\"",
                          newW, newH, newLogW, newLogH, newFps, newFit.c_str(), newShm.c_str());

                std::string              err;
                lcdfusion_wpe::ShmWriter nextShm;
                bool                     hasNextShm = false;
                if (! newShm.empty()) {
                    if (! nextShm.Open(newShm, newW, newH, err)) {
                        DIAG_ERROR("Main", "resize shm.Open failed: %s", err.c_str());
                        EmitError("SHM_OPEN_FAILED", err);
                        continue;
                    }
                    hasNextShm = true;
                }
                if (engine.IsLoaded()) {
                    engine.SetTargetFps(targetFps);
                    if (! newFit.empty()) {
                        engine.SetFitMode(newFit);
                    }
                    if (! engine.Resize(newW, newH, err, newLogW, newLogH)) {
                        DIAG_ERROR("Main", "resize engine.Resize failed: %s", err.c_str());
                        if (hasNextShm) {
                            nextShm.SetState(lcdfusion_wpe::kShmStateError);
                            nextShm.Close();
                        } else {
                            shm.SetState(lcdfusion_wpe::kShmStateError);
                        }
                        EmitError("RESIZE_FAILED", err);
                        continue;
                    }
                    if (hasNextShm) {
                        shm.Swap(nextShm);
                        nextShm.Close();
                    }
                    shm.SetState(paused ? lcdfusion_wpe::kShmStatePaused
                                        : lcdfusion_wpe::kShmStateRunning);
                    if (! paused) {
                        engine.RenderFrame(1.0 / static_cast<double>(targetFps));
                    }
                } else if (hasNextShm) {
                    shm.Swap(nextShm);
                    nextShm.Close();
                }
                lastFrame = std::chrono::steady_clock::now();
                nextFrame = lastFrame;
                EmitReady(newW, newH, engine.BackendName(), engine.ActiveGpuName());
            } else if (cmd == "pause") {
                bool val = msg.value("value", false);
                DIAG_INFO("Main", "CMD pause: value=%d (prev=%d)", val ? 1 : 0, paused ? 1 : 0);
                paused   = val;
                engine.SetPaused(paused);
                shm.SetState(paused ? lcdfusion_wpe::kShmStatePaused
                                    : lcdfusion_wpe::kShmStateRunning);
                if (! paused) {
                    lastFrame = std::chrono::steady_clock::now();
                    nextFrame = lastFrame;
                }
                EmitStatus(paused ? "paused" : "running");
            } else if (cmd == "props") {
                if (msg.contains("values") && msg["values"].is_object()) {
                    std::string err;
                    if (! engine.SetProperties(msg["values"].dump(), err)) {
                        EmitError("PROPS_FAILED", err);
                        continue;
                    }
                    if (engine.IsLoaded() && ! paused) {
                        engine.RenderFrame(1.0 / static_cast<double>(targetFps));
                    }
                }
                EmitStatus("props_applied");
            } else if (cmd == "sensors") {
                if (msg.contains("data") && msg["data"].is_object()) {
                    engine.SetSensors(msg["data"].dump());
                }
            }
        }

        if (quit) break;

        if (engine.IsLoaded() && ! paused) {
            auto now = std::chrono::steady_clock::now();
            if (now >= nextFrame) {
                double dt = std::chrono::duration<double>(now - lastFrame).count();
                dt        = std::clamp(dt, 1.0 / 240.0, 0.25);
                lastFrame = now;

                engine.RenderFrame(dt);

                auto framePeriod =
                    std::chrono::nanoseconds(1000000000LL / static_cast<long long>(targetFps));
                nextFrame += framePeriod;
                auto after = std::chrono::steady_clock::now();
                if (after - nextFrame > framePeriod * 2) {
                    nextFrame = after + framePeriod;
                }
            }
        }
    }

    bool wasClosed = false;
    {
        std::lock_guard<std::mutex> lock(ipcState->cmdMutex);
        wasClosed = ipcState->stdinClosed;
    }
    DIAG_INFO("Main", "RunIpcMode shutting down (stdinClosed=%d pipeBroken=%d)",
              wasClosed ? 1 : 0,
              ipcState->pipeBroken.load(std::memory_order_acquire) ? 1 : 0);
    lcdfusion_wpe::DiagSetIpcSink({});
    shm.Close();
    engine.Shutdown();
    if (timerHigh && fnEndPer) fnEndPer(1);
    if (hWinmm) FreeLibrary(hWinmm);
    {
        std::lock_guard<std::mutex> lock(g_stdoutMutex);
        g_activeIpcState.reset();
        if (g_pipeOut != INVALID_HANDLE_VALUE) {
            CloseHandle(g_pipeOut);
            g_pipeOut = INVALID_HANDLE_VALUE;
        }
    }
    if (ipcState->hPipeIn != INVALID_HANDLE_VALUE) {
        ipcState->stopRequested.store(true, std::memory_order_release);
        if (ipcState->hStopEvent) {
            SetEvent(ipcState->hStopEvent);
        }
        CancelIoEx(ipcState->hPipeIn, nullptr);
        if (readerThread.joinable()) {
            readerThread.join();
        }
        CloseHandle(ipcState->hPipeIn);
        ipcState->hPipeIn = INVALID_HANDLE_VALUE;
        if (ipcState->hStopEvent) {
            CloseHandle(ipcState->hStopEvent);
            ipcState->hStopEvent = nullptr;
        }
    } else if (readerThread.joinable()) {
        // On normal quit command in stdin mode, std::getline might still block on stdin;
        // ipcState is heap-owned via shared_ptr so detaching is memory-safe.
        readerThread.detach();
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);

    bool        ipcMode      = false;
    bool        listGpusMode = false;
    std::string ipcPipeBase;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--ipc") == 0) {
            ipcMode = true;
        } else if (std::strcmp(argv[i], "--ipc-pipe") == 0 && i + 1 < argc) {
            ipcMode     = true;
            ipcPipeBase = argv[++i];
        } else if (std::strcmp(argv[i], "--list-gpus") == 0) {
            listGpusMode = true;
        }
    }

    if (listGpusMode) {
        return RunListGpusMode();
    }
    if (ipcMode) {
        return RunIpcMode(ipcPipeBase);
    }
    return RunDumpMode(argc, argv);
}
