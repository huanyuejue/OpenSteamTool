#include "Hooks_IPC.h"
#include "Hooks_CallBack.h"
#include "Hooks_IPC_ISteamUser.h"
#include "Hooks_Package.h"
#include "Steam/Callback.h"
#include "PendingAPICalls.h"
#include "Utils/Tickets/AppTicket.h"
#include "Pipe/PipeManager.h"
#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"
#include "Utils/Logging/Log.h"
#include "Hooks_Misc.h"

#include <span>
#include <vector>

namespace {
    using namespace IPCMessages::IClientUser;

    // 合成句柄的基址。Steam 自己分配的 HAuthTicket 是小整数递增，
    // 这里用一个明显不同的高位前缀，避免和真实句柄撞车。
    constexpr uint32 kSyntheticWebApiHandleBase = 0x7A5E0000;

    // [Post-Handler]: IClientUser::GetSteamID
    void HandlerPost_IClientUser_GetSteamID(CPipeClient* pipe,CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();
        GetSteamIDResp resp{pWrite};
        if (!resp.ok()) return;

        if (!PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            LOG_IPC_TRACE("IClientUser::GetSteamID: AppId={} not in authorization window, skip spoofing", appId);
            return;
        }

        const uint64 spoofed = AppTicket::GetSpoofSteamID(appId);
        if (!spoofed) {
            LOG_IPC_WARN("IClientUser::GetSteamID: AppId={} no valid steamid - cannot spoof", appId);
            return;
        }

        LOG_IPC_DEBUG("IClientUser::GetSteamID: AppId={} Original: {} -> Spoofed: 0x{:X}({})", 
                        appId,resp.DebugString(),spoofed, spoofed);
        resp.set_returnValue(spoofed);
    }

