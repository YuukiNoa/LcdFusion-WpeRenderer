#include "DiagLog.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <vector>

namespace lcdfusion_wpe
{

namespace
{

constexpr uint64_t kMaxLogBytes = 5ULL * 1024ULL * 1024ULL;

std::mutex   g_diagMutex;
std::wstring g_logDir;
std::wstring g_logPath;
HANDLE       g_logHandle       = INVALID_HANDLE_VALUE;
uint64_t     g_logBytesWritten = 0;
bool         g_inited          = false;
DiagIpcSink  g_ipcSink;

std::string WideToUtf8Diag(const wchar_t* w) {
    if (! w || ! *w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring ResolveLogDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD   n             = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf) + L"\\LcdFusion\\logs";
    }
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf) + L"\\LcdFusion\\logs";
    }
    n = GetTempPathW(MAX_PATH, buf);
    if (n > 0 && n < MAX_PATH) {
        return std::wstring(buf) + L"LcdFusion_logs";
    }
    return {};
}

void OpenLogHandleLocked() {
    if (g_logHandle != INVALID_HANDLE_VALUE || g_logPath.empty()) return;
    g_logHandle = CreateFileW(
        g_logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz {};
        if (GetFileSizeEx(g_logHandle, &sz) && sz.QuadPart >= 0) {
            g_logBytesWritten = static_cast<uint64_t>(sz.QuadPart);
        }
    }
}

void RotateLogIfNeededLocked() {
    if (g_logPath.empty() || g_logBytesWritten <= kMaxLogBytes) return;
    if (g_logHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logHandle);
        g_logHandle = INVALID_HANDLE_VALUE;
    }
    std::wstring prev = g_logDir + L"\\wpe-renderer.prev.log";
    MoveFileExW(g_logPath.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    g_logBytesWritten = 0;
    OpenLogHandleLocked();
}

void EnsureInitLocked() {
    if (g_inited) return;
    g_inited = true;

    g_logDir = ResolveLogDir();
    if (g_logDir.empty()) return;

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(g_logDir), ec);
    g_logPath = g_logDir + L"\\wpe-renderer.log";

    // Best-effort rotate when > 5 MB
    auto sz = std::filesystem::file_size(std::filesystem::path(g_logPath), ec);
    if (! ec && sz > kMaxLogBytes) {
        std::wstring prev = g_logDir + L"\\wpe-renderer.prev.log";
        MoveFileExW(g_logPath.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    OpenLogHandleLocked();
}

DWORD GetCurrentIntegrityRid() {
    HANDLE hTok = nullptr;
    if (! OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok) || ! hTok) return 0;
    DWORD len = 0;
    GetTokenInformation(hTok, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0 && len < 4096) {
        std::vector<uint8_t> buf(len);
        if (GetTokenInformation(hTok, TokenIntegrityLevel, buf.data(), len, &len)) {
            auto* tml = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buf.data());
            if (tml->Label.Sid) {
                PUCHAR cnt = GetSidSubAuthorityCount(tml->Label.Sid);
                if (cnt && *cnt > 0) {
                    PDWORD sub = GetSidSubAuthority(tml->Label.Sid, static_cast<DWORD>(*cnt - 1));
                    if (sub) rid = *sub;
                }
            }
        }
    }
    CloseHandle(hTok);
    return rid;
}

std::string GetInputDesktopNameDiag() {
    HDESK hDesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (! hDesk) {
        return "<open-err=" + std::to_string(GetLastError()) + ">";
    }
    wchar_t name[256] = {};
    DWORD   needed    = 0;
    std::string res;
    if (GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &needed)) {
        res = WideToUtf8Diag(name);
    } else {
        res = "<query-err=" + std::to_string(GetLastError()) + ">";
    }
    CloseDesktop(hDesk);
    return res;
}

} // namespace

void DiagInit() {
    std::lock_guard<std::mutex> lk(g_diagMutex);
    EnsureInitLocked();
}

void DiagSetIpcSink(DiagIpcSink sink) {
    std::lock_guard<std::mutex> lk(g_diagMutex);
    g_ipcSink = std::move(sink);
}

std::string DiagDescribeProcessContext() {
    DWORD pid       = GetCurrentProcessId();
    DWORD sessionId = 0;
    ProcessIdToSessionId(pid, &sessionId);
    DWORD rid = GetCurrentIntegrityRid();

    const char* ilName = "Unknown";
    if (rid >= 0x4000) ilName = "System";
    else if (rid >= 0x3000) ilName = "High";
    else if (rid >= 0x2000) ilName = "Medium";
    else if (rid >= 0x1000) ilName = "Low";

    wchar_t tempBuf[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempBuf);

    std::ostringstream oss;
    oss << "pid=" << pid
        << " session=" << sessionId
        << " il=" << ilName << "(0x" << std::hex << rid << std::dec << ")"
        << " inputDesktop=" << GetInputDesktopNameDiag()
        << " temp=\"" << WideToUtf8Diag(tempBuf) << "\"";
    return oss.str();
}

void DiagLog(const char* level, const char* category, const char* fmt, ...) {
    char stackBuf[1024];
    va_list args;
    va_start(args, fmt);
    va_list argsCopy;
    va_copy(argsCopy, args);
    int needed = std::vsnprintf(stackBuf, sizeof(stackBuf), fmt, args);
    va_end(args);

    std::string msg;
    if (needed >= 0 && static_cast<std::size_t>(needed) < sizeof(stackBuf)) {
        msg.assign(stackBuf, static_cast<std::size_t>(needed));
    } else if (needed > 0) {
        std::vector<char> dyn(static_cast<std::size_t>(needed) + 1);
        std::vsnprintf(dyn.data(), dyn.size(), fmt, argsCopy);
        msg.assign(dyn.data(), static_cast<std::size_t>(needed));
    }
    va_end(argsCopy);

    SYSTEMTIME st {};
    GetLocalTime(&st);
    DWORD pid = GetCurrentProcessId();
    DWORD tid = GetCurrentThreadId();

    char hdr[128];
    std::snprintf(hdr, sizeof(hdr),
                  "%04u-%02u-%02u %02u:%02u:%02u.%03u [PID:%lu T:%lu] [%s] [%s] ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                  static_cast<unsigned long>(pid),
                  static_cast<unsigned long>(tid),
                  level ? level : "INFO",
                  category ? category : "Wpe");

    std::string fullLine = std::string(hdr) + msg + "\r\n";

    DiagIpcSink sinkCopy;
    {
        std::lock_guard<std::mutex> lk(g_diagMutex);
        EnsureInitLocked();
        if (! g_logPath.empty()) {
            if (g_logHandle == INVALID_HANDLE_VALUE) {
                OpenLogHandleLocked();
            }
            if (g_logHandle != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                if (WriteFile(g_logHandle,
                              fullLine.data(),
                              static_cast<DWORD>(fullLine.size()),
                              &written,
                              nullptr)) {
                    g_logBytesWritten += written;
                    RotateLogIfNeededLocked();
                } else {
                    CloseHandle(g_logHandle);
                    g_logHandle = INVALID_HANDLE_VALUE;
                }
            }
        }
        sinkCopy = g_ipcSink;
    }

    if (sinkCopy) {
        std::string ipcText = std::string("[") + (category ? category : "Wpe") + "] " + msg;
        sinkCopy(level ? level : "INFO", ipcText);
    }
}

} // namespace lcdfusion_wpe
