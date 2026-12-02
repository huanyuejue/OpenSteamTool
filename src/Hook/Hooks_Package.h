#pragma once

#include "dllmain.h"

namespace Hooks_Package {
    // LoadPackage + CheckAppOwnership — patches the package store so that
    // user-supplied depots appear owned and accessible.
    void Install();
    void Uninstall();

    // Mark package 0 as changed and trigger CClientAppManager_ProcessPendingLicenseUpdates.
    void NotifyLicenseChanged();

    // 回退场景自举：Steam 在 hook 生效前已查完 ownership，之后不再主动重查。
    // 下一次 CheckAppOwnership 调用时用已就位的 CUser 强制刷一次 license，
    // 只生效一次，避免循环。正常路径（自然查询不断）不受影响。
    void RequestRequeryOnce();

    // 当前登录账号本来就有这个游戏的许可（自己买的或家庭共享借来的）。
    // 取的是假许可注入之前 Steam 算出的原生结果，不受后续篡改和注册表残留影响。
    bool HadNativeLicense(AppId_t appId);

}
