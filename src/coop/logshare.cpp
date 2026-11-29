#include "coop/logshare.hpp"
#include "coop/coop.hpp"

#include "net-protocol.hpp"
#include "net-session.hpp"
#include "net-player.hpp"
#include "log.hpp"

#include <Windows.h>
#include <share.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace coop::logshare {

    namespace {

        constexpr float  kSendGap = 1.0f / 30.0f;     // at most ~30 chunks a second (~33 KB/s) per partner
        constexpr int    kWindow = 6;                  // chunks in flight before waiting for a confirmation
        constexpr float  kResendAfter = 0.6f;          // nothing confirmed for this long -> resend from the last confirmed byte
        float g_now = 0.0f;                            // main-thread clock, set by Tick

        std::string Dir()
        {
            char path[MAX_PATH];
            const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
            if (n == 0 || n >= MAX_PATH) return {};
            std::string s(path, n);
            const size_t slash = s.find_last_of("\\/");
            return slash == std::string::npos ? std::string{} : s.substr(0, slash + 1);
        }

        // ------------------------------------------------------------------ sending our log
        const uint32_t g_logId = static_cast<uint32_t>(GetTickCount64() ^ (static_cast<uint64_t>(GetCurrentProcessId()) << 16)) | 1u;

        struct Out {
            uint32_t acked = 0;        // partner has everything before this byte
            uint32_t next = 0;         // next byte to send
            float    lastSend = -1.0f;
            float    lastProgress = 0.0f;
        };
        Out g_out[kMaxNetPlayers];

        // Up to `max` bytes of our own log from `offset` (the logger only denies writers).
        size_t ReadOwnLog(uint32_t offset, uint8_t* out, size_t max, uint32_t* fileSize)
        {
            static const std::string path = Dir() + "tlou2-coop.log";
            HANDLE f = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) { *fileSize = 0; return 0; }
            LARGE_INTEGER sz{};
            GetFileSizeEx(f, &sz);
            *fileSize = static_cast<uint32_t>(sz.QuadPart);
            size_t got = 0;
            if (offset < *fileSize) {
                LARGE_INTEGER at{}; at.QuadPart = offset;
                SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
                DWORD n = 0;
                const DWORD want = static_cast<DWORD>((std::min)(max, static_cast<size_t>(*fileSize - offset)));
                if (ReadFile(f, out, want, &n, nullptr)) got = n;
            }
            CloseHandle(f);
            return got;
        }

        void TickSend(uint8_t slot, float now)
        {
            Out& o = g_out[slot];
            if (o.lastSend >= 0.0f && now - o.lastSend < kSendGap) return;
            // nothing confirmed for a while with bytes in flight -> go back to the last confirmed byte
            if (o.next > o.acked && now - o.lastProgress > kResendAfter) { o.next = o.acked; o.lastProgress = now; }
            if (o.next >= o.acked + static_cast<uint32_t>(kWindow * kCoopLogChunkBytes)) return;

            static CoopLogChunkPayload pkt;
            uint32_t size = 0;
            const size_t n = ReadOwnLog(o.next, pkt.data, kCoopLogChunkBytes, &size);
            if (n == 0) return;                            // all sent (or no log)
            pkt.logId = g_logId;
            pkt.offset = o.next;
            pkt.len = static_cast<uint16_t>(n);
            net::session::SendCoopLog(false, slot, &pkt, offsetof(CoopLogChunkPayload, data) + n);
            o.next += static_cast<uint32_t>(n);
            o.lastSend = now;
        }

        // ------------------------------------------------------------------ receiving the partner's
        struct In {
            uint32_t logId = 0;
            uint32_t expected = 0;
            FILE*    file = nullptr;
            bool     announced = false;
        };
        In g_in[kMaxNetPlayers];

        void CloseIn(In& in)
        {
            if (in.file) fclose(in.file);
            in = In{};
        }
    }

    void Tick(float now)
    {
        g_now = now;
        if (!net::session::IsConnected() || !coop::ShareLog()) return;
        for (NetPlayer& p : NetPlayers::Remotes()) {
            if (!p.active || p.netSlot < 0 || p.netSlot >= kMaxNetPlayers) continue;
            TickSend(static_cast<uint8_t>(p.netSlot), now);
        }
    }

    void OnAck(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        if (senderSlot >= kMaxNetPlayers || size < sizeof(CoopLogAckPayload)) return;
        CoopLogAckPayload a;
        memcpy(&a, data, sizeof(a));
        if (a.logId != g_logId) return;
        Out& o = g_out[senderSlot];
        if (a.nextOffset > o.acked) {                  // progress
            o.acked = a.nextOffset;
            if (o.next < o.acked) o.next = o.acked;
            o.lastProgress = g_now;
        }
        else if (a.nextOffset < o.acked) {             // the partner started its copy over: so do we
            o.acked = o.next = a.nextOffset;
            o.lastProgress = g_now;
        }
    }

    void OnChunk(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        if (senderSlot >= kMaxNetPlayers || size < offsetof(CoopLogChunkPayload, data)) return;
        static CoopLogChunkPayload c;
        memcpy(&c, data, (std::min)(size, sizeof(c)));
        if (c.len > kCoopLogChunkBytes || size < offsetof(CoopLogChunkPayload, data) + c.len) return;

        In& in = g_in[senderSlot];
        if (c.logId != in.logId) {                     // a new log (new game start on their side)
            CloseIn(in);
            in.logId = c.logId;
        }
        if (c.offset == in.expected && c.len > 0) {
            if (!in.file) {
                char name[64];
                if (senderSlot <= 1) snprintf(name, sizeof(name), "tlou2-coop-partner.log");   // the only partner in a 2-player game
                else snprintf(name, sizeof(name), "tlou2-coop-partner-%u.log", senderSlot);
                const std::string path = Dir() + name;
                in.file = _fsopen(path.c_str(), c.offset == 0 ? "wb" : "ab", _SH_DENYWR);
                if (in.file && !in.announced) {
                    in.announced = true;
                    TO1_LOG("[log-share] receiving %s's log -> %s\n", NetPlayers::BySlot(senderSlot).name, name);
                }
            }
            if (in.file) {
                fwrite(c.data, 1, c.len, in.file);
                fflush(in.file);
                in.expected += c.len;
            }
        }
        CoopLogAckPayload a{ in.logId, in.expected };
        net::session::SendCoopLog(true, senderSlot, &a, sizeof(a));
    }

    void Reset()
    {
        for (Out& o : g_out) o = Out{};
        for (In& in : g_in) CloseIn(in);
    }
}
