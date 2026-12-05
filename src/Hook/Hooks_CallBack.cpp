#include "Hooks_CallBack.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "Hooks_Misc.h"
#include "Steam/Callback.h"
#include "Utils/Logging/Log.h"

#include <atomic>
#include <cstring>
#include <mutex>

namespace {
    
    // SendCallbackToPipe 每次都是 Steam 自己调过来的，这时手里的 pSteamEngine
    // 才是真的引擎指针。缓存下来供需要主动推回调的地方复用，
    // 不要拿别的接口的 this 去猜。
    std::atomic<void*> g_realSteamEngine{nullptr};
    std::atomic<HSteamPipe> g_observedPipe{0};
    std::atomic<HSteamUser> g_observedUser{0};

    HOOK_FUNC(SendCallbackToPipe, bool, void* pSteamEngine, HSteamPipe hSteamPipe,
            HSteamUser iClientUser, int iCallback, void* pCallbackData, int cubCallbackData) {
        // ── Callback modifier dispatch ─────────────────────────────────────────
        // Intercept callbacks before they reach the pipe and modify data in-place.
        // To add a new callback: add an else-if branch here.
        
        if (pSteamEngine && g_realSteamEngine.load(std::memory_order_relaxed) == nullptr) {
            g_realSteamEngine.store(pSteamEngine, std::memory_order_relaxed);
        }
        // 记下 Steam 自己调用时的管道与用户句柄，主动推送时要照着用。
        if (hSteamPipe) {
            g_observedPipe.store(hSteamPipe, std::memory_order_relaxed);
            g_observedUser.store(iClientUser, std::memory_order_relaxed);
        }
        LOG_DEBUG("SendCallbackToPipe: engine={} pipe=0x{:08X} user={} callback={} size={}",
                  pSteamEngine, hSteamPipe, iClientUser, iCallback, cubCallbackData);
        return oSendCallbackToPipe(pSteamEngine, hSteamPipe, iClientUser,
                                    iCallback, pCallbackData, cubCallbackData);
    }
}

namespace Hooks_CallBack {
    void* CachedEngine()
    {
        // 优先用 Steam 自己调用时留下的那个；某些路径上它从不经过 SendCallbackToPipe，
        // 这时退回 GetAppIDForCurrentPipe 捕获的同一个引擎对象。
        void* engine = g_realSteamEngine.load(std::memory_order_relaxed);
        if (!engine) engine = Hooks_Misc::GetSteamEngine();
        return engine;
    }

    namespace {
        // 游戏拉回调走的是 Steam_BGetCallback（steam_api64 导入的导出函数），
        // 读的是 pipe 队列表，不是 SendCallbackToPipe 那套按 pipe 定向的结构。
        // 想在游戏那一侧凭空多出一条回调，只能在 BGetCallback 返回 false 时
        // 把它垫进去。
        using BGetCallback_t = bool(__fastcall*)(HSteamPipe, void*);
        using FreeLastCallback_t = void(__fastcall*)(HSteamPipe);

        struct CallbackMsg {
            HSteamUser m_hSteamUser;
            int        m_iCallback;
            void*      m_pubParam;
            int        m_cubParam;
        };

        BGetCallback_t     g_realBGetCallback = nullptr;
        FreeLastCallback_t g_realFreeLastCallback = nullptr;
        std::atomic<bool>  g_bgetResolved{false};

        // 队列里那条我们伪造的回调，FreeLastCallback 时直接丢掉，不能交给原函数。
        thread_local bool t_handedSynthetic = false;
        CallbackMsg g_syntheticCallback{};
        uint8 g_syntheticBuffer[sizeof(GetTicketForWebApiResponse_t)]{};
        bool g_syntheticPending = false;
        std::mutex g_syntheticMutex;

