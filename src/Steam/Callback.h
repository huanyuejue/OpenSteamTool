#pragma once

// ── ISteamUser callbacks (base = 100) ───────────────────────────────

constexpr int k_iSteamUserCallbacks = 100;

//-----------------------------------------------------------------------------
// Purpose: Result from RequestEncryptedAppTicket (async)
//-----------------------------------------------------------------------------
struct EncryptedAppTicketResponse_t
{
	enum { k_iCallback = k_iSteamUserCallbacks + 54 };

	EResult m_eResult;
};

//-----------------------------------------------------------------------------
// Purpose: Result from GetAuthTicketForWebApi / GetAuthSessionTicket (async).
//          Steam 这个版本的实际缓冲是 512，和 SDK 文档里的 2560 不同；
//          按实测 cubCallback=524 反推出来的（4+4+4+512）。
//-----------------------------------------------------------------------------
constexpr int k_iCallbackGetTicketForWebApiResponse = 1270027;

struct GetTicketForWebApiResponse_t
{
	enum { k_iCallback = k_iCallbackGetTicketForWebApiResponse };

	HAuthTicket m_hAuthTicket;      // 0x000
	EResult     m_eResult;          // 0x004
	int         m_cubTicket;        // 0x008
	uint8       m_rgubTicket[512];  // 0x00C
};
static_assert(sizeof(GetTicketForWebApiResponse_t) == 524);

//-----------------------------------------------------------------------------
// Purpose: Broadcast when app licenses change (additions / removals / reload).
//          Sent by CClientAppManager after ProcessPendingLicenseUpdates.
//-----------------------------------------------------------------------------
struct AppLicensesChanged_t
{
	enum { k_iCallback = 1020094 };

	bool      m_bReloadAll;                // 0x00  — true = full library refresh
	bool      m_bIsFirstLoad;              // 0x01
	uint32    m_unRemainingPackets;         // 0x04
	uint32    m_unCount;                    // 0x08  — number of entries in m_rgAppsUpdated
	AppId_t   m_rgAppsUpdated[64];         // 0x0C  — batch of updated AppIds
	uint64    m_unAppsAdded;               // 0x110 — bitmask: bit N = m_rgAppsUpdated[N] was added
};