    // [Post-Handler]: IClientUser::GetAppOwnershipTicketExtendedData
    void HandlerPost_IClientUser_GetAppOwnershipTicketExtendedData(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        GetAppOwnershipTicketExtendedDataReq req{pRead};
        if (!req.ok()) return;

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData:{}", req.DebugString());
        if (req.cbMaxTicket() < 0) return;

        AppTicket::AppOwnershipTicket ticket{};
        AppId_t appId = req.unAppID() == kOnlineFixAppId ? Hooks_Misc::ResolveAppId() : req.unAppID();
        
        AppTicket::AppTicketSource ticketSource;
        if (PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            ticketSource = AppTicket::AppTicketSource::CredentialStoreOnly;
        } else if (PipeManager::DenuvoAuth::IsGamePipe(pipe)) {
            // 窗口外的真游戏：D 加密这时看的是另一套校验，给伪造票。
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} not in authorization window, only forge available", appId);
            ticketSource = AppTicket::AppTicketSource::ForgeOnly;
        } else {
            // 不是装在这个 Steam 库里的游戏进程，多半是外部工具在提取票据。
            // 这类调用必须拿到 Steam 原生签发的票，伪造票会把它污染成假的。
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} external caller, keep native ticket", appId);
            return;
        }
        if (!AppTicket::GetAppOwnershipTicket(appId, ticket, ticketSource)) return;

        if (ticket.data.size() > static_cast<size_t>(req.cbMaxTicket())) {
            LOG_IPC_WARN("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} ticket too large ({} bytes) for buffer ({} bytes)",
                         appId, ticket.data.size(), req.cbMaxTicket());
            return;
        }

        GetAppOwnershipTicketExtendedDataResp resp{pWrite, static_cast<size_t>(req.cbMaxTicket())};
        if (!resp.ok()) return;

        resp.set_returnValue(ticket.totalSize);
        if (!resp.set_pTicket(ticket.data)) return;
        resp.set_piAppId(ticket.appIdOffset);
        resp.set_piSteamId(ticket.steamIdOffset);
        resp.set_piSignature(ticket.signatureOffset);
        resp.set_pcbSignature(ticket.signatureSize);

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} {}",
                        appId,resp.DebugString());
    }

    // [Post-Handler]: IClientUser::RequestEncryptedAppTicket
    // Reads the hAsyncCall steamclient already wrote into the response,
    // so we know which AppId to mint an eticket for in GetAPICallResult.
    void HandlerPost_IClientUser_RequestEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        RequestEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        AppId_t appId = Hooks_Misc::ResolveAppId();
        std::vector<uint8_t> ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        if (ticket.empty()) {
            LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }

        const SteamAPICall_t hAsyncCall = resp.returnValue();
        PendingAPICalls::RecordEncryptedTicket(hAsyncCall, appId);
        LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} hAsyncCall=0x{:X} - recorded",
                      appId, hAsyncCall);
    }

    // Steam 原生签发的加密票，为空表示这次没有。票里带着 D 加密真正需要的
    // 授权信息，正版账号能拿到，纯假入库账号拿不到，所以必须趁正版账号运行时
    // 抄一份进凭据库，切号后才有得用。
    std::vector<uint8_t> TakeNativeEncryptedTicket(CUtlBuffer* pWrite)
    {
        if (!pWrite) return {};

        GetEncryptedAppTicketResp native{pWrite};
        if (!native.ok() || !native.returnValue()) return {};

        const uint32_t size = native.pcbTicket();
        if (size == 0 || size > 4096) return {};

        const std::span<const uint8> raw = native.pTicket();
        if (raw.size() < size) return {};

        return std::vector<uint8_t>(raw.data(), raw.data() + size);
    }

    // [Post-Handler]: IClientUser::GetEncryptedAppTicket
    void HandlerPost_IClientUser_GetEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();

        // Steam 自己给出票了，说明当前账号本来就有这个游戏的许可，响应里已经是
        // 可用的票，原样放行；同时抄一份进凭据库供切号使用。
        // 不要拿凭据库里的旧票替换它，那可能来自别的账号，和本次会话对不上。
        const std::vector<uint8_t> native = TakeNativeEncryptedTicket(pWrite);
        if (!native.empty()) {
            if (AppTicket::WriteEncryptedTicket(appId, native)) {
                LOG_IPC_INFO("GetEncryptedAppTicket: AppId={} stored native eticket ({} bytes)",
                             appId, native.size());
            }
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} native ticket present, keep it", appId);
            return;
        }

        std::vector<uint8_t> ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        if (ticket.empty()) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }

        uint32 ticketSize = static_cast<uint32>(ticket.size());
        uint32 newCapacity = pWrite->Capacity() + ticketSize;
        if (!Hooks_Misc::EnsureBufferCapacity(pWrite, newCapacity,true)) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - failed to ensure buffer size", appId);
            return;
        }

        GetEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        resp.set_returnValue(true);
        resp.set_pcbTicket(ticketSize);
        if (!resp.set_pTicket(ticket)) return;

        LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} {}", appId, resp.DebugString());
    }


    // [Post-Handler]: IClientUser::GetAuthSessionTicket
    // 联机认证拿票。正版账号由 Steam 自己签，假入库账号没有许可签不出来，
    // 所以这里从外部文件读一张预先提取好的票顶上去。
    // 票是别人账号签发的，能不能用取决于游戏服务端怎么校验，先只做最小验证。
    void HandlerPost_IClientUser_GetAuthSessionTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();
        if (appId == k_uAppIdInvalid) return;

        // 只在假入库的游戏上动。账号本来就有许可时 Steam 自己签得出来，
        // 替换成别人的票反而会因为身份对不上被服务端拒绝。
        if (LuaConfig::HasDepot(appId, false) == false) {
            LOG_IPC_TRACE("IClientUser::GetAuthSessionTicket: AppId={} not fake-licensed, skip", appId);
            return;
        }

        const std::vector<uint8_t> ticket = AppTicket::GetAuthSessionTicketFromFile(appId);
        if (ticket.empty()) {
            LOG_IPC_DEBUG("IClientUser::GetAuthSessionTicket: AppId={} no ticket file, keep native", appId);
            return;
        }

        GetAuthSessionTicketResp resp{pWrite};
        if (!resp.ok()) return;

        // 票太长放不下就先扩缓冲，和别的票据接口一个路数
        const uint32 ticketSize = static_cast<uint32>(ticket.size());
        const uint32 newCapacity = pWrite->Capacity() + ticketSize;
        if (!Hooks_Misc::EnsureBufferCapacity(pWrite, newCapacity, true)) {
            LOG_IPC_DEBUG("IClientUser::GetAuthSessionTicket: AppId={} failed to grow buffer", appId);
            return;
        }

        GetAuthSessionTicketResp out{pWrite};
        if (!out.ok()) return;

        out.set_returnValue(1);
        out.set_pcbTicket(ticketSize);
        if (!out.set_pTicket(ticket)) return;

        LOG_IPC_INFO("IClientUser::GetAuthSessionTicket: AppId={} served ticket from file ({} bytes)",
                     appId, ticketSize);
    }


    // [Post-Handler]: IClientUser::GetAuthTicketForWebApi
    // 游戏要一张 Web API 会话票。假入库账号自己签不出来，这里先回一个我们自己
    // 分配的句柄，把 appid 记下来，等游戏来 pump 回调时再把票本体塞过去。
    // 响应体只有 4 字节句柄——票不走这条同步回复，反汇编确认过。
    void HandlerPost_IClientUser_GetAuthTicketForWebApi(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();
        if (appId == k_uAppIdInvalid) return;

        if (LuaConfig::HasDepot(appId, false) == false) {
            LOG_IPC_TRACE("IClientUser::GetAuthTicketForWebApi: AppId={} not fake-licensed, keep native", appId);
            return;
        }

        if (AppTicket::GetAuthSessionTicketFromFile(appId).empty()) {
            LOG_IPC_DEBUG("IClientUser::GetAuthTicketForWebApi: AppId={} no ticket file, keep native", appId);
            return;
        }

        GetAuthTicketForWebApiResp resp{pWrite};
        if (!resp.ok()) return;

        // Steam 对没有许可的账号回句柄 0，等于什么都没给。这时候换一个
        // 我们自己编的非零句柄写回去，游戏会拿它去 pump 回调，
        // 那条回调由我们直接作答，不经过 Steam。
        uint32 handle = resp.returnValue();
        if (handle == 0) {
            handle = kSyntheticWebApiHandleBase + appId;
            resp.set_returnValue(handle);
            LOG_IPC_INFO("IClientUser::GetAuthTicketForWebApi: AppId={} patched null handle -> 0x{:X}",
                         appId, handle);
        } else {
            LOG_IPC_INFO("IClientUser::GetAuthTicketForWebApi: AppId={} native handle=0x{:X}", appId, handle);
        }
        PendingAPICalls::RecordWebApiTicket(handle, appId);

        // 合成句柄等不到 Steam 主动派发回调，票在这里直接推进它自己的管道。
        // 引擎指针用 SendCallbackToPipe 里观察到的那个，不能自己猜。
        const auto ticket = AppTicket::GetAuthSessionTicketFromFile(appId);
        if (ticket.empty() || !pipe) return;

        GetTicketForWebApiResponse_t callback{};
        callback.m_hAuthTicket = handle;
        callback.m_eResult = k_EResultOK;
        callback.m_cubTicket = static_cast<int>(ticket.size());
        memcpy(callback.m_rgubTicket, ticket.data(),
               std::min<size_t>(ticket.size(), sizeof(callback.m_rgubTicket)));

        if (Hooks_CallBack::PushCallback(pipe->m_hSteamPipe,
                                         GetTicketForWebApiResponse_t::k_iCallback,
                                         &callback, sizeof(callback))) {
            LOG_IPC_INFO("IClientUser::GetAuthTicketForWebApi: AppId={} pushed {} bytes",
                         appId, ticket.size());
        }
    }

} // namespace

namespace Hooks_IPC_ISteamUser {
    void Register() {
        IPCHandlerEntry UserEntries[] = {
            ADD_IPC_POST_HANDLER(IClientUser, GetSteamID),
            ADD_IPC_POST_HANDLER(IClientUser, GetAppOwnershipTicketExtendedData),
            ADD_IPC_POST_HANDLER(IClientUser, RequestEncryptedAppTicket),
            ADD_IPC_POST_HANDLER(IClientUser, GetEncryptedAppTicket),
            ADD_IPC_POST_HANDLER(IClientUser, GetAuthSessionTicket),
            ADD_IPC_POST_HANDLER(IClientUser, GetAuthTicketForWebApi),
        };
        Hooks_IPC::RegisterHandlers(UserEntries);
    }
}
