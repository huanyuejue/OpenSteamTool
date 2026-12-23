#include "Hooks_Package.h"
#include "HookMacros.h"
#include "Hooks_SteamUI.h"
#include "dllmain.h"
#include "Utils/HookSupport/VehCommon.h"
#include "Utils/SteamMetadata/SteamDiagnostics.h"
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <windows.h>

namespace {
    RESOLVE_FUNC(CUtlMemoryGrow,               void*, CUtlVector<AppId_t>*, int);
    RESOLVE_FUNC(MarkLicenseAsChanged,         int64, void*, uint32, bool);
    RESOLVE_FUNC(ProcessPendingLicenseUpdates, bool,  void*);

    CAPTURE_THIS_FUNC(GetPackageInfo, PackageInfo*,g_pCPackageInfo,void* pThis, uint32 packageId, uint64 accessToken);
    
    void* g_pCUser = nullptr;
    PackageInfo* g_pInjectedPackageInfo = nullptr;

    // 首次见到某个 App 时，在下面改写 pOwn 之前记下 Steam 自己给出的许可状态。
    // 只看真正的许可位，不能看 SteamId32：日志里出现过 ownsLicense=false 却
    // SteamId32 非零的条目，身份字段非零不代表当前账号拥有这个游戏。
    // 这类游戏本次运行走原生路径，身份不能被票据里的旧值带偏。
    std::unordered_map<AppId_t, bool> g_nativeLicensed;
    std::mutex g_nativeLicensedMutex;

    bool  g_licenseInitialized = false;
    bool  g_licenseRefreshPending = false;
    // 回退自举一次性标志：看门狗线程置位，Steam IPC 线程消费（原子，跨线程）。
    std::atomic<bool> g_forceRequeryOnce{false};
    // 注入熔断：异常触发即永久停注本会话（游戏顶多不解锁，Steam 活着）。
    std::atomic<bool> g_injectDisabled{false};
    static DWORD g_injectExCode = 0;
    static void* g_injectExAddr = nullptr;

    static LONG WINAPI InjectionFilter(EXCEPTION_POINTERS* ep) {
        g_injectExCode = ep->ExceptionRecord->ExceptionCode;
        g_injectExAddr = ep->ExceptionRecord->ExceptionAddress;
        return EXCEPTION_EXECUTE_HANDLER;
    }

    constexpr PackageId_t kInjectedPackageId = 0;
    constexpr uint64_t kInjectedPkgAccessToken = 10660652434190618804ull;

    bool MarkLicenseAsChangedAndProcessUpdates() {
        if (!g_pCUser || !oMarkLicenseAsChanged || !oProcessPendingLicenseUpdates) {
            LOG_PACKAGE_WARN("MarkLicenseAsChangedAndProcessUpdates: dependencies not ready, skipping");
            return false;
        }
        oMarkLicenseAsChanged(g_pCUser, kInjectedPackageId, true);
        oProcessPendingLicenseUpdates(g_pCUser);
        LOG_PACKAGE_DEBUG("MarkLicenseAsChangedAndProcessUpdates: marked package {} as changed and processed updates", kInjectedPackageId);
        return true;
    }

    void TryProcessPendingLicenseRefresh() {
        if (!g_licenseRefreshPending)
            return;
        if (MarkLicenseAsChangedAndProcessUpdates())
            g_licenseRefreshPending = false;
    }

    bool CUtlMemoryGrowWrap(CUtlVector<AppId_t>* pVec, int grow_size) {
        if (!oCUtlMemoryGrow) {
            LOG_PACKAGE_WARN("CUtlMemoryGrow: oCUtlMemoryGrow not ready, cannot grow");
            return false;
        }
        return oCUtlMemoryGrow(pVec, grow_size);
    }

