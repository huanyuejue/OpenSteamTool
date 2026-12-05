# 联机会话票（AuthSessionTicket）注入研究

## 目标

假入库（lua）账号启动使用联机认证的游戏时，由内核提供一张从正版账号提取的
联机会话票，使游戏能通过 Steam 服务端的身份校验。

## 已确认的事实

### 两种票据的本质区别

AppOwnershipTicket（178 字节）—— 已在用，D 加密路径
- API: ISteamUser::GetAppOwnershipTicket
- 用途：证明拥有该游戏，SteamStub / Denuvo 本地校验
- 存放：注册表 Software\Valve\Steam\Apps\<appid>\AppTicket

AuthSessionTicket（234 字节）—— 本次目标
- API: ISteamUser::GetAuthSessionTicket / GetAuthTicketForWebApi
- 用途：联机认证，游戏服务器拿它去 partner.steam-api.com/AuthenticateUserTicket 验身份
- 结构：56 字节会话头 + 内嵌 178 字节 AppOwnershipTicket
- 会话头布局：gcTokenLen(4) + gcToken(20) + headerLen(4,=24) + unknown1(4,=1)
  + unknown2(4,=2) + 外网IP(4) + filler(4,=0) + 时间戳(4) + 连接序号(4)
  + ticketLen(4,=178) + ticket(178)
- 没有本地存储位置，由客户端运行时生成并激活，关机即失效

### 提取工具（steam票据生成js版本）

- 本质是一个独立的后端服务，不依赖本地 Steam，用正版账号密码直连 Steam 取票
- 访问地址 http://localhost:3000，启动方式 node server.js
- 表单「ID」字段实际是 AppID（HTML 里 name="appId"），不是账号 SteamID
- 可同时产出 eticket（D 加密票）和 authticket（联机票），均为十六进制
- AT 生成选项：1=用已保存的票据，2=生成新票据，3=不生成

### 目标游戏的接口调用路径

游戏 3350200（RevengeOnGoldDiggers）是 Electron 应用，用 steamworks.js 0.3.2：
- 调用的是 getAuthTicketForWebApi，不是 GetAuthSessionTicket
- 对应 IClientUser slot 114，RVA 0x783790，funcHash=0x6241FE6B
- 该接口的 IPC 响应只有 4 字节（HAuthTicket 句柄），票本体走异步回调
- 回调是 GetTicketForWebApiResponse_t，实测 iCallbackExpected=1270027，cubCallback=524
- 结构：hAuthTicket(4) + eResult(4) + cubTicket(4) + rgubTicket[512] = 524 字节
- 注意：SDK 文档写的是 rgubTicket[2560]，这个版本实际是 512

### IClientUser 认证票据相关槽位（669fa08e 版本）

    [111] 0x782E00  GetAuthSessionTicket            funcHash=0xC9AFAD04
    [112] 0x7833B0  GetAuthSessionTicketV2          funcHash=0x2F131F9D
    [113] 0x7835A0  GetAuthSessionTicketV3          funcHash=0x57939546
    [114] 0x783790  GetAuthTicketForWebApi          funcHash=0x6241FE6B
    [115] 0x782FE0  GetAuthSessionTicketForGameID   funcHash=0x3994092E
    [116] 0x763910  BeginAuthSession
    [117] 0x775F60  EndAuthSession
    [118] 0x7653A0  CancelAuthTicket

## 已经打通的环节

- steam-monitor 能解析上述全部方法的 funcHash / fencepost / wrapper_rva
- 内核 hook 住 GetAuthTicketForWebApi 后，确实收到了游戏的请求（日志可见）
- Steam 对假入库账号返回句柄 0，我们改成合成句柄 0x7A5E0000+appId 写回响应
- 从 <Steam>/opensteamtool/authticket_<appid>.txt 读票逻辑可用，234 字节能正常解析

## 卡住的地方

游戏收到合成句柄后，不会主动来 pump 那条回调：
- 全程只有一次 GetAPICallResult(1270027)，时间在 pipe 握手之前，是 Steam 内部发的
- 之后的 pump 只有 1101 / 1110 这类其他回调
- 我们主动推 SendCallbackToPipe 时，engine / pipe / user 三项参数与 Steam
  自己调用时完全一致，但游戏侧依然收不到

同一管道上 Steam 自己推成功过的回调：

    callback=1040011 size=260
    callback=1040015 size=20    x7
    callback=1040044 size=784   x8
    callback=1101    size=24

推测 SendCallbackToPipe 内部对 callbackId 有过滤，非 Steam 自己生成的回调
不会真正入队（该函数恒定返回 true，返回值不能作为成功依据）。

## 另一条已排除的路

steam_api64.dll 通过 GetProcAddress 取 Steam_BGetCallback（steamclient 导出，
RVA 0x9ABB30）来拉回调。但 OST 只注入 steam.exe，hook 打在 steam.exe 那份
steamclient64.dll 上；游戏进程自己 LoadLibrary 了一份 steamclient64.dll，
是独立内存副本，那边的 detour 完全无效（实测 hook 命中 0 次）。

走这条路需要注入游戏进程，配置项是 injection.enabled，默认关闭。

## 复现与调试要点

- 票文件：<Steam>/opensteamtool/authticket_<appid>.txt，纯十六进制
- 游戏日志：%APPDATA%/RevengeOnGoldDiggers/logs/*.log
- 关键判断：GetAPICallResultReq 的 iCallbackExpected 就是游戏在等的回调 ID
- ConfigStore appticket 'apptickets\<appid>' 的 forged ticket 只影响所有权票，
  和联机票是两套东西，不要混为一谈

## 待验证的假设

1. SendCallbackToPipe 是否真的按 callbackId 过滤
2. 游戏是否只在特定时机 pump 那条回调（例如收到某个前置回调之后）
3. 注入游戏进程后走 BGetCallback 是否可行（成本较高，未尝试）
