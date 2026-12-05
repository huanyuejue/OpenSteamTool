#include "PendingAPICalls.h"

#include <mutex>
#include <unordered_map>

namespace PendingAPICalls {

namespace {

    std::mutex g_mutex;
    std::unordered_map<SteamAPICall_t, AppId_t> g_encryptedTickets;
    // 句柄是 Steam 分配的 HAuthTicket，不是 SteamAPICall_t，分开存。
    std::unordered_map<uint32, AppId_t> g_webApiTickets;
    std::atomic<uint32> g_lastWebApiHandle{0};

} // namespace

void RecordEncryptedTicket(SteamAPICall_t call, AppId_t appID)
{
    if (call == k_uAPICallInvalid || appID == k_uAppIdInvalid) return;

    std::scoped_lock lock(g_mutex);
    g_encryptedTickets[call] = appID;
}

std::optional<AppId_t> TakeEncryptedTicket(SteamAPICall_t call)
{
    std::scoped_lock lock(g_mutex);
    const auto it = g_encryptedTickets.find(call);
    if (it == g_encryptedTickets.end()) return std::nullopt;

    const AppId_t appID = it->second;
    g_encryptedTickets.erase(it);
    return appID;
}

void RecordWebApiTicket(uint32 hAuthTicket, AppId_t appID)
{
    if (hAuthTicket == 0 || appID == k_uAppIdInvalid) return;

    std::scoped_lock lock(g_mutex);
    g_webApiTickets[hAuthTicket] = appID;
    g_lastWebApiHandle.store(hAuthTicket, std::memory_order_relaxed);
}

std::optional<AppId_t> TakeWebApiTicket(uint32 hAuthTicket)
{
    std::scoped_lock lock(g_mutex);
    const auto it = g_webApiTickets.find(hAuthTicket);
    if (it == g_webApiTickets.end()) return std::nullopt;

    const AppId_t appID = it->second;
    g_webApiTickets.erase(it);
    return appID;
}

uint32 LastWebApiHandle()
{
    return g_lastWebApiHandle.load(std::memory_order_relaxed);
}

} // namespace PendingAPICalls