    bool InitFakeLicenseOnce(PackageInfo* pPkg) {
        // check package status before injecting
        if (pPkg->Status != EPackageStatus::Available) {
            LOG_PACKAGE_WARN("InitFakeLicenseOnce: package status is not Available ({}), skipping injection", static_cast<int>(pPkg->Status));
            return false;
        }

        // Inject all depots from config into the fake license. 
        std::vector<AppId_t> appIds = LuaConfig::GetAllDepotIds();
        if (!appIds.empty()) {
            uint32 oldSize = pPkg->AppIdVec.m_Size;
            uint32 numToAdd = static_cast<uint32>(appIds.size());
            LOG_PACKAGE_INFO("InitFakeLicense(PackageId={}): adding {} apps, oldSize={}", kInjectedPackageId, numToAdd, oldSize);
            // 容量门：新构建若改了 CUtlVector/PackageInfo 布局，按旧偏移读写就是堆破坏。
            // 写之前验两遍（grow 前后），离谱直接放弃注入并大声报错，绝不碰内存。
            // 上限按"正常包几百个"取极宽松值，只拦错乱值，不拦正常波动。
            constexpr uint32 kMaxSaneAppCount = 100000;
            const uint32 allocBefore = pPkg->AppIdVec.m_Memory.m_nAllocationCount;
            if (oldSize > allocBefore || numToAdd > kMaxSaneAppCount || allocBefore > kMaxSaneAppCount) {
                LOG_PACKAGE_ERROR("InitFakeLicense: implausible vector state (size={} alloc={} add={}), skipping injection (struct layout may have changed)",
                                  oldSize, allocBefore, numToAdd);
                return false;
            }
            if (!CUtlMemoryGrowWrap(&pPkg->AppIdVec, numToAdd)) {
                LOG_PACKAGE_WARN("InitFakeLicense(PackageId={}): failed to grow AppId vector", kInjectedPackageId);
                return false;
            }
            const uint32 allocAfter = pPkg->AppIdVec.m_Memory.m_nAllocationCount;
            if (allocAfter < oldSize + numToAdd || allocAfter > kMaxSaneAppCount) {
                LOG_PACKAGE_ERROR("InitFakeLicense: grow result implausible (size={} alloc={} add={}), skipping write (keeping original length)",
                                  oldSize, allocAfter, numToAdd);
                return false;
            }
            for (uint32 i = 0; i < numToAdd; i++)
                pPkg->AppIdVec.m_Memory.m_pMemory[oldSize + i] = appIds[i];
            // Grow 只扩容量不改长度，回写长度保证注入的 AppId 对按长度遍历的逻辑可见
            pPkg->AppIdVec.m_Size = oldSize + numToAdd;

            // 冷启动时库界面早就按「未拥有」画完了，注入完成不会让它自己重画，
            // 用户看到的就是还能购买。这里把这批 id 排进界面队列，由主线程
            // 的 RunFrame 逐个通知，省得靠切离线模式触发整库刷新。
            for (AppId_t id : appIds) {
                Hooks_SteamUI::QueueAddition(id);
            }
        }

        g_licenseInitialized = true;
        g_licenseRefreshPending = true;
        TryProcessPendingLicenseRefresh();
        return true;
    }

    bool TryInitFakeLicenseOnce() {
        if (g_licenseInitialized) return true;
        if(CAPTURE_READY(GetPackageInfo)){
            PackageInfo* pPkg = oGetPackageInfo(g_pCPackageInfo, kInjectedPackageId, kInjectedPkgAccessToken);
            if(!pPkg) {
                LOG_PACKAGE_WARN("TryInitFakeLicenseOnce: GetPackageInfo returned null for injected package");
                return false;
            }
            if(!g_pInjectedPackageInfo) g_pInjectedPackageInfo = pPkg;
            return InitFakeLicenseOnce(pPkg);
        }
        return false;
    }


    // 注入路径全兜底：布局漂移的新构建上，注入及后续处理任何异常都不能带走 Steam。
    // 崩一次就记码记地址、永久停注本会话（游戏顶多不解锁，Steam 活着 + 日志可查）。
} // namespace

namespace {