        void ResolveBGetCallback()
        {
            if (g_bgetResolved.load(std::memory_order_relaxed)) return;
            if (!client_hModule) return;

            g_realBGetCallback =
                reinterpret_cast<BGetCallback_t>(OSTPlatform::DynamicLibrary::GetSymbol(
                    client_hModule, "Steam_BGetCallback"));
            g_realFreeLastCallback =
                reinterpret_cast<FreeLastCallback_t>(OSTPlatform::DynamicLibrary::GetSymbol(
                    client_hModule, "Steam_FreeLastCallback"));
            g_bgetResolved.store(true, std::memory_order_relaxed);
            LOG_INFO("BGetCallback resolved: get={} free={}",
                     static_cast<void*>(g_realBGetCallback),
                     static_cast<void*>(g_realFreeLastCallback));
        }

        bool __fastcall hkBGetCallback(HSteamPipe pipe, CallbackMsg* msg)
        {
            // 先让 Steam 把自己的回调发完，有就直接走它。
            if (g_realBGetCallback && g_realBGetCallback(pipe, msg)) {
                return true;
            }

            // Steam 那边空了，再看看有没有我们垫的票据回调。
            std::scoped_lock lock(g_syntheticMutex);
            if (!g_syntheticPending || !msg) return false;

            g_syntheticPending = false;
            t_handedSynthetic = true;
            *msg = g_syntheticCallback;
            LOG_INFO("BGetCallback: handed synthetic ticket callback={} size={}",
                     msg->m_iCallback, msg->m_cubParam);
            return true;
        }

        void __fastcall hkFreeLastCallback(HSteamPipe pipe)
        {
            if (t_handedSynthetic) {
                t_handedSynthetic = false;
                return;
            }
            if (g_realFreeLastCallback) g_realFreeLastCallback(pipe);
        }
    }

    bool PushCallback(HSteamPipe pipe, int callbackId, const void* data, int size)
    {
        // 这条路径确实能把回调送到游戏进程：实测游戏管道上收到过
        // 1040011 / 1040015 / 1040044 / 1101，说明 Steam 自己就是这么发的。
        // 票据那条 Steam 不会生成，只能我们来发。
        if (!data || size <= 0) {
            LOG_WARN("PushCallback: callback={} bad payload size={}", callbackId, size);
            return false;
        }

        void* engine = CachedEngine();
        if (!engine) {
            LOG_WARN("PushCallback: engine not captured, cannot send callback={}", callbackId);
            return false;
        }

        const HSteamUser user = g_observedUser.load(std::memory_order_relaxed);
        // 和 Steam 自己调用时的参数逐项对比，任何一项不同都会让 0x8C50B0
        // 查不到 pipe 对象，于是静默什么都不发（返回值仍然是 true）。
        LOG_INFO("PushCallback: send callback={} engine={} pipe=0x{:08X} user={} size={} data={}",
                 callbackId, engine, pipe, user, size, data);
        oSendCallbackToPipe(engine, pipe, user, callbackId,
                            const_cast<void*>(data), size);
        return true;
    }

    void Install() {
        HOOK_BEGIN();
        INSTALL_HOOK_C(SendCallbackToPipe);
        HOOK_END();

        // BGetCallback 是导出函数，不在 pattern 表里，直接按名字取再挂 detour。
        ResolveBGetCallback();
        if (g_realBGetCallback && g_realFreeLastCallback) {
            OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&g_realBGetCallback),
                                        reinterpret_cast<void*>(hkBGetCallback));
            OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&g_realFreeLastCallback),
                                        reinterpret_cast<void*>(hkFreeLastCallback));
            LOG_INFO("Hooks_CallBack: BGetCallback hooks installed");
        } else {
            LOG_WARN("Hooks_CallBack: BGetCallback symbol missing, synthetic callbacks disabled");
        }
    }

    void Uninstall() {
        UNHOOK_BEGIN();
        UNINSTALL_HOOK_C(SendCallbackToPipe);
        UNHOOK_END();

        if (g_realBGetCallback) {
            OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&g_realBGetCallback),
                                        reinterpret_cast<void*>(hkBGetCallback));
        }
        if (g_realFreeLastCallback) {
            OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&g_realFreeLastCallback),
                                        reinterpret_cast<void*>(hkFreeLastCallback));
        }
    }
}
