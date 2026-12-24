#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"

#include "Hook/Hooks_Decryption.h"
#include "Pipe/Features/DenuvoAuth/ProtectionScan.h"
#include "Utils/Logging/Log.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Config/LuaConfig.h"
#include "OSTPlatform/include/SteamCredentialStore.h"

#include <cstring>
#include <cwctype>
#include <optional>
#include <vector>
#include <string_view>
#include <unordered_map>

namespace PipeManager::DenuvoAuth {
namespace {

    constexpr uint32 kEndDenuvoVerificationHandshake = 2;

    enum class Stage {
        None,
        Authorizing,
        EndAuthorization,
    };

    const char* ToString(Stage stage) {
        switch (stage) {
        case Stage::None:             return "None";
        case Stage::Authorizing:      return "Authorizing";
        case Stage::EndAuthorization: return "EndAuthorization";
        }
        return "?";
    }

    bool EqualsUniverseName(std::wstring_view lhs, std::wstring_view rhs) {
        if (lhs.size() != rhs.size()) return false;

        for (size_t i = 0; i < lhs.size(); ++i) {
            if (std::towlower(lhs[i]) != std::towlower(rhs[i])) return false;
        }

        return true;
    }

    EUniverse ParseUniverse(std::wstring_view universe) {
        if (EqualsUniverseName(universe, L"Public")) return k_EUniversePublic;
        if (EqualsUniverseName(universe, L"Beta")) return k_EUniverseBeta;
        if (EqualsUniverseName(universe, L"Internal")) return k_EUniverseInternal;
        if (EqualsUniverseName(universe, L"Dev")) return k_EUniverseDev;
        return k_EUniverseInvalid;
    }

    std::optional<uint64> GetCurrentSteamIdForDenuvoAuth() {
        uint32 accountId = 0;
        std::wstring universeName;
        const auto status = OSTPlatform::SteamCredentialStore::GetActiveUser(accountId, universeName);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_PIPE_WARN("DenuvoAuth: active Steam user unavailable ({})",
                           OSTPlatform::SteamCredentialStore::ToString(status));
            return std::nullopt;
        }

        const EUniverse universe = ParseUniverse(universeName);
        if (universe == k_EUniverseInvalid) {
            LOG_PIPE_WARN("DenuvoAuth: active Steam user has unsupported universe");
            return std::nullopt;
        }

        CSteamID steamId;
        steamId.Set(accountId, universe, k_EAccountTypeIndividual);
        return steamId.ConvertToUint64();
    }

    struct ProcessAuth {
        bool scanned = false;
        bool denuvo = false;
        Stage stage = Stage::None;
        uint32 pid = 0;
        uint32 handshakeCount = 0;

        std::optional<PipeKey> authorizationPipe;
        AppId_t authorizedAppId = k_uAppIdInvalid;

        std::string DebugString() const {
            return std::format("denuvo={} stage={} handshakeCount={} auth_appid={} pid={}",
                               denuvo, ToString(stage), handshakeCount, authorizedAppId, pid);
        }

        void OnHandshake(const PipeContext& ctx, const PipeKey& pipeKey) {
            ++handshakeCount;

            if (!denuvo) {
                stage = Stage::None;
                return;
            }

            if (!authorizationPipe.has_value()) {
                authorizationPipe = pipeKey;
                authorizedAppId = ctx.appId;
                pid = ctx.process.pid;
                stage = Stage::Authorizing;
                LOG_PIPE_INFO("DenuvoAuth: authorization pipe selected {}", this->DebugString());
            }

            if (stage == Stage::Authorizing &&
                handshakeCount >= kEndDenuvoVerificationHandshake) {
                stage = Stage::EndAuthorization;
                LOG_PIPE_INFO("DenuvoAuth: authorization window ended {}", this->DebugString());
                // 配置里有这个 app 就把这次验证用的票整套存下来。
                // 只存身份不够：切号之后本地没有这个游戏的票，D 加密要验票时
                // 无票可用；而分开存的票和身份还可能来自不同账号，交叉校验直接失败。
                if (LuaConfig::HasDepot(authorizedAppId)) {
                    PersistAuthorization(authorizedAppId);
                }
            }
        }

        bool CanUseAuthorizedIdentity(const PipeKey& key) const {
            return denuvo && stage == Stage::Authorizing && authorizationPipe == key;
        }

        // 把这次验证用到的票和身份整套存进凭据库，供切号后直接使用。
        // 票从 Steam 手上现取；身份则用本次实际用于伪装的授权 SteamID，
        // 不能直接沿用 Steam 缓存票里的 SID，那可能是当前登录账号的。
        void PersistAuthorization(AppId_t appId) const {
            if (appId == k_uAppIdInvalid) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped without auth app");
                return;
            }

            // 两张票都取 Steam 这次实际用的那份，不能用凭据库里的旧值：
            // 那里可能躺着别的账号留下的遗迹，再存一遍等于把过期数据固化下去。
            // 加密票由 GetEncryptedAppTicket 的原生路径抄进凭据库，这里读回来的
            // 就是本次会话刚签的那张。
            std::vector<uint8_t> appTicket = Hooks_Decryption::GetCacheAppOwnershipTicket(appId);
            const std::vector<uint8_t> eTicket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);

