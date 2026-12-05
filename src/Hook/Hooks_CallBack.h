#pragma once

#include "Steam/Types.h"

namespace Hooks_CallBack {
    // CallBack hook: handles various callback events.
    void Install();
    void Uninstall();

    // Steam 自己调 SendCallbackToPipe 时传进来的引擎指针，收到第一次就留住。
    // 主动推回调要用它，不能拿别的接口的 this 去凑。
    void* CachedEngine();

    // 往指定管道直接推一条回调。假入库账号拿不到 Steam 派发的 WebApi 票据
    // 回调，Steam 只认它自己分配的句柄，所以只能在拿到票的当场自己推进去。
    bool PushCallback(HSteamPipe pipe, int callbackId, const void* data, int size);
}