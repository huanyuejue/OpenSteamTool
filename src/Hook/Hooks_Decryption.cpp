#include "Hooks_Decryption.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Config/LuaConfig.h"
#include <string>

namespace {

    void* g_pConfigStoreLocal = nullptr;

    HOOK_FUNC(ConfigStoreGetBinary, int32, void* pObject, EConfigStore eConfigStore, const char* KeyName, char* Key, uint32 KeySize) {
        if (eConfigStore == k_EConfigStoreUserLocal && pObject && !g_pConfigStoreLocal) {
            g_pConfigStoreLocal = pObject;
            LOG_DECRYPTIONKEY_DEBUG("ConfigStoreGetBinary: captured local ConfigStore at {}", g_pConfigStoreLocal);

        }
        std::string name(KeyName);
        LOG_DECRYPTIONKEY_DEBUG("ConfigStore::GetBinary called for pObject={}, eConfigStore={}, KeyName='{}'", 
                                    pObject, static_cast<uint32>(eConfigStore), name);

        // 票据读取。带壳的游戏启动时会在这里取所有权票据，拿不到就过不了壳的校验。
        // 假入库的游戏本地没有票，用一张真实票据改出目标 appid 补上，
        // 签名段保持原样，壳按老版本的解析方式能对得上。
        if (name.rfind("apptickets\\", 0) == 0) {
            int32 got = oConfigStoreGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
            AppId_t ticketAppId = 0;
            try {
                ticketAppId = static_cast<AppId_t>(std::stoul(name.substr(11)));
            } catch (...) {
                return got;
            }
            // 把票的关键字段打出来：身份、签名偏移、总长。排查票据类问题时
            // 光看长度分不出是哪一张，身份才是唯一能对上的线索。
            if (got > 0 && Key && KeySize >= static_cast<uint32>(got) &&
                static_cast<uint32>(got) >= AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                uint64_t loggedSid = 0;
                memcpy(&loggedSid, Key + AppTicket::kAppTicketSteamIdOffset, sizeof(loggedSid));
                LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': ret={} sid={} (account {})",
                                       name, got, loggedSid,
                                       static_cast<uint32_t>(loggedSid & 0xFFFFFFFFull));
            } else {
                LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': ret={}", name, got);
            }

            // Steam 手里这张票可能属于另一个账号（正版号跑过之后留下的），
            // 而 D 加密会拿票里的身份和当前会话账号比对，不一致就直接拒绝。
            // 切号时靠注册表里记的身份运行，所以把票里的身份也改成同一个，
            // 两边对得上才能过票主校验。
            if (got > 0 && Key && KeySize >= static_cast<uint32>(got) &&
                static_cast<uint32>(got) >= AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                uint64_t ticketSid = 0;
                memcpy(&ticketSid, Key + AppTicket::kAppTicketSteamIdOffset, sizeof(ticketSid));
                const uint64_t wantedSid = AppTicket::GetSpoofSteamID(ticketAppId);
                if (ticketSid != 0 && wantedSid != 0 && ticketSid != wantedSid) {
                    memcpy(Key + AppTicket::kAppTicketSteamIdOffset, &wantedSid, sizeof(wantedSid));
                    LOG_DECRYPTIONKEY_INFO("ConfigStore appticket '{}': rewritten sid {} -> {}",
                                           name, ticketSid, wantedSid);
                }
            }

            if (got <= 0 && ticketAppId != 0 && Key && KeySize != 0 &&
                LuaConfig::HasDepot(ticketAppId, false)) {
                AppTicket::AppOwnershipTicket forged{};
                if (AppTicket::GetAppOwnershipTicket(ticketAppId, forged,
                        AppTicket::AppTicketSource::ForgeOnly)
                    && !forged.data.empty()
                    && forged.data.size() <= KeySize) {
                    // 顺带把主数据区里的 appid 也改成目标值。插入法只在签名前
                    // 多塞了一份，按常规偏移读到的还是 donor 的值，两边对不上。
                    if (forged.data.size() > AppTicket::kAppTicketAppIdOffset + sizeof(AppId_t)) {
                        memcpy(forged.data.data() + AppTicket::kAppTicketAppIdOffset,
                               &ticketAppId, sizeof(AppId_t));
                    }
                    memcpy(Key, forged.data.data(), forged.data.size());
                    LOG_DECRYPTIONKEY_DEBUG("ConfigStore appticket '{}': provided forged ticket ({} bytes)",
                                            name, forged.data.size());
                    return static_cast<int32>(forged.data.size());
                }
                LOG_DECRYPTIONKEY_WARN("ConfigStore appticket '{}': no donor ticket available to forge", name);
            }
            return got;
        }

        // Expected shape: ".../<DepotId>\DecryptionKey"
        if (size_t last = name.find("\\DecryptionKey"); last != std::string::npos) {
            if (size_t start = name.find_last_of("\\", last - 1); start != std::string::npos) {
                AppId_t depotId = std::stoul(name.substr(start + 1, last - start - 1));
                if (const auto& key = LuaConfig::GetDecryptionKey(depotId); !key.empty()) {
                    if (KeySize >= key.size()) {
                        LOG_DECRYPTIONKEY_INFO("Providing decryption key for depot {}: {}", depotId,
                                               spdlog::to_hex(key.data(), key.data() + key.size()));
                        memcpy(Key, key.data(), key.size());
                        return static_cast<int32>(key.size());
                    }
                    LOG_DECRYPTIONKEY_WARN("Decryption key for depot {} is too large ({} bytes) for buffer ({} bytes)",
                                            depotId, key.size(), KeySize);
                }
            }
        }
        return oConfigStoreGetBinary(pObject, eConfigStore, KeyName, Key, KeySize);
    }

    std::vector<uint8_t> ReadConfigStoreLocalBinary(const std::string& keyName) {
        if (!g_pConfigStoreLocal || !oConfigStoreGetBinary) {
            LOG_DECRYPTIONKEY_WARN("GetConfigStoreLocalBinary: ConfigStoreGetBinary not ready, cannot get binary value");
            return {};
        }

        std::vector<uint8_t> value(1024);
        int32 result = oConfigStoreGetBinary(g_pConfigStoreLocal, k_EConfigStoreUserLocal,
                                             keyName.c_str(),
                                             reinterpret_cast<char*>(value.data()),
                                             static_cast<uint32>(value.size()));
        if (result <= 0) {
            LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: failed to read KeyName='{}'", keyName);
            return {};
        }

        value.resize(result);
        LOG_DECRYPTIONKEY_DEBUG("GetConfigStoreLocalBinary: got value for KeyName='{}' ({} bytes)",
                                keyName, value.size());
        return value;
    }
}

namespace Hooks_Decryption {
    void Install() {
        HOOK_BEGIN();
        INSTALL_HOOK_C(ConfigStoreGetBinary);
        HOOK_END();
    }

    void Uninstall() {
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(ConfigStoreGetBinary);
        UNHOOK_END();
    }

    std::vector<uint8_t> GetCacheAppOwnershipTicket(AppId_t appId) {
        std::vector<uint8_t> ticket = ReadConfigStoreLocalBinary(std::format("apptickets\\{}", appId));
        if (ticket.empty()) {
            LOG_DECRYPTIONKEY_DEBUG("no cached ticket for AppId {}", appId);
            return ticket;
        }
        LOG_DECRYPTIONKEY_DEBUG("got cached ticket for AppId {} ({} bytes)", appId, ticket.size());
        return ticket;
    }
}