    static bool CheckAppOwnershipBody(void* pObj, AppId_t appId, AppOwnership* pOwn, bool result) {
        if (!g_pCUser) {
            g_pCUser = pObj;
            LOG_PACKAGE_DEBUG("CheckAppOwnership: captured CUser {}", g_pCUser);
        }

        // 记下 Steam 是不是真的给了这个 App 许可。不能只看 result：注入完成后
        // oCheckAppOwnership 也会对假入库返回 true，区分不出真假许可。
        // 可靠的信号是下面这些许可位；SteamId32 只是身份字段，不能说明拥有。
        {
            const bool known = pOwn &&
                (pOwn->bOwnsLicense || pOwn->bLicensePermanent ||
                 pOwn->bFamilyShared || pOwn->bBorrowed ||
                 pOwn->ExistInPackageNums > 0);
            std::lock_guard<std::mutex> lock(g_nativeLicensedMutex);
            const auto [it, inserted] = g_nativeLicensed.emplace(appId, known);
            if (inserted && known) {
                LOG_PACKAGE_INFO("NativeLicense: AppId={} native license (owns={} permanent={} shared={} borrowed={})",
                                 appId, pOwn->bOwnsLicense, pOwn->bLicensePermanent,
                                 pOwn->bFamilyShared, pOwn->bBorrowed);
            }
        }

        TryInitFakeLicenseOnce();

        // 自举刷新（只一次）：回退场景下这次调用大概率是第一次，
        // GetPackageInfo capture 还没就绪，注入做了一半。g_pCUser 本次已就位，
        // 强制刷一次 license，第二波查询到来时 capture 就绪，注入完成。
        // exchange 原子取反清零，不可能循环。
        if (!g_licenseInitialized && g_forceRequeryOnce.exchange(false)) {
            LOG_PACKAGE_INFO("CheckAppOwnership: priming license re-query after late hook install");
            MarkLicenseAsChangedAndProcessUpdates();
        }

        // 归属判定要用的源字段，只在判定不成立时打一条：
        // 这个函数每次刷新会被调几千次，无条件打会把日志淹掉。
        if (pOwn && !(pOwn->bOwnsLicense || pOwn->bLicensePermanent)) {
            LOG_PACKAGE_DEBUG("Ownership fields: AppId={} result={} existInPkg={} steamId32={} "
                              "familyShared={} borrowed={} ownsLicense={} licensePermanent={}",
                              appId, result, pOwn->ExistInPackageNums, pOwn->SteamId32,
                              pOwn->bFamilyShared, pOwn->bBorrowed,
                              pOwn->bOwnsLicense, pOwn->bLicensePermanent);
        }

        // 第二个参数传 true：已经标记为真拥有的 AppId 直接跳过，不再重复判定。
        if (pOwn && LuaConfig::HasDepot(appId, true)) {
            // 统一走假入库分支。这里必须把 PackageId 指到注入包并把借用标记清干净，
            // 不只是为了入库显示：Steam 看到「通过自己的包拿到许可」才会按正常流程
            // 走登录校验，游戏启动时也才会去问 GetSteamID。少了这一步，D 加密
            // 的游戏会在问身份之前就失败，伪装接不上。
            // 家庭库里也有的游戏因此不会占用出借方名额。借用相关的标记
            // 必须一并抹掉，否则 Steam 后续仍会按共享许可追踪这条 AppId，
            // 占用和到期收回照旧发生。
            pOwn->PackageId          = kInjectedPackageId;
            pOwn->ReleaseState       = EAppReleaseState::Released;
            pOwn->bOwnsLicense       = true;
            pOwn->bFreeLicense       = false;
            pOwn->bFamilyShared      = false;
            pOwn->bBorrowed          = false;
            pOwn->bLicenseLocked     = false;
            pOwn->bLicensePending    = false;
            pOwn->bLicenseExpired    = false;
            pOwn->bGuestPass         = false;
            pOwn->bLicensePermanent  = true;
            return true;
        }

        return result;
    }

    // ── DepotLicenseGate ────────────────────────────────────────
    // Steam 判断某个用户对某个 depot 有没有许可。lua 里配过的 depot 直接放行，
    // 这样不需要 Steam 先把 depot 列表算出来，装包时也就不会有零 depot 的问题。
    // 地址由 steam-monitor 按当前 steamclient 的 sha 生成，跟着 pattern 一起下发。
    HOOK_FUNC(DepotLicenseGate, bool, void* pUser, AppId_t depotId, AppId_t appId) {
        if (depotId != 0 && LuaConfig::HasDepot(depotId, false)) {
            LOG_PACKAGE_DEBUG("DepotLicenseGate: granted depot {} for app {}",
                              depotId, appId);
            return true;
        }
        return oDepotLicenseGate(pUser, depotId, appId);
    }

    HOOK_FUNC(CheckAppOwnership, bool, void* pObj, AppId_t appId, AppOwnership* pOwn) {
        bool result = oCheckAppOwnership(pObj, appId, pOwn);
        // 熔断后直接返回原结果，不再碰任何内存。
        if (g_injectDisabled.load()) return result;
        // 本函数只有 POD 局部量、无 C++ 对象，__try 在此合法（/EHsc）。
        bool out = result;
        __try {
            out = CheckAppOwnershipBody(pObj, appId, pOwn, result);
        } __except (InjectionFilter(GetExceptionInformation())) {
            g_injectDisabled.store(true);
            LOG_PACKAGE_ERROR("CheckAppOwnership: license path crashed (code=0x{:X} addr={}), injection disabled for session",
                              g_injectExCode, g_injectExAddr);
            return result;
        }
        return out;
    }
}

namespace Hooks_Package {
    void Install() {
        RESOLVE_C(CUtlMemoryGrow);
        RESOLVE_C(MarkLicenseAsChanged);
        RESOLVE_C(ProcessPendingLicenseUpdates);

        ARM_CAPTURE_C(GetPackageInfo);

        HOOK_BEGIN();
        INSTALL_HOOK_C(CheckAppOwnership);
        INSTALL_HOOK_C(DepotLicenseGate);
        HOOK_END();
    }

