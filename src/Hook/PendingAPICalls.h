#pragma once

#include "Steam/Types.h"

#include <optional>

namespace PendingAPICalls {

    void RecordEncryptedTicket(SteamAPICall_t call, AppId_t appID);
    std::optional<AppId_t> TakeEncryptedTicket(SteamAPICall_t call);

    // GetAuthTicketForWebApi 是异步的：IPC 只回一个句柄，票本体要等游戏
    // 来 pump 回调时才给。这里记下句柄对应的 appid，回调阶段才知道发谁的票。
    void RecordWebApiTicket(uint32 hAuthTicket, AppId_t appID);
    std::optional<AppId_t> TakeWebApiTicket(uint32 hAuthTicket);

    // 最近一次发出去的 WebApi 票句柄。回调响应里要原样带回去，游戏才认。
    uint32 LastWebApiHandle();

} // namespace PendingAPICalls