            // 所有权票必须够长才能读出身份，否则存下来的票和身份对不上，
            // 下次切号反而会被带偏，这种情况宁可不写。
            if (appTicket.size() < AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket too short appid={} size={}",
                              appId, appTicket.size());
                return;
            }

            uint64_t steamId = 0;
            memcpy(&steamId, appTicket.data() + AppTicket::kAppTicketSteamIdOffset, sizeof(steamId));
            if (steamId == 0) {
                LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket has no owner appid={}", appId);
                return;
            }

            // 游戏取票时 hook 会把返回 buffer 里的 SID 改成 GetSpoofSteamID 的
            // 授权身份，ConfigStore 里的原始票并没有被改写。落盘前按同一规则
            // 改写，否则下次启动会把这个当前登录账号的 SID 当成授权身份。
            const uint64_t authorizedSteamId = AppTicket::GetSpoofSteamID(appId);
            if (authorizedSteamId != 0 && authorizedSteamId != steamId) {
                LOG_PIPE_INFO("DenuvoAuth: persist normalized appticket sid {} -> {} appid={}",
                              steamId, authorizedSteamId, appId);
                memcpy(appTicket.data() + AppTicket::kAppTicketSteamIdOffset,
                       &authorizedSteamId, sizeof(authorizedSteamId));
                steamId = authorizedSteamId;
            }

            // 三样各自独立写入，失败的那项只影响下次切号能不能用，不会破坏现有数据。
            // 全部成功才算完整存好，否则留下一条告警便于定位。
            const bool appOk = AppTicket::WriteAppOwnershipTicket(appId, appTicket);
            const bool idOk = AppTicket::WriteSteamID(appId, steamId);
            const bool eOk = !eTicket.empty() && AppTicket::WriteEncryptedTicket(appId, eTicket);

            LOG_PIPE_INFO("DenuvoAuth: persisted authorization appid={} steamid={} appticket={}({}) "
                          "eticket={}({})",
                          appId, steamId, appTicket.size(), appOk, eTicket.size(), eOk);
            if (!appOk || !idOk || !eOk) {
                LOG_PIPE_WARN("DenuvoAuth: persist incomplete appid={} app={} e={} id={}",
                              appId, appOk, eOk, idOk);
            }
        }

    };

    // All access runs on the single Steam IPC thread, so these need no lock.
    std::unordered_map<ProcessKey, ProcessAuth, ProcessKeyHash> g_processAuth;
    std::unordered_map<PipeKey, ProcessKey, PipeKeyHash> g_pipeProcess;
    // 这条管道背后的进程是不是装在该 Steam 库里的真游戏。
    // 外部工具也会设 SteamAppId 环境变量，单看环境分不出来，要靠路径。
    std::unordered_map<PipeKey, bool, PipeKeyHash> g_gamePipes;

    ProcessAuth* FindAuthForPipe(const PipeKey& pipeKey) {
        const auto pipeIt = g_pipeProcess.find(pipeKey);
        if (pipeIt == g_pipeProcess.end()) return nullptr;

        const auto authIt = g_processAuth.find(pipeIt->second);
        return authIt == g_processAuth.end() ? nullptr : &authIt->second;
    }

    void EnsureScanned(ProcessAuth& auth, const ProcessKey& process, AppId_t appId) {
        // 手动指定每次都看：lua 是热重载的，游戏跑起来之后再补配置也要能生效，
        // 不能因为首次扫描结果已缓存就永久忽略。只升不降，避免识别结果来回翻。
        if (LuaConfig::IsForcedDenuvo(appId)) {
            if (!auth.denuvo) {
                auth.denuvo = true;
                LOG_PIPE_INFO("DenuvoAuth: appid={} forced denuvo by lua, protection scan skipped", appId);
            }
            return;
        }

        if (auth.scanned) {
            LOG_PIPE_TRACE("DenuvoAuth: reusing cached protection result {} denuvo={}",
                           process.DebugString(), auth.denuvo);
            return;
        }

        auth.scanned = true;
        auth.denuvo = ScanProtection(process.pid).denuvoDetected;
        if (!auth.denuvo) auth.stage = Stage::None;
    }

} // namespace

void Apply(const PipeContext& ctx) {
    if (!ctx.gameProcess || !ctx.trackedApp) return;

    const PipeKey pipeKey = MakePipeKey(ctx.pipe);
    if (!pipeKey.IsValid()) return;

    ProcessAuth& auth = g_processAuth[ctx.process];
    g_pipeProcess[pipeKey] = ctx.process;
    g_gamePipes[pipeKey] = ctx.inSteamLibrary;

    EnsureScanned(auth, ctx.process, ctx.appId);
    auth.OnHandshake(ctx, pipeKey);
}

bool IsGamePipe(const CPipeClient* pipe) {
    if (!pipe) return false;

    const PipeKey pipeKey = MakePipeKey(pipe);
    if (!pipeKey.IsValid()) return false;

    const auto it = g_gamePipes.find(pipeKey);
    return it != g_gamePipes.end() && it->second;
}

bool IsAuthorizedPipe(const CPipeClient* pipe) {
    if (!pipe) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window: null pipe");
        return false;
    }

    const PipeKey pipeKey = MakePipeKey(pipe);
    const ProcessAuth* auth = FindAuthForPipe(pipeKey);
    if (!auth) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not tracked by DenuvoAuth {}", pipeKey.DebugString());
        return false;
    }

    if (!auth->CanUseAuthorizedIdentity(pipeKey)) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
        return false;
    }
    LOG_PIPE_INFO("DenuvoAuth: pipe in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
    return true;
}

} // namespace PipeManager::DenuvoAuth