    void Uninstall() {
        // 热重载后 hook 会重装，上一轮记下的原生许可要丢掉：
        // 新的一轮里注入可能已经完成，Steam 的判定结果和启动时不是一回事，
        // 留着旧值会让判定失真。
        {
            std::lock_guard<std::mutex> lock(g_nativeLicensedMutex);
            g_nativeLicensed.clear();
        }
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(CheckAppOwnership);
        UNINSTALL_HOOK_C(DepotLicenseGate);
        UNHOOK_END();
    }

    void RequestRequeryOnce() {
        g_forceRequeryOnce.store(true);
    }

    bool HadNativeLicense(AppId_t appId) {
        std::lock_guard<std::mutex> lock(g_nativeLicensedMutex);
        const auto it = g_nativeLicensed.find(appId);
        return it != g_nativeLicensed.end() && it->second;
    }

    void NotifyLicenseChanged() {
        // 熔断后热重载也不碰内存：直接返回，pending 队列留给下次（量极小，可忽略）。
        if (g_injectDisabled.load()) {
            LOG_PACKAGE_WARN("NotifyLicenseChanged: injection disabled after crash, skipping");
            return;
        }
        PackageInfo* pPkg = g_pInjectedPackageInfo;
        if (!pPkg) {
            LOG_PACKAGE_WARN("NotifyLicenseChanged: injected PackageInfo not ready, cannot notify");
            return;
        }

        // ── Remove depots that were unloaded ──
        std::vector<AppId_t> removals = LuaConfig::TakePendingRemovals();
        LOG_PACKAGE_DEBUG("NotifyLicenseChanged: processing {} removals", removals.size());
        uint32_t removedCount = 0;
        for (AppId_t id : removals) {
            if (pPkg->AppIdVec.FindAndFastRemove(id)) {
                ++removedCount;
                LOG_PACKAGE_DEBUG("NotifyLicenseChanged: removed AppId {}", id);
            }else {
                LOG_PACKAGE_WARN("NotifyLicenseChanged: AppId {} not found in package AppIdVec during removal", id);
            }
        }

        // ── Add depots that are newly loaded ──
        std::vector<AppId_t> additions = LuaConfig::TakePendingAdditions();
        std::unordered_set<AppId_t> addedIds;
        LOG_PACKAGE_DEBUG("NotifyLicenseChanged: processing {} additions", additions.size());
        if (!additions.empty()) {
            uint32_t oldSize = pPkg->AppIdVec.m_Size;
            if (CUtlMemoryGrowWrap(&pPkg->AppIdVec, additions.size())) {
                // An applied addition invalidates any UI removal that has not
                // reached the UI thread yet.
                for (AppId_t id : additions)
                    Hooks_SteamUI::CancelRemoval(id);

                for (size_t i = 0; i < additions.size(); ++i) {
                    pPkg->AppIdVec.m_Memory.m_pMemory[oldSize + i] = additions[i];
                    addedIds.insert(additions[i]);
                    LOG_PACKAGE_DEBUG("NotifyLicenseChanged: inserted AppId {} at [{}]", additions[i], oldSize + i);
                }
                // Grow 只扩容量不改长度，回写长度保证注入的 AppId 对按长度遍历的逻辑可见
                pPkg->AppIdVec.m_Size = oldSize + static_cast<uint32_t>(additions.size());
            }else {
                LOG_PACKAGE_WARN("NotifyLicenseChanged: failed to grow AppId vector for additions");
            }
        }

        if (addedIds.empty() && removedCount == 0) {
            LOG_PACKAGE_DEBUG("NotifyLicenseChanged: no changes");
            return;
        }

        // Mark package 0 as changed and trigger library refresh.
        if (!MarkLicenseAsChangedAndProcessUpdates()) {
            LOG_PACKAGE_WARN("NotifyLicenseChanged: failed to mark license as changed");
            return;
        }
        LOG_PACKAGE_INFO("NotifyLicenseChanged: {} added, {} removed", addedIds.size(), removedCount);

        // 新入库的 app 交给界面线程补进库。只改包的 AppIdVec 不够，Steam
        // 不会自己重新扫一遍列表，得在界面线程上主动通知一次。
        for (AppId_t id : addedIds) {
            Hooks_SteamUI::QueueAddition(id);
        }

        // Queue UI removals for the main-thread RunFrame hook to drain.
        // Never touch MarkAppChange from this (FileWatcher) thread.
        size_t queuedRemovalCount = 0;
        for (AppId_t id : removals) {
            // ParseFile unloads the old file before parsing the replacement.
            // Do not queue that transient removal when the id was added again.
            if (!addedIds.contains(id)) {
                Hooks_SteamUI::QueueRemoval(id);
                ++queuedRemovalCount;
            }
        }
        LOG_PACKAGE_DEBUG("NotifyLicenseChanged: queued {} UI removals, skipped {} transient removals",
                          queuedRemovalCount, removals.size() - queuedRemovalCount);
    }
}
