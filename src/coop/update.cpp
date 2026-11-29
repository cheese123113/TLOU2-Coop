#include "coop/update.hpp"
#include "coop/version.hpp"

#include "log.hpp"

#include <Windows.h>
#include <winhttp.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace coop::update {

    namespace {

        constexpr const wchar_t* kLatestUrl = L"https://api.github.com/repos/cheese123113/TLOU2-Coop/releases/latest";
        constexpr const wchar_t* kAgent = L"TLOU2-Coop-updater";      // generic client name, nothing about the player
        constexpr size_t kMaxJson = 512 * 1024;
        constexpr size_t kMinDll = 300 * 1024, kMaxDll = 20 * 1024 * 1024;

        std::atomic<State> g_state{ State::Idle };
        char g_latest[32] = "";
        char g_error[96] = "";
        std::string g_dllUrl;          // written by the check thread before g_state = Available

        void Fail(const char* why)
        {
            snprintf(g_error, sizeof(g_error), "%s", why);
            TO1_LOG("[update] %s\n", why);
            g_state.store(State::Failed, std::memory_order_release);
        }

        std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }   // URLs are ASCII

        // HTTPS GET (WinHTTP follows GitHub's redirect to its download host by itself).
        bool HttpGet(const std::wstring& url, std::string& out, size_t maxBytes, bool githubApi)
        {
            out.clear();
            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            wchar_t host[256] = {}, path[2048] = {};
            uc.lpszHostName = host; uc.dwHostNameLength = 256;
            uc.lpszUrlPath = path;  uc.dwUrlPathLength = 2048;
            wchar_t extra[1024] = {};
            uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 1024;
            if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) return false;
            std::wstring object = std::wstring(path) + extra;

            bool ok = false;
            HINTERNET s = WinHttpOpen(kAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
            HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
            if (r) {
                WinHttpSetTimeouts(r, 10000, 10000, 15000, 30000);
                const wchar_t* hdr = githubApi ? L"Accept: application/vnd.github+json\r\n" : WINHTTP_NO_ADDITIONAL_HEADERS;
                if (WinHttpSendRequest(r, hdr, githubApi ? static_cast<DWORD>(-1L) : 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                    WinHttpReceiveResponse(r, nullptr)) {
                    DWORD status = 0, len = sizeof(status);
                    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &len, WINHTTP_NO_HEADER_INDEX);
                    if (status == 200) {
                        ok = true;
                        for (;;) {
                            DWORD avail = 0;
                            if (!WinHttpQueryDataAvailable(r, &avail)) { ok = false; break; }
                            if (avail == 0) break;
                            if (out.size() + avail > maxBytes) { ok = false; break; }
                            const size_t at = out.size();
                            out.resize(at + avail);
                            DWORD got = 0;
                            if (!WinHttpReadData(r, &out[at], avail, &got)) { ok = false; break; }
                            out.resize(at + got);
                        }
                    }
                    else TO1_LOG("[update] HTTP %lu from GitHub\n", status);
                }
            }
            if (r) WinHttpCloseHandle(r);
            if (c) WinHttpCloseHandle(c);
            if (s) WinHttpCloseHandle(s);
            return ok;
        }

        // The string value of "key" at or after `from` in GitHub's JSON (whitespace-tolerant).
        bool JsonString(const std::string& j, const char* key, size_t from, std::string& out, size_t* endPos = nullptr)
        {
            const std::string k = std::string("\"") + key + "\"";
            size_t p = j.find(k, from);
            if (p == std::string::npos) return false;
            p += k.size();
            while (p < j.size() && (j[p] == ' ' || j[p] == '\t' || j[p] == '\r' || j[p] == '\n')) ++p;
            if (p >= j.size() || j[p] != ':') return false;
            ++p;
            while (p < j.size() && (j[p] == ' ' || j[p] == '\t' || j[p] == '\r' || j[p] == '\n')) ++p;
            if (p >= j.size() || j[p] != '"') return false;
            const size_t q = j.find('"', p + 1);
            if (q == std::string::npos) return false;
            out = j.substr(p + 1, q - p - 1);
            if (endPos) *endPos = q + 1;
            return true;
        }

        std::wstring OwnPath()
        {
            HMODULE self = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(&CleanupOld), &self)) return {};
            wchar_t p[MAX_PATH];
            const DWORD n = GetModuleFileNameW(self, p, MAX_PATH);
            return (n == 0 || n >= MAX_PATH) ? std::wstring{} : std::wstring(p, n);
        }

        void CheckThread()
        {
            std::string json;
            if (!HttpGet(kLatestUrl, json, kMaxJson, true)) { Fail("update check: could not reach GitHub"); return; }
            std::string tag;
            int major = 0, minor = 0;
            if (!JsonString(json, "tag_name", 0, tag) || sscanf_s(tag.c_str(), "m%d.%d", &major, &minor) != 2) {
                Fail("update check: no version in GitHub's answer");
                return;
            }
            snprintf(g_latest, sizeof(g_latest), "M%d.%d", major, minor);
            const bool newer = major > coop::version::kMajor || (major == coop::version::kMajor && minor > coop::version::kMinor);
            if (!newer) {
                TO1_LOG("[update] up to date (%s, latest on GitHub %s)\n", coop::version::kName, g_latest);
                g_state.store(State::UpToDate, std::memory_order_release);
                return;
            }
            // the release's winmm.dll asset: its "name" comes before its "browser_download_url"
            size_t at = 0, from = 0;
            std::string name, url;
            while (JsonString(json, "name", from, name, &at)) {
                if (name == "winmm.dll" && JsonString(json, "browser_download_url", at, url)) break;
                url.clear();
                from = at;
            }
            if (url.empty() || url.rfind("https://github.com/cheese123113/TLOU2-Coop/", 0) != 0) {
                Fail("update: the new release has no winmm.dll to download");
                return;
            }
            g_dllUrl = url;
            TO1_LOG("[update] %s is available (you have %s)\n", g_latest, coop::version::kName);
            g_state.store(State::Available, std::memory_order_release);
        }

        void DownloadThread()
        {
            std::string dll;
            if (!HttpGet(Widen(g_dllUrl), dll, kMaxDll, false)) { Fail("update: download failed"); return; }
            // a co-op build: a PE image of sane size that carries our log file name
            if (dll.size() < kMinDll || dll[0] != 'M' || dll[1] != 'Z' || dll.find("tlou2-coop.log") == std::string::npos) {
                Fail("update: the download is not a co-op build");
                return;
            }
            const std::wstring self = OwnPath();
            if (self.empty()) { Fail("update: cannot find the mod's own file"); return; }
            const std::wstring fresh = self + L".new", old = self + L".old";

            HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) { Fail("update: cannot write to the game folder"); return; }
            DWORD wrote = 0;
            const bool okWrite = WriteFile(f, dll.data(), static_cast<DWORD>(dll.size()), &wrote, nullptr) && wrote == dll.size();
            CloseHandle(f);
            if (!okWrite) { DeleteFileW(fresh.c_str()); Fail("update: writing the new file failed"); return; }

            // the running DLL can be renamed (not overwritten): old aside, new in its place
            if (!MoveFileExW(self.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                DeleteFileW(fresh.c_str());
                Fail("update: cannot move the running mod aside");
                return;
            }
            if (!MoveFileExW(fresh.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                MoveFileExW(old.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING);   // put it back
                DeleteFileW(fresh.c_str());
                Fail("update: cannot put the new mod in place");
                return;
            }
            TO1_LOG("[update] installed %s (%zu bytes) - it loads on the next game start\n", g_latest, dll.size());
            g_state.store(State::Done, std::memory_order_release);
        }
    }

    void CleanupOld()
    {
        const std::wstring self = OwnPath();
        if (self.empty()) return;
        const std::wstring old = self + L".old";
        if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES && DeleteFileW(old.c_str()))
            TO1_LOG("[update] removed the previous version's winmm.dll.old\n");
    }

    void StartCheck()
    {
        State expect = State::Idle;
        if (!g_state.compare_exchange_strong(expect, State::Checking)) return;
        std::thread(CheckThread).detach();
    }

    void StartDownload()
    {
        State expect = State::Available;
        if (!g_state.compare_exchange_strong(expect, State::Downloading)) return;
        std::thread(DownloadThread).detach();
    }

    // Relaunch through Steam once this process is gone (Steam will not start a second copy while
    // this one runs), then end this process. The waiter is PowerShell's Wait-Process.
    bool RestartGame()
    {
        constexpr unsigned kAppId = 2531310;           // The Last of Us Part II Remastered on Steam
        wchar_t cmd[512];
        swprintf_s(cmd, L"powershell.exe -NoProfile -NonInteractive -Command \"Wait-Process -Id %lu -Timeout 120 -ErrorAction SilentlyContinue; Start-Process 'steam://rungameid/%u'\"",
            GetCurrentProcessId(), kAppId);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_BREAKAWAY_FROM_JOB,
            nullptr, nullptr, &si, &pi);
        if (!ok) ok = CreateProcessW(nullptr, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        if (!ok) { TO1_LOG("[update] could not start the restart waiter (error %lu)\n", GetLastError()); return false; }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        TO1_LOG("[update] restarting the game through Steam\n");
        TerminateProcess(GetCurrentProcess(), 0);
        return true;
    }

    State       GetState() { return g_state.load(std::memory_order_acquire); }
    const char* LatestName() { return g_latest; }
    const char* LastError() { return g_error; }
}
