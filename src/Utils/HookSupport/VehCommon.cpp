#include "VehCommon.h"

#include "OSTPlatform/include/Memory.h"

namespace {
    std::vector<VehCommon::Int3Site> g_sites;
    OSTPlatform::Trap::HandlerHandle g_vehHandle = nullptr;

    // 命中持久断点后，本线程还要等一次单步异常来把 0xCC 写回去，这里记下要
    // 重装的目标。不能靠 RIP 和 target 的距离来认：核心若残留 IA32_DEBUGCTL.BTF，
    // TF 的单步会等到第一条 taken branch 才报，RIP 落在分支目标上，中间隔了
    // 多少条指令都不一定。这个单步是本线程自己开的，按线程记下的目标直接认领。
    thread_local uint8_t* t_pendingRearm = nullptr;
}

namespace VehCommon {

static bool VehHandler(OSTPlatform::Trap::ExceptionKind kind, OSTPlatform::Trap::Context& ctx) {
    if (kind == OSTPlatform::Trap::ExceptionKind::Breakpoint && OnBreakpoint(ctx)) return true;
    if (kind == OSTPlatform::Trap::ExceptionKind::SingleStep && OnSingleStep(ctx)) return true;
    return false;
}

static void EnsureHandlerInstalled() {
    if (!g_vehHandle)
        g_vehHandle = OSTPlatform::Trap::AddVectoredHandler(VehHandler);
}

static void ArmInt3(void* target) {
    OSTPlatform::Memory::WriteExecutableByte(target, 0xCC);
}

static void RestoreByte(void* target, uint8_t original) {
    OSTPlatform::Memory::WriteExecutableByte(target, original);
}

void Arm(Int3Site site) {
    EnsureHandlerInstalled();
    g_sites.push_back(site);
    ArmInt3(site.target);
}

bool HasSites() {
    return !g_sites.empty();
}

bool OnBreakpoint(OSTPlatform::Trap::Context& ctx) {
    for (auto& site : g_sites) {
        if (!site.target || !IsAt(ctx.InstructionPointer(), site.target)) continue;

        // Restore the original byte so the CPU can execute the real
        // first instruction when we resume.
        RestoreByte(site.target, site.originalByte);

        if (site.onHit) site.onHit(ctx, site);

        if (site.persistent) {
            // Set TF: CPU executes one instruction then raises SINGLE_STEP,
            // where we re-arm the int3.
            t_pendingRearm = site.target;
            ctx.EnableSingleStep();
        }
        // For one-shot sites, leaving the byte restored permanently is the
        // desired behavior -- no further action needed.
        return true;
    }
    return false;
}

bool OnSingleStep(OSTPlatform::Trap::Context& ctx) {
    (void)ctx;
    if (!t_pendingRearm) return false;

    uint8_t* pending = t_pendingRearm;
    t_pendingRearm = nullptr;

    // 这一下单步是我自己置 TF 换来的，无论站点还在不在都要吃掉这个异常。
    for (auto& site : g_sites) {
        if (!site.persistent || site.target != pending) continue;
        ArmInt3(site.target);
        break;
    }
    return true;
}

void DisarmAll() {
    for (auto& site : g_sites) {
        if (site.target && *site.target == 0xCC) {
            RestoreByte(site.target, site.originalByte);
        }
    }
    g_sites.clear();
}

void RemoveHandler() {
    if (g_vehHandle) {
        OSTPlatform::Trap::RemoveVectoredHandler(g_vehHandle);
        g_vehHandle = nullptr;
    }
}

} // namespace VehCommon
