#include "Hooks_IPC.h"
#include "Hooks_IPC_ISteamUtils.h"
#include "Hooks_Misc.h"
#include "PendingAPICalls.h"
#include "Steam/Callback.h"
#include "Utils/Config/LuaConfig.h"
#include "Utils/Logging/Log.h"
#include "Utils/Tickets/AppTicket.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

namespace {
    using namespace IPCMessages::IClientUtils;

    template <class CallbackT>
    bool WriteAPICallResult(CUtlBuffer* pWrite,uint32 callbackCapacity,const CallbackT& callback)
    {
        static_assert(std::is_trivially_copyable_v<CallbackT>);
        if (callbackCapacity < sizeof(CallbackT)) return false;

        GetAPICallResultResp resp{pWrite, callbackCapacity};
        if (!resp.ok()) return false;
        if (!resp.set_pCallback(IPCMessages::asBytes(callback))) return false;
        resp.set_returnValue(true);
        resp.set_pbFailed(false);
        return true;
    }

    // [Post-Handler]: IClientUtils::GetAppID
    //  SpawnProcess rewrites pGameID to 480 for OnlineFix games,
    //  so steamclient returns 480.  Restore the real app_id.
    //  GetAppID reads and updates the response steamclient pre-filled.
    void HandlerPost_IClientUtils_GetAppID(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        // P2P 起来之后保持 480：联机会话证书按 480 签发，再改回真实 appid 会对不上。
        // 本次启动配了 -realappid 时该判断恒为 false，仍然如实回答真实 appid。
        if (Hooks_Misc::ShouldReportOnlineFixAppId()) return;

        AppId_t realAppId = Hooks_Misc::ResolveAppId();
        if (!realAppId) return;

        GetAppIDResp resp{pWrite};
        if (!resp.ok()) return;

        // Read what steamclient just wrote, decide whether to spoof.
        const AppId_t current = resp.returnValue();
        if (current == realAppId) return;
        resp.set_returnValue(realAppId);
        LOG_IPC_INFO("GetAppID: spoof response {} -> {}", current, realAppId);
    }

    // ════════════════════════════════════════════════════════════════
    //  GetAPICallResult per-callback handlers
    // ════════════════════════════════════════════════════════════════

    bool HandleCallback_EncryptedAppTicketResponse(CUtlBuffer* pWrite, uint64 hAsyncCall, uint32 cubCallback)
    {
        const auto appId = PendingAPICalls::TakeEncryptedTicket(hAsyncCall);
        if (!appId) return false;

        EncryptedAppTicketResponse_t callback{};
        callback.m_eResult = k_EResultOK;
        if (!WriteAPICallResult(pWrite, cubCallback, callback)) {
            PendingAPICalls::RecordEncryptedTicket(hAsyncCall, *appId);
            LOG_IPC_WARN("Failed to write EncryptedAppTicketResponse for AppId={} hAsyncCall=0x{:X}", 
                            *appId, hAsyncCall);
            return false;
        }
        LOG_IPC_DEBUG("Set K_EResultOK for EncryptedAppTicketResponse callback, AppId={} hAsyncCall=0x{:X}",
                        *appId, hAsyncCall);
        return true;
    }

    struct APICallResultHandlerEntry {
        uint32 callbackId;
        bool (*handler)(CUtlBuffer* pWrite, uint64 hAsyncCall, uint32 cubCallback);
    };


    // [Post-Handler]: IClientUtils::GetAPICallResult
    // Web API 票的异步回调。游戏用 GetAuthTicketForWebApi 拿到的句柄来 pump，
    // 这里把之前存下的票塞进 m_rgubTicket。
    bool HandleCallback_GetTicketForWebApiResponse(CUtlBuffer* pWrite, uint64 hAsyncCall, uint32 cubCallback)
    {
        if (cubCallback < sizeof(GetTicketForWebApiResponse_t)) {
            LOG_IPC_WARN("GetTicketForWebApiResponse: buffer too small ({} bytes)",
                         cubCallback);
            return false;
        }

        // 假入库账号下 Steam 不肯签发，句柄是我们自己编的，回调也不会由
        // 它派发；游戏来 pump 这条时直接按当前运行的 appid 作答。
        // 先试记录的句柄映射，查不到就退回当前 appid——WebApi 票一次只
        // 有一张在用，这样兜不会串。
        std::optional<AppId_t> appId;
        {
            auto bytes = GetAPICallResultResp{pWrite, cubCallback}.pCallback();
            if (bytes.size() >= sizeof(uint32)) {
                uint32 handle = 0;
                memcpy(&handle, bytes.data(), sizeof(handle));
                appId = PendingAPICalls::TakeWebApiTicket(handle);
            }
        }
        if (!appId) {
            const AppId_t running = Hooks_Misc::ResolveAppId();
            if (LuaConfig::HasDepot(running, false)) {
                appId = running;
                LOG_IPC_DEBUG("GetTicketForWebApiResponse: no handle match, fall back to running appid={}",
                              running);
            }
        }
        if (!appId) {
            LOG_IPC_DEBUG("GetTicketForWebApiResponse: cannot resolve appid, skip");
            return false;
        }

        const auto ticket = AppTicket::GetAuthSessionTicketFromFile(*appId);
        if (ticket.empty()) {
            LOG_IPC_WARN("GetTicketForWebApiResponse: AppId={} ticket file gone", *appId);
            return false;
        }

        GetTicketForWebApiResponse_t callback{};
        // 句柄要和游戏拿去 pump 的那个对上，否则它对不上这次请求。
        callback.m_hAuthTicket = PendingAPICalls::LastWebApiHandle();
        callback.m_eResult = k_EResultOK;
        callback.m_cubTicket = static_cast<int>(ticket.size());
        memcpy(callback.m_rgubTicket, ticket.data(),
               std::min<size_t>(ticket.size(), sizeof(callback.m_rgubTicket)));

        if (!WriteAPICallResult(pWrite, cubCallback, callback)) {
            LOG_IPC_WARN("GetTicketForWebApiResponse: failed to write AppId={}", *appId);
            return false;
        }
        LOG_IPC_INFO("GetTicketForWebApiResponse: AppId={} delivered {} bytes", *appId, ticket.size());
        return true;
    }

    constexpr APICallResultHandlerEntry kAPICallResultHandlers[] = {
        { EncryptedAppTicketResponse_t::k_iCallback, HandleCallback_EncryptedAppTicketResponse },
        { GetTicketForWebApiResponse_t::k_iCallback, HandleCallback_GetTicketForWebApiResponse },
    };

    // [Post-Handler]: IClientUtils::GetAPICallResult
    void HandlerPost_IClientUtils_GetAPICallResult(CPipeClient*, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        GetAPICallResultReq req{pRead};
        if (!req.ok()) return;

        AppId_t appId = Hooks_Misc::ResolveAppId();
        LOG_IPC_DEBUG("{}, AppId={}", req.DebugString(),appId);
        for (const auto& entry : kAPICallResultHandlers) {
            if (entry.callbackId == req.iCallbackExpected()) {
                entry.handler(pWrite, req.hSteamAPICall(), req.cubCallback());
                return;
            }
        }
    }

} // namespace

namespace Hooks_IPC_ISteamUtils {
    void Register() {
        IPCHandlerEntry UtilsEntries[] = {
            ADD_IPC_POST_HANDLER(IClientUtils, GetAppID),
            ADD_IPC_POST_HANDLER(IClientUtils, GetAPICallResult),
        };
        Hooks_IPC::RegisterHandlers(UtilsEntries);
    }
}
