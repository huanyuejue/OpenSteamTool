#pragma once

#include "Steam/Types.h"
#include "OSTPlatform/include/Process.h"

#include <array>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace ProcessInspector {

    inline constexpr std::array<std::string_view, 6> kSteamProcessNames = {
        "steam.exe",
        "steamwebhelper.exe",
        "steamservice.exe",
        "steamerrorreporter.exe",
        "gameoverlayui.exe",
        "gameoverlayui64.exe",
    };

    struct ProcessEnvironment {
        std::optional<AppId_t> steamOverlayGameIdAppId;
        std::optional<AppId_t> steamGameIdAppId;
        std::optional<AppId_t> steamAppId;

        AppId_t ResolveAppId() const {
            if (steamOverlayGameIdAppId) return *steamOverlayGameIdAppId;
            if (steamGameIdAppId) return *steamGameIdAppId;
            return steamAppId.value_or(k_uAppIdInvalid);
        }

        bool HasSteamAppEnvironment() const {
            return steamAppId || steamGameIdAppId || steamOverlayGameIdAppId;
        }

        std::string DebugString() const {
            return std::format(
                "SteamAppId={} SteamGameId={} SteamOverlayGameId={} resolvedAppId={}",
                steamAppId.value_or(k_uAppIdInvalid),
                steamGameIdAppId.value_or(k_uAppIdInvalid),
                steamOverlayGameIdAppId.value_or(k_uAppIdInvalid),
                ResolveAppId());
        }
    };

    struct ProcessSnapshot {
        PID_t pid = 0;
        uint64 creationTime = 0;
        std::string imagePath;
        std::string imageName;
        bool steamClientProcess = false;
        bool likelyGameProcess = false;
        // 可执行文件是否落在 Steam 库目录下（库根/steamapps/common/游戏/...）。
        // 外部工具为了调 steamclient 也会设 SteamAppId 之类的变量，光看环境
        // 分不出它和真游戏；路径这一条它们满足不了。
        bool inSteamLibrary = false;
        ProcessEnvironment environment;

        AppId_t ResolveAppId() const {
            return environment.ResolveAppId();
        }

        std::string DebugString() const {
            return std::format(
                "pid={} creation={} image={} steamClientProcess={} likelyGameProcess={} inSteamLibrary={} env=[{}]",
                pid,
                std::format("{} filetime={}",OSTPlatform::Process::FormatCreationTime(creationTime),creationTime),
                imageName.empty() ? "-" : imageName,
                steamClientProcess,
                likelyGameProcess,
                inSteamLibrary,
                environment.DebugString());
        }
    };

    std::optional<uint64> GetProcessCreationTime(PID_t pid);
    bool IsSteamProcessName(std::string_view name);
    ProcessEnvironment ReadSteamEnvironment(PID_t pid);
    ProcessSnapshot InspectProcess(PID_t pid);

} // namespace ProcessInspector
