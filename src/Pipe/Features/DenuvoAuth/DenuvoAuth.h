#pragma once

#include "Pipe/PipeTypes.h"

namespace PipeManager::DenuvoAuth {

    // Per-handshake entry point: runs the one-time Denuvo detection (cached per
    // process) and advances the authorization state machine.
    void Apply(const PipeContext& ctx);

    // True only while the pipe is the selected authorization pipe and Denuvo has
    // not reached the end-authorization handshake.
    bool IsAuthorizedPipe(const CPipeClient* pipe);

    // 这条管道背后的进程是不是真游戏（装在 Steam 库目录下的可执行文件）。
    // 票据那边据此分流：真游戏才给伪造票，外部工具要拿 Steam 原生票。
    bool IsGamePipe(const CPipeClient* pipe);

} // namespace PipeManager::DenuvoAuth
